// p9_attach — kernel-side machinery for the attach_9p syscall
// (P5-attach-create). Per `kernel/include/thylacine/9p_attach.h`.

#include <thylacine/9p_attach.h>
#include <thylacine/memaccount.h> // the session's charge
#include <thylacine/9p_client.h>
#include <thylacine/9p_spoor_transport.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/cons.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/devsrv.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/image.h>    // image_cache_reclaim_dev
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/visibility.h>
#include <thylacine/weft.h>     // weft_share_give_back

#include "../arch/arm64/timer.h"
#include "../mm/slub.h"
#include "../mm/phys.h"            // capacity_charge

_Static_assert(P9_ATTACHED_MAGIC == 0x50394154u, "attach magic drift");

// R2 F5R2 close: pins the dual-destroy discipline in attached_destroy_
// inner. Both p9_spoor_transport_destroy and p9_srvconn_transport_
// destroy are called on the same `adp` pointer (one will magic-mismatch
// and no-op; the other will clobber its magic + clear its inner ref).
// The correctness depends on the two magic constants being DISTINCT --
// a future adapter type that accidentally reused a magic would create
// double-destroy via the wrong-type path. Pin at compile time.
_Static_assert(P9_SPOOR_TRANSPORT_MAGIC != P9_SRVCONN_TRANSPORT_MAGIC,
               "transport magic constants must be distinct -- the "
               "dual-destroy discipline in attached_destroy_inner "
               "relies on at most one of the two destroy paths matching "
               "the adapter's magic");
// R2 F4R2 close: the dual-destroy's strict-aliasing defense relies on
// `magic` being at offset 0 in BOTH transport types -- the magic read
// at the start of each destroy is offset-correct regardless of the
// declared pointer type. Pin the offset.
_Static_assert(__builtin_offsetof(struct p9_spoor_transport, magic) == 0,
               "p9_spoor_transport.magic must be at offset 0 for the "
               "dual-destroy offset-0 read invariant");
_Static_assert(__builtin_offsetof(struct p9_srvconn_transport, magic) == 0,
               "p9_srvconn_transport.magic must be at offset 0 for the "
               "dual-destroy offset-0 read invariant");

// =============================================================================
// #210: the /ctl/9p-sessions registry — every live attached session,
// singly linked through a->ctl_next. Only p9_attached sessions register
// (the sole production p9_client funnel); loopback test clients never
// appear. Lock order: registry -> c->lock (the walker snapshots each
// client under its own lock); link/unlink take ONLY the registry lock,
// so there is no inversion. Unlink runs at the top of the last-unref
// destroy — the walker holds the registry lock across its whole walk, so
// it can never reach an attached whose teardown has begun.
// =============================================================================

static spin_lock_t         g_p9_ctl_lock;
static struct p9_attached *g_p9_ctl_head;

static void attached_ctl_link(struct p9_attached *a,
                              const u8 *aname, size_t aname_len) {
    // Default label: the attach aname, truncated, in the Proc name's
    // alphabet -- ASCII graphics, `?` for anything else. The label is one
    // column of its /ctl/9p-sessions row and the aname is the attacher's own
    // bytes: a space kept would let it write that row's other columns.
    // srvconn_attach_dev9p_root relabels /srv sessions.
    size_t n = 0;
    for (; n < sizeof(a->ctl_label) - 1 && n < aname_len; n++) {
        u8 ch = aname[n];
        a->ctl_label[n] = (ch > 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    a->ctl_label[n] = 0;
    if (n == 0) { a->ctl_label[0] = '-'; a->ctl_label[1] = 0; }
    a->ctl_id = -1;
    a->ctl_owner  = PRINCIPAL_INVALID;
    a->ctl_server = PRINCIPAL_INVALID;
    spin_lock(&g_p9_ctl_lock);
    a->ctl_next   = g_p9_ctl_head;
    g_p9_ctl_head = a;
    spin_unlock(&g_p9_ctl_lock);
}

static void attached_ctl_unlink(struct p9_attached *a) {
    spin_lock(&g_p9_ctl_lock);
    struct p9_attached **pp = &g_p9_ctl_head;
    while (*pp && *pp != a) pp = &(*pp)->ctl_next;
    if (*pp) *pp = a->ctl_next;
    spin_unlock(&g_p9_ctl_lock);
    a->ctl_next = NULL;
}

#ifdef KERNEL_TESTS
u32 p9_attached_test_unlist(void) {
    u32 n = 0;
    spin_lock(&g_p9_ctl_lock);
    for (struct p9_attached *a = g_p9_ctl_head, *next; a; a = next, n++) {
        next = a->ctl_next;
        a->ctl_next = NULL;
    }
    g_p9_ctl_head = NULL;
    spin_unlock(&g_p9_ctl_lock);
    return n;
}
#endif

VISIBLE_IF_KERNEL_TESTS
void p9_attached_set_ctl_ident(struct p9_attached *a, const char *label,
                               int id) {
    if (!a || a->magic != P9_ATTACHED_MAGIC) return;
    // Audit F6: the store runs under the registry lock so a concurrent
    // walker never reads a torn label, and an empty label maps to "-" —
    // fmt_str("") is devctl's overflow sentinel, so an empty label would
    // abort the whole sessions listing (the 923235a3 class, reintroduced
    // by data instead of by literal).
    spin_lock(&g_p9_ctl_lock);
    if (label) {
        size_t n = 0;
        for (; n < sizeof(a->ctl_label) - 1 && label[n]; n++)
            a->ctl_label[n] = label[n];
        a->ctl_label[n] = 0;
        if (n == 0) { a->ctl_label[0] = '-'; a->ctl_label[1] = 0; }
    }
    a->ctl_id = id;
    spin_unlock(&g_p9_ctl_lock);
}

void p9_attached_set_ctl_owners(struct p9_attached *a, u32 attacher, u32 server) {
    if (!a || a->magic != P9_ATTACHED_MAGIC) return;
    spin_lock(&g_p9_ctl_lock);
    a->ctl_owner  = attacher;
    a->ctl_server = server;
    spin_unlock(&g_p9_ctl_lock);
}

void p9_attached_ctl_iterate(p9_attached_ctl_cb cb, void *arg) {
    if (!cb) return;
    spin_lock(&g_p9_ctl_lock);
    for (struct p9_attached *a = g_p9_ctl_head; a; a = a->ctl_next) {
        struct p9_client_ctl snap;
        p9_client_ctl_snapshot(a->client, &snap);
        if (!cb(a->ctl_label, a->ctl_id, snap.msize, a->ctl_owner, a->ctl_server,
                &snap, arg)) break;
    }
    spin_unlock(&g_p9_ctl_lock);
}

static bool attached_tryref(struct p9_attached *a);

void p9_attached_each_starved(void (*take)(struct p9_client *c, struct p9_attached *a,
                                           void *arg), void *arg) {
    spin_lock(&g_p9_ctl_lock);
    for (struct p9_attached *a = g_p9_ctl_head; a; a = a->ctl_next)
        if (p9_client_server_starved(a->client) && attached_tryref(a))
            take(a->client, a, arg);
    spin_unlock(&g_p9_ctl_lock);
}

static u32 block_pages(size_t bytes) {
    u32 n = 1;
    while (((size_t)n << PAGE_SHIFT) < bytes) n <<= 1;
    return n;
}

bool p9_session_charge(const struct Proc *payer, size_t recv_cap, u32 msize,
                       struct p9_session_charge *out) {
    return p9_session_charge_to(payer->account, proc_resource_exempt(payer), recv_cap, msize, out);
}

bool p9_session_charge_to(struct MemoryAccount *account, bool exempt, size_t recv_cap, u32 msize,
                          struct p9_session_charge *out) {
    *out = (struct p9_session_charge){ 0, NULL };
    if (exempt) return true;
    // And the closer that a silent server can keep (closer_main): a thread of the
    // kernel's, one for each session it stalls.
    u32 pages = block_pages(sizeof(struct p9_client)) + block_pages(recv_cap) + THREAD_POOL_PAGES;
    if (msize > P9_CLIENT_OUT_BUF_MAX) pages += block_pages(msize);
    if (!account_admit(account, CLASS_META, pages)) return false;
    if (!capacity_charge(pages, false)) {
        account_refund(account, CLASS_META, pages);
        account_refused(account);
        return false;
    }
    if (account) account_ref(account);
    *out = (struct p9_session_charge){ pages, account };
    return true;
}

void p9_session_refund(struct p9_session_charge *c) {
    if (c->pages == 0) return;
    capacity_uncharge(c->pages);
    if (c->sponsor) {
        account_refund(c->sponsor, CLASS_META, c->pages);
        account_unref(c->sponsor);
    }
    *c = (struct p9_session_charge){ 0, NULL };
}

void p9_attached_take_charge(struct p9_attached *a, struct p9_session_charge *c) {
    a->charge = *c;
    *c = (struct p9_session_charge){ 0, NULL };
}

#ifdef KERNEL_TESTS
// Test hook: a session whose handshake is over and which the registry does not
// have yet.
static void (*g_attached_test_unlisted)(struct p9_client *c, u32 root_fid);
void p9_attached_test_set_unlisted(void (*fn)(struct p9_client *c, u32 root_fid)) {
    __atomic_store_n(&g_attached_test_unlisted, fn, __ATOMIC_RELEASE);
}
bool p9_attached_test_unlisted_release(void) {
    return __atomic_exchange_n(&g_attached_test_unlisted, NULL, __ATOMIC_ACQ_REL) != NULL;
}
#endif

// One thing for the closer to do on a session (below, "The closers").
struct p9_closer_entry {
    struct p9_closer_entry *next;
    u32                     fid;
    struct p9_close_job    *job;     // NULL: a Tclunk alone
    // The Tclunk is for an exempt Proc: the queuing close's class, or for an
    // orphan the walk's (ARCH 21.12 part 6). Its reservation carries it.
    bool                    exempt;
    // The session's own, for its late shares: it goes round, and nobody frees it. The end
    // of the machine does not wait for its job.
    bool                    own;
};

// The shares that late answers of the session's server named (Weft), for the closer to give
// back. Made with the session, so that no answer has the kernel allocate, and as many as the
// registry has entries, each once: a server that names more has offered none of the rest, or
// has taken some back itself. The entry is queued while there is an id. Under the closer lock.
struct p9_late_shares {
    struct p9_close_job    job;
    struct p9_closer_entry entry;
    bool                   queued;
    u32                    n;
    u64                    id[WEFT_MAX_SHARES];
};
struct attached_block {
    struct p9_attached    a;         // first: the session is freed by its address
    struct p9_late_shares late;
};
static int  late_shares_run(struct p9_close_job *job, struct p9_client *c, u32 fid);
static void late_shares_release(struct p9_close_job *job);

struct p9_attached *p9_attached_create(
        struct p9_transport_ops transport_ops,
        size_t                  recv_cap,
        u32                     root_fid,
        u32                     msize,
        const u8               *uname, size_t uname_len,
        const u8               *aname, size_t aname_len,
        u32                     n_uname,
        int                    *out_err) {
    // out_err carries a negative POSIX errno on every NULL-return path so the
    // SYS_ATTACH_9P* handlers surface it (A-3c / M6) -- most importantly the
    // Tattach Rlerror ecode (-T_E_ACCES on a dataset-scope refusal) rather than
    // collapsing every failure to a bare -1.
    if (out_err) *out_err = 0;
    if (recv_cap < P9_HDR_LEN) { if (out_err) *out_err = -T_E_INVAL; return NULL; }
    if (msize == 0)            { if (out_err) *out_err = -T_E_INVAL; return NULL; }

    struct attached_block *block = kmalloc(sizeof(*block), KP_ZERO);
    if (!block) { if (out_err) *out_err = -T_E_NOMEM; return NULL; }
    struct p9_attached *a = &block->a;
    a->late = &block->late;
    a->late->job   = (struct p9_close_job){ .run = late_shares_run, .release = late_shares_release };
    a->late->entry = (struct p9_closer_entry){ .fid = P9_NOFID, .job = &a->late->job, .own = true };

    // The p9_client struct is ~50 KiB (it inlines the DEFAULT-tier
    // out_buf_inline = P9_CLIENT_OUT_BUF_MAX = 32 KiB, and four tag chunks; a bulk-msize session
    // additionally kmallocs an msize-sized out_buf at init -- CF-3 B);
    // kmalloc routes large requests through alloc_pages (slub.c bypass at
    // SLUB_MAX_OBJECT_SIZE).
    a->client = kmalloc(sizeof(*a->client), KP_ZERO);
    if (!a->client) {
        kfree(a);
        if (out_err) *out_err = -T_E_NOMEM;
        return NULL;
    }
    a->recv_buf = kmalloc(recv_cap, KP_ZERO);
    if (!a->recv_buf) {
        kfree(a->client);
        kfree(a);
        if (out_err) *out_err = -T_E_NOMEM;
        return NULL;
    }

    int rc = p9_client_init(a->client, root_fid, msize,
                              transport_ops, a->recv_buf, recv_cap);
    if (rc != 0) {
        kfree(a->recv_buf);
        kfree(a->client);
        kfree(a);
        if (out_err) *out_err = rc;   // -P9_E_INVAL (== -T_E_INVAL)
        return NULL;
    }

    rc = p9_client_handshake(a->client, uname, uname_len,
                                aname, aname_len, n_uname);
    if (rc != 0) {
        // Handshake failed; destroy the client + free buffers. The
        // client's transport may have closed via map_error's -EIO
        // path; destroy is safe either way (no-op on already-closed
        // transport). rc is the negated server errno -- a Tattach
        // Rlerror ecode (e.g. -T_E_ACCES for a per-user-stratumd
        // dataset-scope refusal) or -P9_E_IO on a transport drop.
        p9_client_destroy(a->client);
        kfree(a->recv_buf);
        kfree(a->client);
        kfree(a);
        if (out_err) *out_err = rc;
        return NULL;
    }

    a->magic        = P9_ATTACHED_MAGIC;
    a->ref          = 1;           // F2: construction reference (caller's hold)
    a->held         = 1;
    a->recv_cap     = recv_cap;
    a->root_fid     = root_fid;
    a->handshake_ok = true;
    poll_waiter_list_init(&a->closes_waiters);
    // F2: adapter / transport_tx / transport_rx already NULL via KP_ZERO;
    // sys_attach_9p_handler installs them via p9_attached_install_transport
    // after this returns. Test-loopback paths never install.
#ifdef KERNEL_TESTS
    void (*unlisted)(struct p9_client *, u32) =
        __atomic_load_n(&g_attached_test_unlisted, __ATOMIC_ACQUIRE);
    if (unlisted) unlisted(a->client, root_fid);
#endif
    attached_ctl_link(a, aname, aname_len);   // #210: visible to /ctl
    // A server may have asked for a reader since the handshake, and the bell of
    // that found no session here. One that asks from now on is found: the reader
    // looks under the registry's lock, after the bell.
    if (p9_client_server_starved(a->client)) srvconn_ring_bell();
    return a;
}

static int attached_orphan_sink(void *arg, u32 fid, bool exempt);
static int attached_share_sink(void *arg, u64 share_id);

// ARCH 21.12 part 7. Called by a walk on this session with c->lock dropped; its
// Spoor's priv holds a reference on `a`.
static int attached_reclaim(void *arg, bool exempt) {
    struct p9_attached *a = (struct p9_attached *)arg;
    if (!a || a->magic != P9_ATTACHED_MAGIC) return 0;
    return dev9p_reclaim(a->client, a, exempt);
}

struct Spoor *p9_attached_root_spoor(struct p9_attached *a) {
    if (!a) return NULL;
    if (a->magic != P9_ATTACHED_MAGIC) return NULL;
    if (!a->handshake_ok) return NULL;
    // Before the root publishes, so no walk runs on this client without a
    // place for its orphan fids (FID-LIFECYCLE section 9). Idempotent.
    p9_client_set_orphan_sink(a->client, attached_orphan_sink, a);
    p9_client_set_share_sink(a->client, attached_share_sink, a);
    p9_client_set_reclaim(a->client, attached_reclaim, a);
    return dev9p_attach_client(a->client, a->root_fid);
}

// F2 refcount API.

void p9_attached_ref(struct p9_attached *a) {
    if (!a) return;
    if (a->magic != P9_ATTACHED_MAGIC) return;
    // Single-threaded at v1.0 syscall surface (no SMP-shared p9_attached
    // mutation today; each syscall path holds a thread-local view). Use
    // an atomic anyway so future SMP paths don't introduce a race here.
    __atomic_fetch_add(&a->ref, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&a->held, 1, __ATOMIC_RELAXED);
}

int p9_attached_install_transport(struct p9_attached *a,
                                   struct p9_spoor_transport *adapter,
                                   struct Spoor *tx,
                                   struct Spoor *rx) {
    if (!a)                                  return -1;
    if (a->magic != P9_ATTACHED_MAGIC)       return -1;
    if (!adapter)                            return -1;
    // First-call-wins: refuse a second install. The SYS_ATTACH_9P path
    // calls this exactly once after a successful p9_attached_create.
    if (a->adapter)                          return -1;
    a->adapter      = adapter;
    a->transport_tx = tx;
    a->transport_rx = rx;
    return 0;
}

// Real destroy body — runs on the LAST p9_attached_unref. Walked Spoors
// closing AFTER the root holds a ref via attached_owner so this only
// fires when both the root's hold AND every walked priv's hold are gone.
static void again_leave(struct p9_again *g);

// Not inlined: tools/check-kernel-stack.py names it, for a chain that cannot end a session.
__attribute__((noinline))
static void attached_destroy_inner(struct p9_attached *a) {
    struct p9_again *g = a->again;
    if (__atomic_load_n(&a->held, __ATOMIC_ACQUIRE) != 0)
        extinction("p9_attached: the session ended and a holder is still counted");
    // #210: leave /ctl visibility FIRST — after unlink returns, no ctl
    // walker can reach this attached (the walker holds the registry lock
    // across its whole walk), so everything below tears down unobserved.
    attached_ctl_unlink(a);
    // No Tclunk for the root fid: p9_session_send_clunk refuses the root, and
    // the transport close below releases it on the server with every other
    // fid of the session (FID-LIFECYCLE section 9). Every Tclunk queued for a
    // closer holds a reference, so none of this session's is still queued.

    // Graceful close (best-effort) then destroy. close() closes the
    // transport via ops->close; destroy() clobbers the magic. Free the
    // buffers + the wrapper afterward.
    (void)p9_client_close(a->client);
    p9_client_destroy(a->client);

    // Clobber wrapper magic FIRST so any concurrent observer fast-fails.
    a->magic = 0;
    kfree(a->recv_buf);
    kfree(a->client);
    p9_session_refund(&a->charge);

    // F2: release transport ownership AFTER p9_client_destroy. The
    // p9_client's transport_ops vtable holds the adapter pointer as a
    // by-value `ctx`; p9_client_destroy must run while the adapter is
    // still alive (close → ops->close(ctx)). Only after destroy is done
    // can we kfree the adapter without leaving a dangling ctx.
    if (a->adapter) {
        struct Spoor *tx = a->transport_tx;
        struct Spoor *rx = a->transport_rx;
        struct p9_spoor_transport *adp = a->adapter;
        a->transport_tx = NULL;
        a->transport_rx = NULL;
        a->adapter      = NULL;
        if (tx)               spoor_clunk(tx);
        if (rx && rx != tx)   spoor_clunk(rx);
        // R1 F5 close: clobber the adapter's magic BEFORE kfree so a
        // concurrent observer fast-fails (mirror p9_spoor_transport's +
        // p9_srvconn_transport's documented invariant; the destroys
        // are magic-guarded so each is a no-op if `adp` is the other
        // adapter type -- safe defense-in-depth, harmless cost).
        p9_spoor_transport_destroy(adp);
        p9_srvconn_transport_destroy((struct p9_srvconn_transport *)adp);
        kfree(adp);
    }

    kfree(a);
    // Last: this may end the session that took this one's place, and no further one.
    if (g) again_leave(g);
}

// The last holder has gone. An image of this session that a program still maps stays
// cached; its last unmap reads `held` after it wrote the counts read here
// (burrow_only_cached_locked), and with a full fence on either side one of the two sees
// what the other did. The caller's own reference keeps `a`.
// Not inlined: tools/check-kernel-stack.py names it, for no session ends below it.
__attribute__((noinline))
static void attached_let_go(struct p9_attached *a) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    (void)image_cache_reclaim_dev(DEV9P_DC, a->client->spoor_devno);
}

// One holder less: was it the last? One too few would have a mounted session count as
// unheld for the rest of its life, with an empty image cache as the only sign.
static bool attached_last_holder(struct p9_attached *a) {
    int pre = __atomic_fetch_sub(&a->held, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0) extinction("p9_attached: a holder left that was never counted");
    return pre == 1;
}

void p9_attached_unhold(struct p9_attached *a) {
    if (!a || a->magic != P9_ATTACHED_MAGIC) return;
    if (attached_last_holder(a)) attached_let_go(a);
}

bool p9_attached_unheld(const struct p9_attached *a) {
    return a && a->magic == P9_ATTACHED_MAGIC &&
           __atomic_load_n(&a->held, __ATOMIC_ACQUIRE) == 0;
}

void p9_attached_unref(struct p9_attached *a) {
    if (!a) return;
    if (a->magic != P9_ATTACHED_MAGIC) return;
    // With no other reference the cache keeps nothing of the session.
    if (attached_last_holder(a) && __atomic_load_n(&a->ref, __ATOMIC_ACQUIRE) > 1)
        attached_let_go(a);
    p9_attached_unref_unheld(a);
}

void p9_attached_unref_unheld(struct p9_attached *a) {
    if (!a) return;
    if (a->magic != P9_ATTACHED_MAGIC) return;
    int pre = __atomic_fetch_sub(&a->ref, 1, __ATOMIC_ACQ_REL);
    // pre is the value BEFORE the subtraction. pre <= 0 means an extra
    // unref past zero — a refcount bug; extinct is the right response.
    if (pre <= 0) {
        // Don't extinct from kernel utility code in case of corruption;
        // log via magic clobber + early-return discipline. The magic
        // check at the top of every public op then fast-fails subsequent
        // calls. (No good way to surface here without extincting; v1.0
        // accepts the silent-failure shape.)
        return;
    }
    if (pre == 1) {
        attached_destroy_inner(a);
    }
}

#ifdef KERNEL_TESTS
// Legacy public name — unref-equivalent semantics for callers that hold
// the single construction ref and never spawned walked privs.
void p9_attached_destroy(struct p9_attached *a) {
    p9_attached_unref(a);
}
#endif // KERNEL_TESTS

bool p9_attached_is_open(const struct p9_attached *a) {
    if (!a) return false;
    if (a->magic != P9_ATTACHED_MAGIC) return false;
    if (!a->handshake_ok) return false;
    return p9_client_is_open(a->client);
}

struct Spoor *srvconn_attach_dev9p_root(struct SrvConn *cn,
                                        const u8 *aname, size_t aname_len,
                                        const struct Proc *who, u32 flags,
                                        int *out_err) {
    if (!who || !cn) { if (out_err) *out_err = -T_E_INVAL; return NULL; }
    struct p9_session_charge charge;
    if (!p9_session_charge(who, srvconn_msize(cn), srvconn_msize(cn), &charge)) {
        if (out_err) *out_err = -T_E_NOMEM;
        return NULL;
    }
    return srvconn_attach_dev9p_root_for(cn, aname, aname_len,
        __atomic_load_n(&who->principal_id, __ATOMIC_ACQUIRE), who->primary_gid, &charge,
        flags, out_err);
}

struct Spoor *srvconn_attach_dev9p_root_for(struct SrvConn *cn,
                                            const u8 *aname, size_t aname_len,
                                            u32 principal, u32 gid,
                                            struct p9_session_charge *charge, u32 flags,
                                            int *out_err) {
    const bool systems = principal == PRINCIPAL_SYSTEM;    // as proc_resource_exempt says of a Proc
    if (out_err) *out_err = 0;
    if (!cn) { p9_session_refund(charge); if (out_err) *out_err = -T_E_INVAL; return NULL; }
    // The header calls `flags` the VALIDATED word; enforce that here rather than
    // trusting it, so the helper's admissible domain is its own property. What
    // this catches is precisely a word the /srv handler would NOT have admitted:
    // the CAPE bit, whose meaning belongs to the OTHER attach handler, and any
    // unknown bit. It does NOT catch an unvalidated LOOSE -- that bit is legal
    // here, so a raw LOOSE and a validated one are indistinguishable by
    // construction. Fails closed, and never fires for the two current callers
    // (devsrv's literal 0, and a word syscall.c already validated).
    if (!sys_attach_9p_flags_ok(flags, /*srv=*/true)) {
        p9_session_refund(charge);
        if (out_err) *out_err = -T_E_INVAL;
        return NULL;
    }
    // A byte conn minted from a DMSRVCAPE service capes EVERY attach over it:
    // its poster, the server's own side, declared the server's ids foreign
    // (IDENTITY-DESIGN 3.2). That mark is the ONLY input: no bit of `flags`
    // capes a /srv session, so the cape stays the poster's decision whatever
    // word a caller hands in. Only a byte conn can carry the mark -- the cape's
    // no-escalation argument rests on the attacher holding the raw transport,
    // which a 9P-mode opener never does.
    bool cape = srvconn_cape(cn) && __atomic_load_n(&cn->byte_mode, __ATOMIC_ACQUIRE);

    // The adapter wraps cn's c2s/s2c byte rings; its init takes ONE srvconn_ref.
    // Pre-init failures leave cn untouched (the caller decides on teardown), as
    // does the refusal of a conn taken already (below: *out_err 0, and the
    // caller must not tear it down); every other post-init failure goes through
    // the adapter's close, which tears cn down.
    struct p9_srvconn_transport *adapter = kmalloc(sizeof(*adapter), KP_ZERO);
    if (!adapter) {
        p9_session_refund(charge);
        if (out_err) *out_err = -T_E_NOMEM;
        return NULL;
    }
    if (p9_srvconn_transport_init(adapter, cn) != 0) {
        p9_session_refund(charge);
        kfree(adapter);
        if (out_err) *out_err = -T_E_IO;
        return NULL;
    }

    // R1 F4 (SYS_ATTACH_9P_SRV) discipline: set kernel_attached as early as the
    // adapter commits, so a userspace close of the conn-endpoint handle skips
    // srvconn_teardown (the rings are load-bearing for this kernel 9P client).
    // The take also ends EL0 I/O in flight on the client end before the
    // Tversion goes out (vote M67): no EL0 byte follows it into c2s.
    // A conn taken already carries a kernel 9P client: a second would share its
    // tag space and its server's fid table (vote M68). Refused before a byte or
    // the deadline is written. The first mount keeps the conn, so the adapter's
    // reference goes without the close's teardown, and the answer is the bare -1.
    if (!srvconn_set_kernel_attached(cn)) {
        p9_session_refund(charge);
        srvconn_unref(cn);
        p9_srvconn_transport_destroy(adapter);
        kfree(adapter);
        return NULL;
    }
    // R1 F1 discipline: bound the Tversion + Tattach handshake on the wall clock
    // (a hung server times out rather than wedging the caller indefinitely).
    // Its recv reads this deadline, and so does a back-pressured Tattach's wait
    // for room in c2s (vote M70).
    srvconn_set_client_deadline(cn,
        timer_now_ns() + SRVCONN_HANDSHAKE_DEADLINE_NS);

    struct p9_transport_ops ops = p9_srvconn_transport_ops(adapter);
    // CF-3 B: the msize proposal + recv cap come from the CONNECTION's ring
    // class (set at mint from the service's DMSRVBULK bit) -- a bulk FS
    // service negotiates 128 KiB (stratumd's STM_9P_MSIZE_DEFAULT accepts
    // exactly that), a default service stays at 32 KiB. The proposal can
    // never exceed what the conn's rings carry (cap = 2x msize).
    u32 conn_msize = srvconn_msize(cn);
    int aerr = 0;
    struct p9_attached *att = p9_attached_create(
        ops,
        conn_msize,              // recv_cap (= msize; matches the SrvConn ring)
        SRVCONN_ROOT_FID,        // root_fid
        conn_msize,              // msize (client proposal; negotiated down)
        NULL, 0,                 // uname (empty; SO_PEERCRED is the live channel)
        aname_len > 0 ? aname : NULL, aname_len,
        // A-3 M4: the attacher's kernel-stamped principal; a caped attach names
        // no user at all (IDENTITY-DESIGN 3.2 -- nothing identity-bearing
        // crosses to a server whose ids are foreign).
        cape ? PRINCIPAL_NONE : principal, &aerr);
    if (!att) {
        // Handshake failed (server unresponsive / deadline / Rlerror / OOM). The
        // adapter still holds its srvconn_ref; its close drops it AND tears cn
        // down (EOF both rings).
        struct p9_transport_ops cops = p9_srvconn_transport_ops(adapter);
        p9_session_refund(charge);
        if (cops.close) (void)cops.close(cops.ctx);
        p9_srvconn_transport_destroy(adapter);
        kfree(adapter);
        if (out_err) *out_err = aerr;
        return NULL;
    }

    // #841: the handshake (Tversion + Tattach) is done -> switch to NO
    // steady-state deadline. The elected-reader pipeline (ARCH §21.10) blocks
    // until reply / EOF / death (death-interruptible via #811) -- a per-op
    // timeout would abandon one in-flight op and desync the shared 9P stream.
    // The HANDSHAKE_DEADLINE armed above bounded only the serial, fresh-client
    // handshake, where a timeout tears down the unshared client with no desync.
    srvconn_set_client_deadline(cn, 0);

    // #210: attribute this session in /ctl/9p-sessions by the CONNECTING
    // peer's pid (aname is often empty on the /srv path).
    p9_attached_set_ctl_ident(att, "srv", cn->peer_pid);
    // Its ends: the attacher and the conn's server.
    p9_attached_set_ctl_owners(att, principal, cn->server_principal);
    // The create ends (M7) are the conn's: the server stamps a create with what
    // SO_PEERCRED reports, the opener, who differs from `principal` when a conn
    // handle was passed on.
    if (att->client) {
        p9_client_set_ends(att->client, cn->peer_principal, cn->server_principal);
        p9_client_set_server(att->client, srvconn_server_stripes(cn));
        // The server's word fills the cache, so both ends have to be the system's, and the
        // far one not a relay of somebody else's: login attaches a home that a proxy running
        // as the user serves.
        if (!systems || cn->server_principal != PRINCIPAL_SYSTEM ||
            srvconn_cape(cn) || srvconn_remote(cn))
            p9_client_use_pool(att->client, charge->sponsor);
    }
    p9_attached_take_charge(att, charge);

    // B1 per-attach loose mode (I-38 opt-in), the identity cape and the remote
    // declaration: stamped on the still-private client BEFORE the root Spoor
    // exists -- the caller's handle publication orders them against every
    // subsequent dev9p op, so the plain fields need no atomics and are never
    // flipped after this point.
    if ((flags & SYS_ATTACH_9P_LOOSE) && att->client)
        att->client->loose = true;
    if (cape && att->client)
        p9_client_set_cape(att->client, principal, gid);
    // The remote declaration (HAUL-DESIGN 4.8) is read off the conn like the
    // cape, but from either mode: it is a label and grants nothing, so the
    // cape's byte-mode argument has nothing to protect here.
    if (srvconn_remote(cn) && att->client)
        p9_client_set_remote(att->client);

    // Transfer adapter ownership into the attached (tx == rx == NULL: the SrvConn
    // lifetime is the adapter's own srvconn_ref, not a transport-Spoor pair).
    if (p9_attached_install_transport(att, (struct p9_spoor_transport *)adapter,
                                       NULL, NULL) != 0) {
        // Defensive (first install on a fresh attached). a->adapter was never
        // set, so attached_destroy_inner's adapter block is skipped -> kfree it
        // here after destroying (which drops the srvconn_ref via close).
        p9_attached_unref(att);
        p9_srvconn_transport_destroy(adapter);
        kfree(adapter);
        if (out_err) *out_err = -T_E_IO;
        return NULL;
    }
    // From here failure paths just unref `att`; its last-ref destroy handles the
    // adapter + srvconn cleanup via the transport close vtable.

    struct Spoor *root = p9_attached_root_spoor(att);
    if (!root) {
        p9_attached_unref(att);
        if (out_err) *out_err = -T_E_IO;
        return NULL;
    }

    struct dev9p_priv *root_priv = (struct dev9p_priv *)root->aux;
    if (!root_priv || root_priv->magic != DEV9P_PRIV_MAGIC) {
        spoor_clunk(root);
        p9_attached_unref(att);
        if (out_err) *out_err = -T_E_IO;
        return NULL;
    }
    root_priv->attached_owner = att;
    p9_attached_ref(att);        // the root's attached_owner hold
    p9_attached_unref(att);      // drop the construction ref; root owns the session
    return root;
}

// =============================================================================
// A mount finds its service again (docs/NET-SUPERVISION-DESIGN.md; specs/srv_again.tla).
//
// One record for all sessions made of one opened name: the first, which the mounts hold, and
// those that took its place. `next` is the newest, held by the record so that it lives between
// two paths; the older ones are dead, and each is held only by what still uses it. The record is
// held by its sessions, so `next` and the record hold each other: when `next` is the last session
// left, nobody's source is replaced by it any more, and the record lets it go.
// =============================================================================

struct p9_again {
    struct SrvAgain          of;        // never changed
    spin_lock_t              lock;      // a leaf: nothing is called under it but spoor_ref
    u32                      sessions;
    bool                     busy;      // somebody opens the name
    u64                      limits;    // openings a server that lives let run into the time limit
    struct Spoor            *next;      // the newest session's root
    struct poll_waiter_list  waiters;   // those who wait for the one who opens
};

static struct p9_attached *root_session(struct Spoor *root) {
    struct dev9p_priv *p = root ? (struct dev9p_priv *)root->aux : NULL;
    return p && p->magic == DEV9P_PRIV_MAGIC ? p->attached_owner : NULL;
}

static bool is_root(const struct Spoor *c) {
    const struct dev9p_priv *p = (const struct dev9p_priv *)c->aux;
    return p && p->magic == DEV9P_PRIV_MAGIC && p->at_root;
}

bool p9_attached_remember(struct Spoor *root, const struct SrvAgain *of) {
    struct p9_attached *a = root_session(root);
    if (!a || a->again) return false;
    struct p9_again *g = kmalloc(sizeof(*g), KP_ZERO);
    if (!g) return false;
    g->of       = *of;
    g->sessions = 1;
    poll_waiter_list_init(&g->waiters);
    a->again    = g;
    return true;
}

// A session of the record is gone for good. Called with nothing held.
static void again_leave(struct p9_again *g) {
    struct Spoor *last = NULL;
    spin_lock(&g->lock);
    u32 left = --g->sessions;
    if (left == 1 && g->next) { last = g->next; g->next = NULL; }
    spin_unlock(&g->lock);
    if (last) spoor_clunk(last);        // may be that session's end, and then the record's: no use of g below
    if (left > 0) return;
    devsrv_again_clear(&g->of);
    kfree(g);
}

// The newest session's root if its server is there, referenced. One whose server is gone is let go.
static struct Spoor *again_next(struct p9_again *g) {
    spin_lock(&g->lock);
    struct Spoor *n = g->next;
    if (n) spoor_ref(n);
    spin_unlock(&g->lock);
    if (!n || !p9_client_is_gone(root_session(n)->client)) return n;
    spin_lock(&g->lock);
    bool mine = g->next == n;
    if (mine) g->next = NULL;
    spin_unlock(&g->lock);
    if (mine) spoor_clunk(n);           // the record's
    spoor_clunk(n);
    return NULL;
}

static int again_woken(void *arg) {
    return ((const struct poll_waiter *)arg)->ready ? 1 : 0;
}

// Open the name for all who wait. `busy` is this caller's, and is cleared on the one way out.
// A stop does not keep it: whoever stops a program would stop everybody's path through this
// mount. The 9P client ends the handshake where it would park, and *stopped says so.
static struct Spoor *again_open(struct p9_again *g, struct Spoor *src, u64 walker, int *why,
                                bool *stopped) {
    struct Thread *t = current_thread();
    u64 t0 = timer_now_ns();
    t->stop_gives_up = STOP_GIVES_UP;
    struct Spoor *root = devsrv_open_again(&g->of, walker, why);
    *stopped = !root && t->stop_gives_up == STOP_GAVE_UP;
    t->stop_gives_up = STOP_PARKS;
    bool limit = !root && timer_now_ns() - t0 >= SRVCONN_HANDSHAKE_DEADLINE_NS;
    if (root) {
        struct p9_attached *b = root_session(root);
        b->again    = g;
        spoor_path_transplant(root, src);   // the name an entry shows, while nobody else has the root
        spoor_ref(root);                // the record's; the other is the caller's
    }
    spin_lock(&g->lock);
    if (root)  { g->sessions++; g->next = root; }
    if (limit) g->limits++;
    g->busy = false;
    spin_unlock(&g->lock);
    poll_waiter_list_wake(&g->waiters);
    return root;
}

u64 p9_attached_newest(struct p9_attached *a, const struct Spoor *src) {
    struct p9_again *g = a->again;
    if (!g || !is_root(src)) return 0;
    spin_lock(&g->lock);
    u64 devno = g->next ? g->next->devno : 0;
    spin_unlock(&g->lock);
    return devno == src->devno ? 0 : devno;
}

struct Spoor *p9_attached_again(struct p9_attached *a, struct Spoor *src, int *why) {
    *why = 0;
    // The caller's Spoor holds `a`, and `a` the record.
    struct p9_again *g = a->again;
    if (!g || !is_root(src) || !p9_client_is_gone(a->client)) return NULL;

    struct Thread     *t = current_thread();
    const u64          walker = t->proc ? proc_stripes(t->proc) : 0;
    struct Rendez      r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    u64  seen   = 0;
    bool waited = false;
    for (;;) {
        struct Spoor *n = again_next(g);
        if (n) return n;
        // The server itself would wait for its own answer, and as one who waits it would hold up
        // the one who opens as well, whom it has yet to accept.
        if (devsrv_again_is_mine(&g->of, walker)) { *why = T_E_IO; return NULL; }
        // The hook first, then `busy`: the one who opens clears it and then walks the list.
        pw.ready = false;
        poll_waiter_list_register(&g->waiters, &pw);
        spin_lock(&g->lock);
        // Those who sat through an opening that ran into the time limit are told so: each of
        // them would run into it in turn.
        bool limit = waited && g->limits != seen;
        bool opens = !limit && !g->busy && !g->next;
        bool waits = !limit && g->busy;
        if (opens)            g->busy = true;
        if (waits && !waited) { seen = g->limits; waited = true; }
        spin_unlock(&g->lock);
        int sr = waits ? tsleep_noteintr(&r, again_woken, &pw, 0) : TSLEEP_AWOKEN;
        poll_waiter_list_unregister(&pw);
        if (opens) {
            bool stopped;
            n = again_open(g, src, walker, why, &stopped);
            if (stopped) {
                *why = 0;
                // The turn is another's by now. Stopped here, this one holds nothing that
                // anybody waits for; afterwards it looks again like the rest.
                if (proc_stop_sleeper_park(t) == SLEEP_OK) continue;
                *why = T_E_IO;
                return NULL;
            }
            if (*why != T_E_INTR && *why != T_E_NOMEM) *why = 0;
            return n;
        }
        if (limit) return NULL;
        if (sr == TSLEEP_NOTEINTR) *why = T_E_INTR;
        if (sr == TSLEEP_INTR)     *why = T_E_IO;
        if (*why) return NULL;
    }
}

// =============================================================================
// The closer (docs/FID-LIFECYCLE-DESIGN.md section 9; dec-2026-09-28-tclunk-
// closer). Plan 9's closeproc pool, serialized per session. A session with
// deferred Tclunks waits on the run-queue until a closer takes it; that closer
// sends them all, oldest first, waiting for a tag and for room like any live thread.
// The closer that takes a session spawns a spare when no other closer is idle,
// and a closer that finds no work retires when another is idle, so one idle
// closer is kept and a server that never answers holds only its own session's
// closer. A hand-off that finds every closer busy and no spare starting --
// the last spawn failed -- spawns one itself. A kernel thread cannot free
// itself, so a retired closer parks terminally and the idle one reaps it
// (loom_free's SQPOLL join, by a peer).
//
// g_closer_lock is a leaf below c->lock: the orphan sink takes it under
// c->lock. Nothing is sent, slept on, freed or unreffed under it; the wakeups
// under it take only rendez and scheduler locks. Every wakeup of a closer's
// Rendez happens under it, because a retired closer's struct is freed by its
// reaper once the closer has left the lists.
// =============================================================================

struct p9_closer {
    struct Thread    *thread;
    struct Rendez     r;        // only this closer sleeps on it
    struct p9_closer *next;     // the retired list
    bool              kicked;   // "look at the pool again"; read by the idle cond
    bool              exited;   // RELEASE-stored in the terminal window
    bool              started;  // its first loop top ran: its spawn is over
};

// Backoff for a close job that failed with its fid still bound. Bounded; then the
// job's bytes are reported lost.
#define CLOSER_RETRY_NS_MIN   1000000ull      // 1 ms, doubling
#define CLOSER_RETRIES        10u             // ~1 s in all
// The longest nap of an op that waits for room (p9_attached_closes_wait), which
// begins at CLOSER_RETRY_NS_MIN and doubles; it is woken at once by its close.
#define CLOSES_NAP_NS_MAX     100000000ull    // 100 ms
// How soon the idle closer looks again for a retired peer that had not yet
// reached its terminal switch when it was kicked.
#define CLOSER_REAP_NS        10000000ull     // 10 ms
// Attempts one spawn makes while a session waits and no closer is idle.
#define CLOSER_SPAWN_TRIES    3u

static spin_lock_t            g_closer_lock;
static struct p9_attached    *g_closer_runq_head;
static struct p9_attached    *g_closer_runq_tail;
static struct p9_closer      *g_closer_idle;       // at most one
static struct p9_closer      *g_closer_retired;    // parked terminally, unreaped
static bool                   g_closer_spawning;   // a spare created, not yet started
static struct p9_closer_stats g_closer_st;
// Tests: allocations to fail, and a spawn held at its end (0 off, 1 armed, 2 held).
static u32                    g_closer_fail_spawns;
static u32                    g_closer_fail_nodes;
static u32                    g_closer_hold;

static bool closer_spawn(void);

static bool closer_knob_take(u32 *knob) {
    u32 n = __atomic_load_n(knob, __ATOMIC_RELAXED);
    while (n > 0) {
        if (__atomic_compare_exchange_n(knob, &n, n - 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

static struct p9_closer_entry *closer_entry_alloc(void) {
    if (closer_knob_take(&g_closer_fail_nodes)) return NULL;
    struct p9_closer_entry *e = kmalloc(sizeof(*e), 0);
    if (e) e->own = false;
    return e;
}

// Under g_closer_lock. A kick sets the flag before the wakeup, so a closer
// between its unlock and its tsleep sees it at the sleep's first cond check.
static void closer_kick_locked(struct p9_closer *k) {
    __atomic_store_n(&k->kicked, true, __ATOMIC_RELEASE);
    (void)wakeup(&k->r);
}

static void closer_enqueue_locked(struct p9_attached *a,
                                  struct p9_closer_entry *e) {
    e->next = NULL;
    if (a->closer_tail) a->closer_tail->next = e;
    else                a->closer_head = e;
    a->closer_tail = e;
    __atomic_store_n(&a->closes_queued, a->closes_queued + 1u, __ATOMIC_RELEASE);
    g_closer_st.pending++;
    if (e->job && !e->own) g_closer_st.jobs_left++;
    // A busy session's closer takes the entry before it lets go of the
    // session; a queued one is already waiting for a closer.
    if (a->closer_busy || a->closer_queued) return;
    a->closer_queued = true;
    a->closer_next   = NULL;
    if (g_closer_runq_tail) g_closer_runq_tail->closer_next = a;
    else                    g_closer_runq_head = a;
    g_closer_runq_tail = a;
    if (g_closer_idle) closer_kick_locked(g_closer_idle);
}

// Under g_closer_lock. A session waits, no closer is idle and none is starting:
// the spare the last busy closer spawned failed, and that closer may be waiting
// on a server that never answers. True: the caller spawns one, once it has let go
// of the lock, so that no session waits on another session's server.
static bool closer_wanted_locked(void) {
    if (!g_closer_runq_head || g_closer_idle || g_closer_spawning) return false;
    g_closer_spawning = true;
    return true;
}

int p9_attached_defer_close(struct p9_attached *a, u32 fid,
                            struct p9_close_job *job) {
    if (!a || a->magic != P9_ATTACHED_MAGIC) return -1;
    struct p9_closer_entry *e = closer_entry_alloc();
    if (!e) return -1;
    e->fid    = fid;
    e->job    = job;
    e->exempt = p9_client_caller_exempt();
    // The kernel takes the clunk over (ARCH 21.12 part 7): the binder is
    // uncharged, and a walk at its limit waits for the closer's push.
    if (fid != P9_NOFID) (void)p9_client_fid_queue(a->client, fid, e->exempt);
    p9_attached_ref(a);          // the entry's; the caller's own keeps it above 0
    spin_lock(&g_closer_lock);
    closer_enqueue_locked(a, e);
    if (job) __atomic_store_n(&job->queued, true, __ATOMIC_RELEASE);
    bool spawn = closer_wanted_locked();
    spin_unlock(&g_closer_lock);
    if (spawn) (void)closer_spawn();
    return 0;
}

int p9_attached_defer_clunk(struct p9_attached *a, u32 fid) {
    return p9_attached_defer_close(a, fid, NULL);
}

u64 p9_attached_closes_owed(struct p9_attached *a) {
    if (!a || a->magic != P9_ATTACHED_MAGIC) return 0;
    if (__atomic_load_n(&a->closer_thread, __ATOMIC_RELAXED) == current_thread()) return 0;
    u64 queued = __atomic_load_n(&a->closes_queued, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&a->closes_done, __ATOMIC_ACQUIRE) < queued ? queued : 0;
}

static int closes_wait_cond(void *arg) {
    return ((const struct poll_waiter *)arg)->ready ? 1 : 0;
}

// The entry may stand behind closers that all wait on servers which never answer,
// their last spare refused for want of memory. Nobody else looks at that again
// while no close comes and no closer finishes, so the wait does, at every nap. It
// gives up only while its own session waits for a closer: one that is being served
// gets its room when its server answers, whatever other session is refused one.
int p9_attached_closes_wait(struct p9_attached *a, u64 upto) {
    struct Rendez      r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    u64 nap     = CLOSER_RETRY_NS_MIN;
    u32 refused = 0;
    for (bool first = true;; first = false) {
        // The hook first, then the count: closer_serve moves the count and then
        // walks the list.
        pw.ready = false;
        poll_waiter_list_register(&a->closes_waiters, &pw);
        int  sr   = TSLEEP_AWOKEN;
        bool done = __atomic_load_n(&a->closes_done, __ATOMIC_ACQUIRE) >= upto;
        if (!done) {
            spin_lock(&g_closer_lock);
            if (first) g_closer_st.room_waits++;
            bool waits = a->closer_queued;
            bool spawn = closer_wanted_locked();
            spin_unlock(&g_closer_lock);
            bool got = spawn && closer_spawn();
            if (got || !waits) refused = 0;
            else if (spawn)    refused++;
            if (refused < CLOSER_RETRIES)
                sr = tsleep_noteintr(&r, closes_wait_cond, &pw, timer_now_ns() + nap);
            if (nap < CLOSES_NAP_NS_MAX) nap *= 2u;
        }
        poll_waiter_list_unregister(&pw);
        if (done)                      return 0;
        if (sr == TSLEEP_INTR)         return -T_E_IO;
        if (sr == TSLEEP_NOTEINTR)     return -T_E_INTR;
        if (refused >= CLOSER_RETRIES) return -T_E_NOSPC;
    }
}

void p9_closers_look(void) {
    spin_lock(&g_closer_lock);
    bool spawn = closer_wanted_locked();
    spin_unlock(&g_closer_lock);
    if (spawn) (void)closer_spawn();
}

// A reference for a caller that holds none, a holder's as p9_attached_ref's is: fails
// once the count reached 0, when the session is being torn down and its fids die with it.
static bool attached_tryref(struct p9_attached *a) {
    int old = __atomic_load_n(&a->ref, __ATOMIC_RELAXED);
    while (old > 0) {
        if (__atomic_compare_exchange_n(&a->ref, &old, old + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_fetch_add(&a->held, 1, __ATOMIC_RELAXED);
            return true;
        }
    }
    return false;
}

// The client's orphan sink: a flushed or abandoned walk's late reply bound a
// new fid nobody owns. Called under c->lock by whichever thread dispatched the
// reply, holding no reference on `a`; c is alive, so `a` is. The allocation
// comes first so a failed tryref never needs an unref, whose last drop would
// tear the session down under c->lock. Under c->lock it only queues, never
// spawns (a thread's stack allocation and the Proc table lock): with every
// closer busy and the last spawn failed, the entry waits for the next
// hand-off, or for a closer to finish its session.
static int attached_orphan_sink(void *arg, u32 fid, bool exempt) {
    struct p9_attached *a = (struct p9_attached *)arg;
    if (!a || a->magic != P9_ATTACHED_MAGIC) return -1;
    struct p9_closer_entry *e = closer_entry_alloc();
    if (!e) {
        // The fid stays bound. On a live session the server keeps it until
        // the session ends: a leak, reported like the hand-off's. A session
        // that died, or is being torn down, takes its fids with it.
        struct p9_client *c = a->client;
        if (!c->dead && p9_session_is_open(&c->session) &&
            __atomic_load_n(&a->ref, __ATOMIC_ACQUIRE) > 0)
            p9_clunk_refused(fid, -T_E_NOMEM);
        return -1;
    }
    if (!attached_tryref(a)) { kfree(e); return -1; }
    e->fid    = fid;
    e->job    = NULL;
    e->exempt = exempt;
    spin_lock(&g_closer_lock);
    closer_enqueue_locked(a, e);
    spin_unlock(&g_closer_lock);
    return 0;
}

static int late_shares_run(struct p9_close_job *job, struct p9_client *c, u32 fid) {
    (void)fid;
    struct p9_late_shares *l = (struct p9_late_shares *)job;
    for (;;) {
        spin_lock(&g_closer_lock);
        const bool any = l->n != 0;
        const u64  id  = any ? l->id[--l->n] : 0;
        if (!any) l->queued = false;         // the next one queues the entry again
        spin_unlock(&g_closer_lock);
        if (!any) return 0;
        weft_share_give_back(id, c->server_stripes);
    }
}

static void late_shares_release(struct p9_close_job *job) { (void)job; }

// The client's share sink, under the orphan sink's rules. The registry is not asked here: a
// claim takes the process table's lock, and the last hold of a block frees it.
static int attached_share_sink(void *arg, u64 share_id) {
    struct p9_attached *a = (struct p9_attached *)arg;
    if (!a || a->magic != P9_ATTACHED_MAGIC) return -1;
    struct p9_late_shares *l = a->late;
    spin_lock(&g_closer_lock);
    // A server may have one share for many askers (netd, for a flow): it goes back once.
    bool there = false;
    for (u32 i = 0; i < l->n && !there; i++) there = l->id[i] == share_id;
    // One reference while the entry is queued, as every entry has.
    const bool takes = there || (l->n < WEFT_MAX_SHARES && (l->queued || attached_tryref(a)));
    if (takes && !there) l->id[l->n++] = share_id;
    if (takes && !l->queued) {
        l->queued = true;
        closer_enqueue_locked(a, &l->entry);
    }
    spin_unlock(&g_closer_lock);
    return takes ? 0 : -1;
}

#ifdef KERNEL_TESTS
void p9_late_shares_full_for_test(struct p9_attached *a, bool full) {
    spin_lock(&g_closer_lock);
    a->late->queued = full;
    a->late->n      = full ? WEFT_MAX_SHARES : 0u;
    for (u32 i = 0; i < WEFT_MAX_SHARES; i++) a->late->id[i] = ~(u64)i;
    spin_unlock(&g_closer_lock);
}
#endif

static bool g_clunk_refused_quiet;

void p9_clunk_refused_quiet_for_test(bool quiet) {
    __atomic_store_n(&g_clunk_refused_quiet, quiet, __ATOMIC_RELAXED);
}

// The longest line of the three below is 58 bytes. They stand at the bottom of the deepest chains there
// are: a full-size line would cost every close 192 bytes of the kernel stack.
#define CLOSE_LINE_MAX 64u

void p9_clunk_refused(u32 fid, int rc) {
    spin_lock(&g_closer_lock);
    g_closer_st.live_refusals++;
    spin_unlock(&g_closer_lock);
    if (__atomic_load_n(&g_clunk_refused_quiet, __ATOMIC_RELAXED)) return;
    u8 bytes[CLOSE_LINE_MAX];
    struct cons_diag_line dl;
    cons_diag_line_init(&dl, bytes, sizeof(bytes));
    cons_diag_line_puts(&dl, "9p: close: clunk of fid ");
    cons_diag_line_putdec(&dl, (u64)fid);
    cons_diag_line_puts(&dl, " refused rc ");
    cons_diag_line_putdec(&dl, (u64)(rc < 0 ? -rc : rc));
    cons_diag_line_puts(&dl, "\n");
    cons_diag_line_emit(&dl);
}

static bool g_close_flush_quiet;

void p9_close_flush_quiet_for_test(bool quiet) {
    __atomic_store_n(&g_close_flush_quiet, quiet, __ATOMIC_RELAXED);
}

void p9_close_flush_failed(u32 fid, int rc) {
    if (__atomic_load_n(&g_close_flush_quiet, __ATOMIC_RELAXED)) return;
    u8 bytes[CLOSE_LINE_MAX];
    struct cons_diag_line dl;
    cons_diag_line_init(&dl, bytes, sizeof(bytes));
    cons_diag_line_puts(&dl, "9p: close: flush of fid ");
    cons_diag_line_putdec(&dl, (u64)fid);
    cons_diag_line_puts(&dl, " failed rc ");
    cons_diag_line_putdec(&dl, (u64)(rc < 0 ? -rc : rc));
    cons_diag_line_puts(&dl, "\n");
    cons_diag_line_emit(&dl);
}

void p9_close_unlock_lost(u32 fid, int rc) {
    spin_lock(&g_closer_lock);
    g_closer_st.unlocks_lost++;
    spin_unlock(&g_closer_lock);
    if (__atomic_load_n(&g_close_flush_quiet, __ATOMIC_RELAXED)) return;
    u8 bytes[CLOSE_LINE_MAX];
    struct cons_diag_line dl;
    cons_diag_line_init(&dl, bytes, sizeof(bytes));
    cons_diag_line_puts(&dl, "9p: close: unlock of fid ");
    cons_diag_line_putdec(&dl, (u64)fid);
    cons_diag_line_puts(&dl, " failed rc ");
    cons_diag_line_putdec(&dl, (u64)(rc < 0 ? -rc : rc));
    cons_diag_line_puts(&dl, "\n");
    cons_diag_line_emit(&dl);
}

static int closer_never_cond(void *arg) {
    (void)arg;
    return 0;
}

// Run a close job, again after a wait, a bounded number of times, while the fid is
// still bound on a live session: a walk may have found no memory (-P9_E_NOMEM) and
// a server's EIO may pass, and a resend of the run's explicit offsets is idempotent.
// A job alone names no fid and runs once: it flushes as an open does, which drops
// the run on a failure. Nobody wakes a busy closer's Rendez (kicks go to the idle
// closer), so each wait runs to its deadline.
static int closer_run_job(struct p9_closer *self, struct p9_attached *a,
                          struct p9_closer_entry *e) {
    u64 backoff = CLOSER_RETRY_NS_MIN;
    for (u32 tries = 0;; tries++) {
        int rc = e->job->run(e->job, a->client, e->fid);
        if ((rc != -P9_E_IO && rc != -P9_E_NOMEM) || tries >= CLOSER_RETRIES ||
            !p9_client_fid_held(a->client, e->fid))
            return rc;
        (void)tsleep(&self->r, closer_never_cond, NULL, timer_now_ns() + backoff);
        backoff *= 2;
    }
}

// Send every deferred Tclunk of `a`, each after its close job if it has one,
// which this closer took off the run-queue (closer_busy). Each entry's
// reference is dropped outside the lock: the last drop tears the session
// down, which may close Spoors and queue again. While entries remain they
// hold references, so `a` outlives each unref but the last; the closer lets
// go of `a` (closer_busy = false) before that one.
static void closer_serve(struct p9_closer *self, struct p9_attached *a) {
    __atomic_store_n(&a->closer_thread, current_thread(), __ATOMIC_RELAXED);
    for (;;) {
        spin_lock(&g_closer_lock);
        struct p9_closer_entry *e = a->closer_head;
        a->closer_head = e->next;
        if (!a->closer_head) a->closer_tail = NULL;
        spin_unlock(&g_closer_lock);

        // A close job first: its writes need the fid bound. Its failure on a
        // live session loses bytes write() reported written, so it is loud.
        int  jrc   = e->job ? closer_run_job(self, a, e) : 0;
        bool jlost = jrc != 0 && p9_client_fid_held(a->client, e->fid);
        if (jlost) p9_close_flush_failed(e->fid, jrc);

        // A job alone (fid P9_NOFID) has no Tclunk to send. Its failure stays
        // with the open file it wrote for: the run is dropped and the error
        // latches for that open's next write, fsync or close. Past that open's
        // last close nobody reads the latch, so that close reports it, or whoever
        // loses the run after it (p9_close_job_lost). A flush a death
        // cancelled keeps its run for the close that follows.
        bool clunk = e->fid != P9_NOFID;
        // A closer is kproc's, which never dies and never stops, so its Tclunk waits
        // for what it needs and is never refused on a live session.
        int  rc   = clunk ? p9_client_clunk_async_for(a->client, e->fid, e->exempt) : 0;
        bool live = rc != 0 && p9_client_fid_held(a->client, e->fid);
        if (live) p9_clunk_refused(e->fid, rc);
        // A sent Tclunk ended the fid's queuing at its build; one never sent
        // leaves nothing for a walk to wait for.
        if (clunk && rc != 0) p9_client_fid_unqueue(a->client, e->fid);

        // The job lets go before its entry counts as done. Its reference can be the
        // open's last (the ager's jobs hold one, LARDER-DESIGN 12.7), and then this is
        // where the file's Tclunk goes out: an op that waits for the room it gives back
        // (p9_attached_closes_wait) is sent once more, and must come behind it. A job's own
        // entry may be queued again since its run ended; `own` and `job` are never written
        // after the entry is made, so they are read here, and nothing of it below.
        const bool own = e->own, lone = e->job != NULL && !own;
        if (e->job) e->job->release(e->job);

        spin_lock(&g_closer_lock);
        if (clunk) {
            if (rc == 0)   g_closer_st.sent++;
            else if (live) g_closer_st.refused++;
            else           g_closer_st.dropped++; // the session died: its fids too
        }
        if (lone) {
            g_closer_st.jobs++;
            g_closer_st.jobs_left--;
        }
        if (jlost)     g_closer_st.job_errors++;
        g_closer_st.pending--;
        __atomic_store_n(&a->closes_done, a->closes_done + 1u, __ATOMIC_RELEASE);
        bool done = a->closer_head == NULL;
        if (done) {
            // Before the session is let go: the next closer names itself.
            __atomic_store_n(&a->closer_thread, NULL, __ATOMIC_RELAXED);
            a->closer_busy = false;
        }
        spin_unlock(&g_closer_lock);
        poll_waiter_list_wake(&a->closes_waiters);    // the entry's reference holds `a`

        if (!own) kfree(e);
        p9_attached_unref(a);
        if (done) return;
    }
}

// Under g_closer_lock: unlink the retired closers that have reached their
// terminal switch. The caller frees them after dropping the lock.
static struct p9_closer *closer_take_reapable_locked(void) {
    struct p9_closer *out = NULL;
    struct p9_closer **pp = &g_closer_retired;
    while (*pp) {
        struct p9_closer *k = *pp;
        if (__atomic_load_n(&k->exited, __ATOMIC_ACQUIRE)) {
            *pp = k->next;
            k->next = out;
            out = k;
            g_closer_st.retired--;
            g_closer_st.reaped++;
        } else {
            pp = &k->next;
        }
    }
    return out;
}

// exited (ACQUIRE, above) pairs with the terminal RELEASE store, so each
// thread is EXITING and past every use of its struct; thread_free spins on
// on_cpu for the switch-away still in flight.
static void closer_free_reaped(struct p9_closer *list) {
    while (list) {
        struct p9_closer *k = list;
        list = k->next;
        thread_free(k->thread);
        kfree(k);
    }
}

__attribute__((noreturn))
static void closer_retire(struct p9_closer *self) {
    // The loom SQPOLL terminal: IRQs masked across the state write and the
    // RELEASE so no preempt lands between them, then a switch that never
    // returns (EXITING is never re-enqueued).
    (void)spin_lock_irqsave(NULL);
    thread_kthread_retire();   // the EXITING commit, under its Proc's threads_lock
    __atomic_store_n(&self->exited, true, __ATOMIC_RELEASE);
    sched();
    extinction("p9 closer: returned from its terminal sched");
}

static int closer_kicked_cond(void *arg) {
    struct p9_closer *k = (struct p9_closer *)arg;
    return __atomic_load_n(&k->kicked, __ATOMIC_ACQUIRE) ? 1 : 0;
}

static void closer_main(void *arg) {
    struct p9_closer *self = (struct p9_closer *)arg;
    for (;;) {
        spin_lock(&g_closer_lock);
        if (!self->started) {
            // This closer's spawn ends here, where it can take work, not at
            // its creation: a hand-off in between would spawn a second spare.
            self->started     = true;
            g_closer_spawning = false;
        }
        if (g_closer_idle == self) g_closer_idle = NULL;
        struct p9_closer   *reap = closer_take_reapable_locked();
        struct p9_attached *a    = g_closer_runq_head;
        if (a) {
            g_closer_runq_head = a->closer_next;
            if (!g_closer_runq_head) g_closer_runq_tail = NULL;
            a->closer_next   = NULL;
            a->closer_queued = false;
            a->closer_busy   = true;
            // A spare, so a session that queues while this one is served --
            // or while its server never answers -- finds a closer.
            bool spawn = !g_closer_idle && !g_closer_spawning;
            if (spawn) g_closer_spawning = true;
            spin_unlock(&g_closer_lock);
            closer_free_reaped(reap);
            if (spawn) (void)closer_spawn();
            closer_serve(self, a);
            continue;
        }
        if (g_closer_idle) {
            // Another closer is idle: retire, and kick it to reap this one.
            self->next       = g_closer_retired;
            g_closer_retired = self;
            g_closer_st.threads--;
            g_closer_st.retired++;
            closer_kick_locked(g_closer_idle);
            spin_unlock(&g_closer_lock);
            closer_free_reaped(reap);
            closer_retire(self);
        }
        g_closer_idle = self;
        __atomic_store_n(&self->kicked, false, __ATOMIC_RELAXED);
        u64 deadline = g_closer_retired ? timer_now_ns() + CLOSER_REAP_NS : 0;
        spin_unlock(&g_closer_lock);
        closer_free_reaped(reap);
        (void)tsleep(&self->r, closer_kicked_cond, self, deadline);
    }
}

void p9_close_job_lost(u32 fid, int rc) {
    p9_close_flush_failed(fid, rc);
    spin_lock(&g_closer_lock);
    g_closer_st.job_errors++;
    spin_unlock(&g_closer_lock);
}

#ifdef KERNEL_TESTS
u32 p9_closer_fail_spawns_for_test(u32 n) {
    return __atomic_exchange_n(&g_closer_fail_spawns, n, __ATOMIC_RELAXED);
}

u32 p9_closer_fail_nodes_for_test(u32 n) {
    return __atomic_exchange_n(&g_closer_fail_nodes, n, __ATOMIC_RELAXED);
}

void p9_closer_hold_spawn_for_test(bool hold) {
    __atomic_store_n(&g_closer_hold, hold ? 1u : 0u, __ATOMIC_RELEASE);
}

bool p9_closer_spawn_held_for_test(void) {
    return __atomic_load_n(&g_closer_hold, __ATOMIC_ACQUIRE) == 2u;
}

u32 p9_closer_test_release_knobs(void) {
    u32 left = 0;
    if (__atomic_exchange_n(&g_closer_fail_spawns, 0u, __ATOMIC_RELAXED) != 0)
        left |= P9_CLOSER_TEST_KNOB_SPAWN;
    if (__atomic_exchange_n(&g_closer_fail_nodes, 0u, __ATOMIC_RELAXED) != 0)
        left |= P9_CLOSER_TEST_KNOB_NODE;
    if (__atomic_exchange_n(&g_closer_hold, 0u, __ATOMIC_ACQ_REL) != 0)
        left |= P9_CLOSER_TEST_KNOB_HOLD;
    if (__atomic_exchange_n(&g_close_flush_quiet, false, __ATOMIC_RELAXED))
        left |= P9_CLOSER_TEST_KNOB_QUIET;
    if (__atomic_exchange_n(&g_clunk_refused_quiet, false, __ATOMIC_RELAXED))
        left |= P9_CLOSER_TEST_KNOB_CLUNK_QUIET;
    return left;
}
#endif

static void closer_spawn_hold_for_test(void) {
    u32 armed = 1u;
    if (!__atomic_compare_exchange_n(&g_closer_hold, &armed, 2u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    while (__atomic_load_n(&g_closer_hold, __ATOMIC_ACQUIRE) == 2u) sched();
}

// A closer is created with g_closer_spawning set -- by the closer that took
// work, by a hand-off that found every closer busy, or by the boot start --
// and clears it at its first loop top. A hand-off made while the spawn runs
// sees the flag and leaves the spare to it, so a failed attempt tries again
// while a session waits and no closer is idle. After CLOSER_SPAWN_TRIES
// failures (memory is short) it clears the flag, and a waiting session waits
// for the next hand-off, or for a closer to finish its session.
static bool closer_spawn(void) {
    for (u32 tries = 1;; tries++) {
        struct p9_closer *k = closer_knob_take(&g_closer_fail_spawns) ? NULL :
                              kmalloc(sizeof(*k), KP_ZERO);
        struct Thread    *t = NULL;
        if (k) {
            rendez_init(&k->r);
            t = thread_create_with_arg(kproc(), closer_main, k);
            if (t) k->thread = t;
        }
        if (t) {
            spin_lock(&g_closer_lock);
            g_closer_st.threads++;
            g_closer_st.spawned++;
            spin_unlock(&g_closer_lock);
            closer_spawn_hold_for_test();
            ready(t);
            return true;
        }
        kfree(k);
        closer_spawn_hold_for_test();
        spin_lock(&g_closer_lock);
        g_closer_st.spawn_failed++;
        bool again = g_closer_runq_head && !g_closer_idle &&
                     tries < CLOSER_SPAWN_TRIES;
        if (!again) g_closer_spawning = false;
        spin_unlock(&g_closer_lock);
        if (!again) return false;
    }
}

int p9_closer_start(void) {
    spin_lock(&g_closer_lock);
    g_closer_spawning = true;
    spin_unlock(&g_closer_lock);
    return closer_spawn() ? 0 : -1;
}

u32 p9_closer_jobs_left(void) {
    spin_lock(&g_closer_lock);
    u32 n = g_closer_st.jobs_left;
    spin_unlock(&g_closer_lock);
    return n;
}

#ifdef KERNEL_TESTS
void p9_closer_stats(struct p9_closer_stats *out) {
    if (!out) return;
    spin_lock(&g_closer_lock);
    *out             = g_closer_st;
    out->idle        = g_closer_idle ? 1u : 0u;
    out->idle_parked = g_closer_idle &&
        __atomic_load_n(&g_closer_idle->thread->state, __ATOMIC_ACQUIRE) ==
            THREAD_SLEEPING ? 1u : 0u;
    out->runq = 0;
    for (struct p9_attached *a = g_closer_runq_head; a; a = a->closer_next)
        out->runq++;
    spin_unlock(&g_closer_lock);
}
#endif // KERNEL_TESTS

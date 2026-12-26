// srvconn — a kernel-minted /srv connection (P5-corvus-srv-impl-a3a).
//
// Per CORVUS-DESIGN.md §6.2 + §6.3. See <thylacine/srvconn.h> for the
// design: the bidirectional byte transport, the tsleep-bounded client
// recv, by-value peer identity, and teardown ordering.
//
// This chunk lands the SrvConn object + its transport + lifecycle. The
// devsrv walk/open path, the bounded accept queue, and SYS_SRV_ACCEPT /
// SYS_SRV_PEER are P5-corvus-srv-impl-a3b / -a3c.

#include <thylacine/extinction.h>
#include <thylacine/errno.h>
#include <thylacine/devsrv.h>  // SRV_MAX_CONNS: shared admission bound
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/srvconn.h>
#include <thylacine/thread.h>   // 11b-9p: current_thread() -> recv_caught_ok gate
#include <thylacine/types.h>
#include <atomic_lse.h>   // t_atomic_fetch_{add_relaxed,sub_acqrel}_int (W1.5 LSE-patchable refcount)

#include "../arch/arm64/timer.h"
#include "../mm/slub.h"

// SRVCONN_ROOT_FID moved to <thylacine/srvconn.h> (stalk-3b-β) so the shared
// srvconn_attach_dev9p_root helper (9p_attach.c) can pass the same root fid.

_Static_assert(4u * SRVCONN_MSIZE == SRV_CREDIT_BYTES * SRV_CREDIT_DEFAULT,
               "default ring allocation must match its admission charge");
_Static_assert(4u * SRVCONN_BULK_MSIZE == SRV_CREDIT_BYTES * SRV_CREDIT_BULK,
               "bulk ring allocation must match its admission charge");
_Static_assert(SRV_CREDITS_DOMAIN <= SRV_CREDITS_SESSIONS &&
               SRV_CREDITS_SESSIONS < SRV_CREDITS_GLOBAL,
               "session partition must preserve boot margin");

static u64 g_srvconn_created;
static u64 g_srvconn_freed;

// D7 admission is one transaction: an over-limit session must never reserve
// boot's margin, even transiently. No allocation or final free under this lock.
struct SrvDomain {
    int ref;
    u32 used, credits;
};
static spin_lock_t g_srv_admission_lock;
static u32 g_srvconn_reserved, g_srvconn_session_reserved, g_srv_domains;
static u32 g_srvconn_credits, g_srvconn_session_credits;

struct SrvDomain *srv_domain_create(int *err) {
    spin_lock(&g_srv_admission_lock);
    bool full = g_srv_domains >= SRV_MAX_DOMAINS;
    if (!full) g_srv_domains++;
    spin_unlock(&g_srv_admission_lock);
    if (full) { if (err) *err = -T_E_NOSPC; return NULL; }
    struct SrvDomain *d = kmalloc(sizeof(*d), KP_ZERO);
    if (!d) {
        spin_lock(&g_srv_admission_lock);
        g_srv_domains--;
        spin_unlock(&g_srv_admission_lock);
        if (err) *err = -T_E_NOMEM;
        return NULL;
    }
    d->ref = 1;
    if (err) *err = 0;
    return d;
}

static void srv_domain_ref(struct SrvDomain *d) {
    if (d && __atomic_fetch_add(&d->ref, 1, __ATOMIC_RELAXED) <= 0)
        extinction("srv_domain_ref: dead domain");
}

void srv_domain_unref(struct SrvDomain *d) {
    if (!d) return; // NULL denotes boot, which has no session partition.
    int pre = __atomic_fetch_sub(&d->ref, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0) extinction("srv_domain_unref: underflow");
    if (pre != 1) return;
    if (d->used || d->credits) extinction("srv_domain_unref: charged domain");
    kfree(d);
    spin_lock(&g_srv_admission_lock);
    if (!g_srv_domains) extinction("srv_domain_unref: domain count");
    g_srv_domains--;
    spin_unlock(&g_srv_admission_lock);
}

static bool srvconn_reserve(struct SrvDomain *d, u32 charge) {
    spin_lock(&g_srv_admission_lock);
    // Subtraction is safe: these counters are maintained within their bounds.
    // Check all partitions before changing any; a refused session cannot even
    // transiently borrow boot's margin. Only the two validated classes enter.
    bool ok = charge <= SRV_CREDITS_GLOBAL - g_srvconn_credits &&
        (!d || (charge <= SRV_CREDITS_DOMAIN - d->credits &&
                charge <= SRV_CREDITS_SESSIONS - g_srvconn_session_credits));
    if (ok) {
        g_srvconn_reserved++;
        g_srvconn_credits += charge;
        if (d) {
            d->used++; d->credits += charge;
            g_srvconn_session_reserved++; g_srvconn_session_credits += charge;
            srv_domain_ref(d);
        }
    }
    spin_unlock(&g_srv_admission_lock);
    return ok;
}

static void srvconn_unreserve(struct SrvDomain *d, u32 charge) {
    spin_lock(&g_srv_admission_lock);
    if ((charge != SRV_CREDIT_DEFAULT && charge != SRV_CREDIT_BULK) ||
        !g_srvconn_reserved || g_srvconn_credits < charge ||
        (d && (!d->used || !g_srvconn_session_reserved ||
               d->credits < charge || g_srvconn_session_credits < charge)))
        extinction("srvconn_unreserve: corrupt admission count");
    g_srvconn_reserved--; g_srvconn_credits -= charge;
    if (d) {
        d->used--; d->credits -= charge;
        g_srvconn_session_reserved--; g_srvconn_session_credits -= charge;
    }
    spin_unlock(&g_srv_admission_lock);
    srv_domain_unref(d);
}

void srv_domain_snapshot(struct SrvDomain *d, struct srv_admission_snapshot *out) {
    spin_lock(&g_srv_admission_lock);
    *out = (struct srv_admission_snapshot) {
        .local_count = d ? d->used : g_srvconn_reserved - g_srvconn_session_reserved,
        .session_count = g_srvconn_session_reserved, .global_count = g_srvconn_reserved,
        .domains = g_srv_domains,
        .local_credits = d ? d->credits : g_srvconn_credits - g_srvconn_session_credits,
        .session_credits = g_srvconn_session_credits, .global_credits = g_srvconn_credits,
    };
    spin_unlock(&g_srv_admission_lock);
}

#ifdef KERNEL_TESTS
void srv_domain_counts(struct SrvDomain *d, u32 *local, u32 *sessions,
                       u32 *global, u32 *domains) {
    struct srv_admission_snapshot s;
    srv_domain_snapshot(d, &s);
    if (local) *local = s.local_count;
    if (sessions) *sessions = s.session_count;
    if (global) *global = s.global_count;
    if (domains) *domains = s.domains;
}
#endif // KERNEL_TESTS

// #210: the /ctl/9p-sessions registry — every live SrvConn, singly linked
// through cn->ctl_next. A zeroed spin_lock_t is the unlocked form (the
// chan_init convention). Lock order: g_srvconn_ctl_lock -> ch->lock (the
// walker snapshots chans while holding the registry lock); the unlink
// path takes ONLY the registry lock, so there is no inversion. Unlink
// runs on the last unref BEFORE teardown/free — the walker holds the
// registry lock across its whole walk, so it can never reach a conn
// whose free has begun.
static spin_lock_t     g_srvconn_ctl_lock;
static struct SrvConn *g_srvconn_ctl_head;

static void srvconn_ctl_link(struct SrvConn *cn) {
    spin_lock(&g_srvconn_ctl_lock);
    cn->ctl_next       = g_srvconn_ctl_head;
    g_srvconn_ctl_head = cn;
    spin_unlock(&g_srvconn_ctl_lock);
}

static void srvconn_ctl_unlink(struct SrvConn *cn) {
    spin_lock(&g_srvconn_ctl_lock);
    struct SrvConn **pp = &g_srvconn_ctl_head;
    while (*pp && *pp != cn) pp = &(*pp)->ctl_next;
    if (*pp) *pp = cn->ctl_next;
    spin_unlock(&g_srvconn_ctl_lock);
    cn->ctl_next = NULL;
}

void srvconn_vouchers_end(const struct voucher_maker *maker) {
    struct voucher *gone = NULL;
    spin_lock(&g_srvconn_ctl_lock);
    for (struct SrvConn *cn = g_srvconn_ctl_head; cn; cn = cn->ctl_next)
        voucher_take_maker(&cn->vouchers, maker, &gone);
    spin_unlock(&g_srvconn_ctl_lock);
    vouchers_end(gone);
}

#ifdef KERNEL_TESTS
// Off the list: a last unref still to come unlinks nothing. Its vouchers end here, since the end of the program
// that made them looks for them on the list. Under the lock, which whoever frees the connection has to take first.
u32 srvconn_test_unlist(void) {
    u32 n = 0;
    spin_lock(&g_srvconn_ctl_lock);
    for (struct SrvConn *cn = g_srvconn_ctl_head, *next; cn; cn = next, n++) {
        next = cn->ctl_next;
        cn->ctl_next = NULL;
        voucher_list_close(&cn->vouchers);
    }
    g_srvconn_ctl_head = NULL;
    spin_unlock(&g_srvconn_ctl_lock);
    return n;
}
#endif

// =============================================================================
// Ring buffer ops. PRECONDITION: the caller holds the channel's lock.
// =============================================================================

// chan_copy — kernel<->ring segment copy, 8 bytes at a time with byte
// tail. Every FS byte crosses these rings twice (produce + consume),
// and at the CF-3 B bulk frame size (128 KiB) a per-byte loop is real
// cost. The ring offsets drift to arbitrary alignment (9P frames have
// odd sizes), so the wide accesses use an aligned(1) may_alias type:
// well-defined C for unaligned access, and ARM64 kernel unaligned
// loads/stores are architecturally fine (SCTLR_EL1.A == 0, the CF-3 A
// bulk-uaccess precedent) — clang emits plain ldur/stur.
typedef u64 __attribute__((aligned(1), may_alias)) u64_unaligned;
static void chan_copy(u8 *dst, const u8 *src, u32 len) {
    u32 i = 0;
    for (; i + 8u <= len; i += 8u) {
        *(u64_unaligned *)(dst + i) = *(const u64_unaligned *)(src + i);
    }
    for (; i < len; i++) dst[i] = src[i];
}

static long chan_ring_write(struct srvconn_chan *ch, const u8 *buf, long n) {
    if (n <= 0) return 0;

    u32 avail = ch->cap - ch->count;
    u32 want  = ((long)avail < n) ? avail : (u32)n;
    if (want == 0) return 0;

    // Two-segment copy: from head to end-of-buf, then wrap.
    u32 first = ch->cap - ch->head;
    if (first > want) first = want;
    chan_copy(ch->buf + ch->head, buf, first);
    chan_copy(ch->buf, buf + first, want - first);

    ch->head     = (ch->head + want) % ch->cap;
    ch->count   += want;
    ch->produced += want;          // #210: lifetime intake (ch->lock held)
    return (long)want;
}

// Servers that wait for a reader (srvconn.h, WHO READS). A mark stands only over
// bytes: it goes up over a full ring and falls with the last byte read, by
// whomever, or with the conn. So one grace buys a whole ring, and a reader that
// finds the ring empty has nothing more to do there.
static u32   g_srvconn_starved;             // conns marked starved now
static u32   g_srvconn_marks;               // marks ever put up
static void (*g_srvconn_starved_bell)(void);

void srvconn_set_starved_bell(void (*bell)(void)) {
    __atomic_store_n(&g_srvconn_starved_bell, bell, __ATOMIC_RELEASE);
}

void srvconn_ring_bell(void) {
    void (*bell)(void) = __atomic_load_n(&g_srvconn_starved_bell, __ATOMIC_ACQUIRE);
    if (bell) bell();
}

bool srvconn_any_starved(void) {
    return __atomic_load_n(&g_srvconn_starved, __ATOMIC_ACQUIRE) != 0;
}

#ifdef KERNEL_TESTS
void srvconn_count_starved_for_test(int by) {
    __atomic_fetch_add(&g_srvconn_starved, (u32)by, __ATOMIC_RELEASE);
}

u32 srvconn_marks_for_test(void) {
    return __atomic_load_n(&g_srvconn_marks, __ATOMIC_RELAXED);
}
#endif

bool srvconn_server_starved(const struct SrvConn *cn) {
    return cn && cn->magic == SRV_CONN_MAGIC &&
           __atomic_load_n(&cn->s2c.starved, __ATOMIC_ACQUIRE);
}

// ch->lock held.
static void chan_unmark_locked(struct srvconn_chan *ch) {
    if (!ch->starved) return;
    __atomic_store_n(&ch->starved, false, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&g_srvconn_starved, 1u, __ATOMIC_RELEASE);
}

static long chan_ring_read(struct srvconn_chan *ch, u8 *buf, long n) {
    if (n <= 0) return 0;

    u32 want = ((long)ch->count < n) ? ch->count : (u32)n;
    if (want == 0) return 0;

    u32 first = ch->cap - ch->tail;
    if (first > want) first = want;
    chan_copy(buf, ch->buf + ch->tail, first);
    chan_copy(buf + first, ch->buf, want - first);

    ch->tail     = (ch->tail + want) % ch->cap;
    ch->count   -= want;
    ch->consumed += want;          // #210: lifetime drain (ch->lock held)
    if (ch->count == 0) chan_unmark_locked(ch);
    return (long)want;
}

// =============================================================================
// Channel helpers.
// =============================================================================

static void chan_init(struct srvconn_chan *ch, u8 *buf, u32 cap) {
    // kmalloc(KP_ZERO) already zeroed the channel — a zeroed spin_lock_t
    // is the unlocked form, a zeroed Rendez is {unlocked, no waiter}.
    // The explicit init is the documented contract (mirrors pipe.c).
    // `buf` is the heap ring storage (cap bytes), owned by the SrvConn.
    spin_lock_init(&ch->lock);
    ch->buf     = buf;
    ch->cap     = cap;
    ch->count   = 0;
    ch->head    = 0;
    ch->tail    = 0;
    ch->eof      = false;
    ch->reading  = false;
    ch->writing  = false;
    ch->starved  = false;
    ch->produced = 0;
    ch->consumed = 0;
    rendez_init(&ch->rendez);
    rendez_init(&ch->wrendez);
    poll_waiter_list_init(&ch->role_waiters);
}

// chan_cond_readable — tsleep's wait predicate for the blocking client
// recv. Reads count / eof WITHOUT the channel lock: tsleep evaluates it
// under rendez->lock, and the producer's path (chan_produce / chan_set_
// eof) mutates the channel under ch->lock and then calls wakeup(), whose
// rendez->lock acquisition provides the happens-before with this read.
// The discipline matches devpipe's cond_can_read (specs/pipe.tla).
static int chan_cond_readable(void *arg) {
    struct srvconn_chan *ch = (struct srvconn_chan *)arg;
    return (ch->count > 0) || ch->eof;
}

// chan_cond_writable — tsleep's wait predicate for the blocking server
// send (#348): the ring has room (count < cap) OR has latched EOF. Reads
// count / eof WITHOUT the channel lock for the same reason chan_cond_
// readable does — tsleep evaluates it under wrendez->lock, and the
// consumer's drain (srvconn_client_recv) decrements count under ch->lock
// then wakeup(wrendez), whose lock acquisition provides the happens-
// before with this read. The mirror of chan_cond_readable (specs/tsleep
// .tla register-then-observe). The `|| eof` means "stop blocking"
// (teardown), NOT "room available": a producer woken on eof re-runs
// chan_produce, observes eof, and fails -- it never writes a full+torn
// ring (#348 audit F3).
static int chan_cond_writable(void *arg) {
    struct srvconn_chan *ch = (struct srvconn_chan *)arg;
    return (ch->count < ch->cap) || ch->eof;
}

// The EL0 client's twins (devsrv's CSRVCLIENT arms; `arg` is the conn): they
// also stop blocking once the kernel 9P client takes the conn. The take sets
// kernel_attached under both channel locks and then wakes these rendezes, whose
// lock orders the flag before this read. A woken EL0 op re-reads the flag under
// the channel lock and ends without touching the ring, so a true cond never spins.
static int chan_cond_readable_el0(void *arg) {
    struct SrvConn *cn = (struct SrvConn *)arg;
    return chan_cond_readable(&cn->s2c) || srvconn_is_kernel_attached(cn);
}

static int chan_cond_writable_el0(void *arg) {
    struct SrvConn *cn = (struct SrvConn *)arg;
    return chan_cond_writable(&cn->c2s) || srvconn_is_kernel_attached(cn);
}

// =============================================================================
// Blocking-role acquisition (#354, CF-3 B).
//
// `reading` / `writing` are the single blocking-consumer / -producer ROLES:
// the holder is the only thread that may park on the direction's rendez /
// wrendez (each stays single-waiter — the audited #348/#349 machinery is
// untouched). Pre-#354 a contender was refused -1, which a POSIX server's
// write_full treats as fatal (the #348-audit F1 latent — LIVE once stratumd
// went threaded at CF-2, guarded only by its own write_mu). Now a contender
// PARKS on the chan's role_waiters list — each on its OWN stack Rendez via a
// poll_waiter, the #349 send_waiters_list multi-waiter pattern — until the
// holder releases (or teardown / deadline / death unwinds it), then
// re-contends under ch->lock.
//
// The wait conds read the role flag -- an EL0 contender's, the conn's
// kernel_attached flag too (M67) -- WITHOUT ch->lock: tsleep evaluates them
// under the waiter's own rendez lock, and the release path (and the take)
// mutates the flag under ch->lock then wakes through the role list (whose
// per-waiter rendez-lock acquisition provides the happens-before) — the
// established chan_cond_* discipline. They carry no eof term (below).
// =============================================================================

// The conds deliberately do NOT carry an `|| eof` term (audit F2): a
// contender woken by teardown while the unwinding holder still holds the
// role would find the cond instantly true again and busy-spin
// register->tsleep(AWOKEN)->re-check until the holder got scheduled.
// Liveness rests on the holder's GUARANTEED release instead: teardown
// wakes the holder (rendez/wrendez), every holder exit path releases,
// and the release wakes this list -- the contender then acquires and its
// op observes eof normally (residual drain / EOF / -1). The teardown-time
// role_waiters wake stays as defense in depth (a no-op sleep re-check).
static int role_cond_read_free(void *arg) {
    struct srvconn_chan *ch = (struct srvconn_chan *)arg;
    return !ch->reading;
}

static int role_cond_write_free(void *arg) {
    struct srvconn_chan *ch = (struct srvconn_chan *)arg;
    return !ch->writing;
}

// An EL0 contender's role wait ends at the take as well (it then answers
// CHAN_ROLE_TAKEN): the holder may keep the role past the take, as one stopped
// in its wait does until it resumes (M69).
struct role_wait {
    struct srvconn_chan   *ch;
    const struct SrvConn  *el0;
};

static int role_cond_read_free_el0(void *arg) {
    struct role_wait *w = (struct role_wait *)arg;
    return !w->ch->reading || srvconn_is_kernel_attached(w->el0);
}

static int role_cond_write_free_el0(void *arg) {
    struct role_wait *w = (struct role_wait *)arg;
    return !w->ch->writing || srvconn_is_kernel_attached(w->el0);
}

// chan_role_acquire's answers. Only CHAN_ROLE_HELD holds the role. tsleep's
// codes are not passed through: its TSLEEP_TIMEDOUT is 0, which a caller would
// read as the role held.
enum { CHAN_ROLE_HELD = 0, CHAN_ROLE_TIMEDOUT, CHAN_ROLE_INTR, CHAN_ROLE_TAKEN };

// chan_role_acquire — claim the blocking read (writer=false) or write
// (writer=true) role, parking until it frees. `deadline_ns` bounds the
// park (0 = indefinite; the absolute timer_now_ns timebase, same contract
// as tsleep). `el0` is the conn when an EL0 client op asks (devsrv's
// CSRVCLIENT arms), else NULL. Returns:
//   CHAN_ROLE_HELD      — role held; the caller MUST chan_role_release.
//   CHAN_ROLE_TIMEDOUT  — the deadline passed while parked (role NOT held).
//   CHAN_ROLE_INTR      — #811 death-interrupt while parked (role NOT held).
//   CHAN_ROLE_TAKEN     — `el0`'s conn is the kernel 9P client's
//                         (srvconn_set_kernel_attached): an EL0 client op takes
//                         no role there, and waits behind none (role NOT held).
static int chan_role_acquire(struct srvconn_chan *ch, bool writer,
                             u64 deadline_ns, const struct SrvConn *el0) {
    for (;;) {
        spin_lock(&ch->lock);
        if (el0 && srvconn_is_kernel_attached(el0)) {
            spin_unlock(&ch->lock);
            return CHAN_ROLE_TAKEN;
        }
        bool *role = writer ? &ch->writing : &ch->reading;
        if (!*role) {
            *role = true;
            spin_unlock(&ch->lock);
            return CHAN_ROLE_HELD;
        }
        // Held — park on the role list. register-then-observe: the hook is
        // registered under ch->lock BEFORE the flag is re-sampled by tsleep
        // under the waiter's rendez lock, so a concurrent release's
        // clear-then-wake is either captured by the cond re-check or
        // delivered to the registered hook — no lost wake (I-9; poll.tla).
        // The stack Rendez/hook outlive the sleep (unregistered below
        // before this frame pops — poll.tla NoStaleHook).
        struct Rendez      pr;
        struct poll_waiter pw;
        rendez_init(&pr);
        poll_waiter_init(&pw, &pr);
        poll_waiter_list_register(&ch->role_waiters, &pw);
        spin_unlock(&ch->lock);

        struct role_wait rw = { ch, el0 };
        int (*cond)(void *) =
            el0 ? (writer ? role_cond_write_free_el0 : role_cond_read_free_el0)
                : (writer ? role_cond_write_free : role_cond_read_free);
        int ts = tsleep(&pr, cond, el0 ? (void *)&rw : (void *)ch, deadline_ns);

        poll_waiter_list_unregister(&pw);
        if (ts == TSLEEP_TIMEDOUT) return CHAN_ROLE_TIMEDOUT;
        if (ts == TSLEEP_INTR)     return CHAN_ROLE_INTR;
        // AWOKEN — loop and re-contend (another contender may have won). An
        // EL0 contender parked before the take finds it here: the take walks
        // the role lists, and its condition reads the flag.
    }
}

// A walk owed past a 9P client's lock holds the conn until it ends (poll.h).
// A conn at zero is in its last unref: nothing polls it, so nothing is owed.
static bool srvconn_defer_tryget(void *owner) {
    struct SrvConn *cn = owner;
    int r = __atomic_load_n(&cn->ref, __ATOMIC_RELAXED);
    while (r > 0) {
        if (__atomic_compare_exchange_n(&cn->ref, &r, r + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

static void srvconn_defer_put(void *owner) {
    srvconn_unref(owner);
}

static const struct poll_defer_ops g_srvconn_defer_ops = {
    .tryget = srvconn_defer_tryget,
    .put    = srvconn_defer_put,
};

// chan_role_release — drop the role + wake every parked contender. The
// wake runs OUTSIDE ch->lock (poll_waiter_list_wake takes the list + each
// waiter's rendez lock — the chan_produce mutate-then-wake discipline).
static void chan_role_release(struct srvconn_chan *ch, bool writer) {
    spin_lock(&ch->lock);
    if (writer) ch->writing = false;
    else        ch->reading = false;
    spin_unlock(&ch->lock);
    poll_wake_deferred(&ch->role_owed);
}

// chan_produce — append `n` bytes; wake a blocked consumer. Returns
// bytes accepted (0..n), or -1 if this direction has latched EOF or, for an
// EL0 client's write (`el0` the conn, else NULL), once the kernel 9P client
// has taken the conn: read under the lock the write takes, so no EL0 byte
// enters c2s after the take.
static long chan_produce(struct srvconn_chan *ch, const u8 *buf, long n,
                         const struct SrvConn *el0) {
    spin_lock(&ch->lock);
    if (ch->eof || (el0 && srvconn_is_kernel_attached(el0))) {
        spin_unlock(&ch->lock);
        return -1;
    }
    long put = chan_ring_write(ch, buf, n);
    spin_unlock(&ch->lock);
    // Wake outside the channel lock — wakeup takes the rendez's own
    // lock; the discipline is devpipe_write's (specs/pipe.tla).
    if (put > 0) wakeup(&ch->rendez);
    return put;
}

// chan_consume_nonblock — drain up to `n` bytes without blocking.
// Returns bytes read (>0), 0 if empty-but-live, or -1 if EOF (the
// channel is torn down and drained).
static long chan_consume_nonblock(struct srvconn_chan *ch, u8 *buf, long n) {
    spin_lock(&ch->lock);
    if (ch->count > 0) {
        long got = chan_ring_read(ch, buf, n);
        spin_unlock(&ch->lock);
        // CF-3 B: draining made room -> wake a producer parked on wrendez
        // (srvconn_client_send_blocking on c2s; the #348 drain-wake
        // discipline, outside ch->lock). A no-op when nothing is parked.
        wakeup(&ch->wrendez);
        return got;
    }
    bool eof = ch->eof;
    spin_unlock(&ch->lock);
    return eof ? -1 : 0;
}

// A poll result promises some room, not an entire reply. Native event-loop
// servers need a try operation that never parks behind a client or a competing
// blocking I/O role. The same primitive serves POSIX O_NONBLOCK endpoints.
// `el0`: an EL0 op through devsrv. Its client arms (!server) end, the ring
// untouched, once the kernel 9P client has taken the conn -- read under the
// channel lock, so an op that passed devsrv's entry check before the take
// cannot reach the ring after it. The kernel's own client calls
// (p9_srvconn_progress_ops) pass false.
static long io_nonblock(struct SrvConn *cn, bool server, bool writing,
                        void *buf, long n, bool el0) {
    if (!cn || cn->magic != SRV_CONN_MAGIC || n < 0 || (!buf && n)) return -T_E_INVAL;
    if (!n) return 0;
    struct srvconn_chan *ch = server == writing ? &cn->s2c : &cn->c2s;
    spin_lock(&ch->lock);
    long rc;
    if (el0 && !server && srvconn_is_kernel_attached(cn)) rc = -1;
    else if (writing && ch->eof) rc = -T_E_PIPE;
    else if (writing ? ch->writing : ch->reading) rc = -T_E_AGAIN;
    else if (writing) {
        rc = chan_ring_write(ch, (const u8 *)buf, n);
        if (!rc) rc = -T_E_AGAIN;
    } else if (ch->count) rc = chan_ring_read(ch, (u8 *)buf, n);
    else rc = ch->eof ? 0 : -T_E_AGAIN;
    spin_unlock(&ch->lock);
    if (rc > 0) {
        wakeup(writing ? &ch->rendez : &ch->wrendez);
        // Wake endpoint pollers after releasing the channel lock: any ring
        // mutation is a readiness edge for ONE endpoint (srvconn_poll).
        poll_wake_deferred(&cn->poll_owed);
        // A server read of c2s frees the room a kernel client's frame waits for.
        if (server && !writing) poll_wake_deferred(&cn->room_owed);
        // Keep the existing completed-buffer diagnostic semantics. A short
        // nonblocking prefix is progress, but not a completed requested buffer.
        if (server && writing && rc == n) __atomic_fetch_add(&cn->s2c_frames, 1u, __ATOMIC_RELAXED);
    }
    return rc;
}

long srvconn_io_nonblock(struct SrvConn *cn, bool server, bool writing,
                        void *buf, long n) {
    return io_nonblock(cn, server, writing, buf, n, false);
}

long srvconn_io_nonblock_user(struct SrvConn *cn, bool server, bool writing,
                             void *buf, long n) {
    return io_nonblock(cn, server, writing, buf, n, true);
}

// (chan_set_eof was retired: srvconn_teardown latches BOTH directions'
// eof inside one dual-lock critical section — see its comment on why a
// per-direction latch would let a poller observe HUP without ERR.)

// =============================================================================
// Lifecycle.
// =============================================================================

struct SrvConn *srvconn_create_in(struct SrvDomain *domain, int *err,
                                  u64 peer_stripes, int peer_pid,
                                  u32 peer_principal, bool peer_console,
                                  u64 server_stripes, u32 server_principal,
                                  u32 msize) {
    // Exactly two ring classes at v1.0 (CF-3 B): the default and the
    // DMSRVBULK bulk class. Rejecting everything else keeps the ring
    // memory a two-point policy, not an arbitrary-size demand.
    if (err) *err = -T_E_INVAL;
    if (msize != SRVCONN_MSIZE && msize != SRVCONN_BULK_MSIZE) return NULL;
    if (err) *err = -T_E_NOSPC;
    u32 charge = msize == SRVCONN_MSIZE ? SRV_CREDIT_DEFAULT : SRV_CREDIT_BULK;
    if (!srvconn_reserve(domain, charge)) return NULL;
    if (err) *err = -T_E_NOMEM;

    struct SrvConn *cn = kmalloc(sizeof(*cn), KP_ZERO);
    if (!cn) {
        srvconn_unreserve(domain, charge);
        return NULL;
    }

    // Heap ring storage, 2x msize per direction (holds one whole msize
    // frame with a second in flight -- the #841 pipeline headroom the
    // inline SRVCONN_RING_CAP array provided at the default class).
    // KP_ZERO is hygiene, not correctness: chan_ring_read bounds every
    // copy-out by `count`, so uninitialized ring bytes never leave --
    // but conn creation is cold path and the zeroing is cheap insurance.
    u32 cap = 2u * msize;
    u8 *b_c2s = kmalloc(cap, KP_ZERO);
    u8 *b_s2c = b_c2s ? kmalloc(cap, KP_ZERO) : NULL;
    if (!b_c2s || !b_s2c) {
        kfree(b_c2s);
        kfree(cn);
        srvconn_unreserve(domain, charge);
        return NULL;
    }

    chan_init(&cn->c2s, b_c2s, cap);
    chan_init(&cn->s2c, b_s2c, cap);
    poll_waiter_list_init(&cn->poll_list);
    poll_deferred_init(&cn->c2s.role_owed, &cn->c2s.role_waiters,
                       &g_srvconn_defer_ops, cn);
    poll_deferred_init(&cn->s2c.role_owed, &cn->s2c.role_waiters,
                       &g_srvconn_defer_ops, cn);
    poll_deferred_init(&cn->poll_owed, &cn->poll_list, &g_srvconn_defer_ops, cn);
    poll_waiter_list_init(&cn->room_list);
    poll_deferred_init(&cn->room_owed, &cn->room_list, &g_srvconn_defer_ops, cn);

    spin_lock_init(&cn->lock);
    cn->domain             = domain;
    cn->credit_charge      = charge;
    cn->msize              = msize;
    cn->state              = SRVCONN_STATE_LIVE;
    cn->peer_stripes       = peer_stripes;
    cn->peer_pid           = peer_pid;
    cn->peer_principal     = peer_principal;
    cn->peer_console       = peer_console;
    cn->server_stripes     = server_stripes;
    cn->server_principal   = server_principal;
    cn->client_deadline_ns = 0;
    /* byte_mode = false by KP_ZERO; srvconn_set_byte_mode flips on after
     * mint if the service is SRV_MODE_BYTE (P6-pouch-sockets). */
    __atomic_store_n(&cn->ref, 1, __ATOMIC_RELAXED);

    // Publish the magic LAST — until this store the struct is not a
    // valid SrvConn, so a torn observer fast-fails the magic check.
    cn->magic = SRV_CONN_MAGIC;

    srvconn_ctl_link(cn);          // #210: visible to /ctl/9p-sessions
    __atomic_fetch_add(&g_srvconn_created, 1u, __ATOMIC_RELAXED);
    if (err) *err = 0;
    return cn;
}

#ifdef KERNEL_TESTS
struct SrvConn *srvconn_create(u64 peer_stripes, int peer_pid,
                               u32 peer_principal, bool peer_console,
                               u64 server_stripes, u32 server_principal,
                               u32 msize) {
    return srvconn_create_in(NULL, NULL, peer_stripes, peer_pid, peer_principal,
                             peer_console, server_stripes, server_principal, msize);
}
#endif // KERNEL_TESTS

void srvconn_ref(struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_ref: NULL or corrupted SrvConn");
    int pre = t_atomic_fetch_add_relaxed_int(&cn->ref, 1);
    if (pre <= 0)
        extinction("srvconn_ref: refcount was <= 0 (use-after-free?)");
}

void srvconn_set_byte_mode(struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_set_byte_mode: NULL or corrupted SrvConn");
    // F6 close (P6-pouch-sockets audit): idempotency assertion. The
    // setter's contract is one-way (false -> true) and runs at mint,
    // BEFORE the conn is published / enqueued / kernel-attached. A buggy
    // caller that flipped byte_mode on a conn already wrapped by the
    // kernel 9P client (srvconn_attach_dev9p_root) would corrupt a live
    // 9P session; catching it here turns a quiet corruption into a clear
    // extinction. (stalk-3b-β: the prior guard read client_handshake_done
    // on the now-retired embedded 9P client; kernel_attached is the
    // post-retirement "conn is already in 9P use" signal.)
    if (srvconn_is_kernel_attached(cn))
        extinction("srvconn_set_byte_mode: kernel-attached "
                   "(mode flip on a published SrvConn)");
    // F5 close (P6-pouch-sockets audit): ATOMIC_RELEASE so cross-CPU
    // observers (sys_read/write_for_proc's KOBJ_SRV arm, devsrv_read)
    // doing ATOMIC_ACQUIRE see the byte_mode write in the correct
    // ordering vs the SrvConn publication (handle_alloc + backlog
    // push). Pre-publication AND release-ordered is belt-and-braces:
    // current observers are protected by the publication-as-barrier;
    // future observers that bypass the publication barrier (a planned
    // cross-CPU peek) still get the right value.
    __atomic_store_n(&cn->byte_mode, true, __ATOMIC_RELEASE);
}

void srvconn_set_cape(struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_set_cape: NULL or corrupted SrvConn");
    if (srvconn_is_kernel_attached(cn))
        extinction("srvconn_set_cape: kernel-attached "
                   "(cape set on a published SrvConn)");
    __atomic_store_n(&cn->cape, true, __ATOMIC_RELEASE);
}

bool srvconn_cape(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return false;
    return __atomic_load_n(&cn->cape, __ATOMIC_ACQUIRE);
}

void srvconn_set_remote(struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_set_remote: NULL or corrupted SrvConn");
    if (srvconn_is_kernel_attached(cn))
        extinction("srvconn_set_remote: kernel-attached "
                   "(remote set on a published SrvConn)");
    __atomic_store_n(&cn->remote, true, __ATOMIC_RELEASE);
}

bool srvconn_remote(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return false;
    return __atomic_load_n(&cn->remote, __ATOMIC_ACQUIRE);
}

bool srvconn_set_kernel_attached(struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_set_kernel_attached: NULL or corrupted SrvConn");
    // The take (vote M67). Atomic release pairs with srvconn_is_kernel_attached's
    // acquire on the userspace-close path (handle_close on KOBJ_SRV); once
    // flipped, teardown is the kernel-side adapter's responsibility, not the
    // userspace close. Flipped holding both channel locks (c2s then s2c, the
    // srvconn_poll order): every EL0 client op re-reads the flag under the lock
    // of the ring it touches, so its bytes either went in before the take or
    // never go. Then the EL0 client's parked ops are woken to end: a writer on a
    // full c2s (c2s.wrendez), a reader on an empty s2c (s2c.rendez), and the
    // client endpoint's pollers, who find it POLLNVAL now, and the EL0 ops
    // queued for a role, whose condition reads the flag. A role holder stopped
    // in its wait keeps the role until it resumes; the attach's handshake waits
    // for it up to its deadline (vote M69).
    //
    // A test-and-set (vote M68): a conn already taken has a kernel 9P client on
    // its rings, and a second would share its tags and its server's fids. That
    // take does nothing and answers false.
    spin_lock(&cn->c2s.lock);
    spin_lock(&cn->s2c.lock);
    bool taken = __atomic_load_n(&cn->kernel_attached, __ATOMIC_RELAXED);
    if (!taken) __atomic_store_n(&cn->kernel_attached, true, __ATOMIC_RELEASE);
    spin_unlock(&cn->s2c.lock);
    spin_unlock(&cn->c2s.lock);
    if (taken) return false;
    wakeup(&cn->c2s.wrendez);
    wakeup(&cn->s2c.rendez);
    poll_wake_deferred(&cn->c2s.role_owed);
    poll_wake_deferred(&cn->s2c.role_owed);
    poll_wake_deferred(&cn->poll_owed);
    return true;
}

bool srvconn_is_kernel_attached(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return false;
    return __atomic_load_n(&cn->kernel_attached, __ATOMIC_ACQUIRE);
}

void srvconn_unref(struct SrvConn *cn) {
    if (!cn) return;
    if (cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_unref: corrupted SrvConn (double-free / UAF?)");

    // ACQ_REL so the last unref's frees are ordered after every prior
    // holder's writes (mirrors pipe.c's ring refcount discipline).
    int pre = t_atomic_fetch_sub_acqrel_int(&cn->ref, 1);
    if (pre <= 0)
        extinction("srvconn_unref: refcount underflow");
    if (pre != 1) return;

    // Last reference. Unlink from the ctl registry FIRST (the walker holds
    // the registry lock across its walk, so after unlink returns no walker
    // can reach this conn), then tear down (idempotent — a prior teardown
    // is fine), then free the connection. Clobber the magic before the
    // kfree so a racing observer of the freed object fast-fails rather
    // than dereferencing freed memory. The ring buffers are the SrvConn's
    // own heap storage (CF-3 B): freed here, after teardown has unparked
    // every blocked party (no thread can be inside a ring copy at the
    // last unref — each blocking op holds a conn ref across its park).
    srvconn_ctl_unlink(cn);
    srvconn_teardown(cn);
    cn->magic = 0;
    kfree(cn->c2s.buf);
    kfree(cn->s2c.buf);
    cn->c2s.buf = NULL;
    cn->s2c.buf = NULL;
    struct SrvDomain *domain = cn->domain;
    u32 charge = cn->credit_charge;
    kfree(cn);
    __atomic_fetch_add(&g_srvconn_freed, 1u, __ATOMIC_RELAXED);
    srvconn_unreserve(domain, charge);
}

void srvconn_teardown(struct SrvConn *cn) {
    if (!cn) return;
    if (cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_teardown: corrupted SrvConn");

    spin_lock(&cn->lock);
    if (cn->state == SRVCONN_STATE_TORN) {
        spin_unlock(&cn->lock);
        return;                              // idempotent
    }
    cn->state = SRVCONN_STATE_TORN;
    spin_unlock(&cn->lock);
    voucher_list_close(&cn->vouchers);

    // Latch EOF on BOTH directions inside ONE dual-lock critical section,
    // so a poller (srvconn_poll holds c2s.lock + s2c.lock simultaneously
    // — same fixed order) cannot observe c2s.eof=true with s2c.eof=false:
    // a mid-teardown poll otherwise sees POLLHUP without POLLERR, which
    // the documentation forbids. Lock order c2s → s2c matches srvconn_poll
    // — no other path takes both, so the nested acquire is safe.
    spin_lock(&cn->c2s.lock);
    spin_lock(&cn->s2c.lock);
    cn->c2s.eof = true;
    cn->s2c.eof = true;
    bool marked = cn->s2c.starved;
    chan_unmark_locked(&cn->s2c);
    spin_unlock(&cn->s2c.lock);
    spin_unlock(&cn->c2s.lock);

    // Wake every blocked consumer + every blocked producer + every parked
    // role contender + every registered poller. Wakes happen outside the
    // channel locks (the wakeup / poll-list paths take the rendez / list
    // locks; producer-mutates-then-wakes is the chan_produce discipline).
    // Both EOFs are visible to any wake observer. The wrendez wakes (#348
    // s2c; CF-3 B c2s — srvconn_client_send_blocking parks there too)
    // release a blocking send parked on a full ring; the role_waiters
    // wakes (#354) unpark contenders so they observe eof and unwind once
    // the unwinding holder releases.
    wakeup(&cn->c2s.rendez);
    wakeup(&cn->s2c.rendez);
    wakeup(&cn->c2s.wrendez);
    wakeup(&cn->s2c.wrendez);
    poll_wake_deferred(&cn->c2s.role_owed);
    poll_wake_deferred(&cn->s2c.role_owed);

    // Teardown is a single readiness edge for every poller of EITHER
    // endpoint: POLLHUP latches off the eof of the direction it reads,
    // POLLERR off the one it writes. ONE wake walks every registered hook.
    // specs/poll.tla MakeReady. A frame waiting for c2s room now fails at
    // once (send_ready reads eof as ready).
    poll_wake_deferred(&cn->poll_owed);
    poll_wake_deferred(&cn->room_owed);

    // The poll pump thread may have looked at the mark after TORN went up and
    // before it fell. Its client is dead then and hooked nowhere, so none of the
    // wakes above reaches it, and it holds the session until it looks again.
    if (marked) srvconn_ring_bell();
}

bool srvconn_is_live(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return false;
    // `state` is a one-way LIVE→TORN transition; an unlocked read sees
    // one or the other, both honest observations.
    return cn->state == SRVCONN_STATE_LIVE;
}

// =============================================================================
// Client-side blocking-recv deadline.
// =============================================================================

void srvconn_set_client_deadline(struct SrvConn *cn, u64 deadline_ns) {
    if (!cn || cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_set_client_deadline: NULL or corrupted SrvConn");
    cn->client_deadline_ns = deadline_ns;
}

u64 srvconn_client_deadline(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC)
        extinction("srvconn_client_deadline: NULL or corrupted SrvConn");
    return cn->client_deadline_ns;
}

u32 srvconn_msize(const struct SrvConn *cn) {
    // Fail-close to the DEFAULT class: a defensive caller must never
    // propose an msize past what the rings carry.
    if (!cn || cn->magic != SRV_CONN_MAGIC) return SRVCONN_MSIZE;
    return cn->msize;
}

// =============================================================================
// Peer identity accessors (SYS_SRV_PEER).
// =============================================================================
//
// The identity fields are immutable for the SrvConn's life — set once by
// srvconn_create, never rewritten. Each accessor revalidates the magic so
// a torn / freed-object read fail-closes (0 / false) rather than yielding
// a stale tag.

u64 srvconn_peer_stripes(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return 0;
    return cn->peer_stripes;
}

bool srvconn_peer_console(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return false;
    return cn->peer_console;
}

u64 srvconn_server_stripes(const struct SrvConn *cn) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return 0;
    return cn->server_stripes;
}

// =============================================================================
// Raw byte transport.
// =============================================================================

#ifdef KERNEL_TESTS
long srvconn_client_send(struct SrvConn *cn, const u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;
    long put = chan_produce(&cn->c2s, buf, n, NULL);
    if (put > 0) {
        // A non-empty c2s ring becomes POLLIN-ready for every poller
        // registered on the server endpoint. chan_produce already woke
        // the (single) blocking-recv Rendez; this wakes the poll list.
        // specs/poll.tla MakeReady.
        poll_wake_deferred(&cn->poll_owed);
    }
    return put;
}
#endif // KERNEL_TESTS

long srvconn_client_send_frame(struct SrvConn *cn, const u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;
    // A whole 9P frame is <= the negotiated msize <= the ring cap (2x msize
    // by construction, CF-3 B), so a frame can ALWAYS fit an empty ring; n
    // past the ring is a framing-layer bug, not back-pressure.
    if (n > (long)cn->c2s.cap) return -1;
    struct srvconn_chan *ch = &cn->c2s;
    spin_lock(&ch->lock);
    if (ch->eof) {
        spin_unlock(&ch->lock);
        return -(long)T_E_PIPE;
    }
    // #841 ALL-OR-NOTHING. The pipelined kernel 9P client can have several
    // frames in flight, so c2s may transiently hold a prior undrained frame; a
    // partial write (which chan_produce / chan_ring_write would do on a nearly-
    // full ring) leaves a fragment on the wire and DESYNCS the shared stream.
    // Write the WHOLE frame iff it fits; else write NOTHING + return 0 (the
    // caller fails the op + marks the session dead -- no fragment on the wire).
    // Frame-atomicity vs concurrent senders is the caller's (the client holds
    // c->lock across the send).
    u32 freeb = ch->cap - ch->count;
    if ((u32)n > freeb) {
        spin_unlock(&ch->lock);
        return 0;                       // no room -- all-or-nothing back-pressure
    }
    long put = chan_ring_write(ch, buf, n);   // room guaranteed -> writes all n
    spin_unlock(&ch->lock);
    if (put > 0) {
        wakeup(&ch->rendez);
        poll_wake_deferred(&cn->poll_owed);
    }
    return put;
}

bool srvconn_client_send_ready(struct SrvConn *cn, long need,
                               struct poll_waiter *pw) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return true;
    if (need <= 0) return true;
    struct srvconn_chan *ch = &cn->c2s;
    spin_lock(&ch->lock);
    bool ready = ch->eof || need > (long)ch->cap ||
                 (u32)need <= ch->cap - ch->count;
    if (pw) poll_waiter_list_register(&cn->room_list, pw);
    spin_unlock(&ch->lock);
    return ready;
}

// `el0`: an EL0 read through devsrv's CSRVCLIENT arm, which ends unread (-1)
// once the kernel 9P client takes the conn: the bytes are that client's.
static long client_recv(struct SrvConn *cn, u8 *buf, long n, bool el0) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;

    struct srvconn_chan *ch = &cn->s2c;

    // RW-4 R2-F1 + #354: claim the single-reader role. ch->rendez is
    // single-waiter (only the role holder parks on it); a CONTENDING
    // blocking consumer now parks on the role list until release (#354 --
    // pre-fix it was refused -1). The role wait honors the same absolute
    // deadline as the data wait below (the WHOLE recv is deadline-bounded);
    // a death-interrupt unwinds it (#811). Released on every exit below.
    int ra = chan_role_acquire(ch, /*writer=*/false, cn->client_deadline_ns,
                               el0 ? cn : NULL);
    if (ra != CHAN_ROLE_HELD) return -1;

    long ret;
    for (;;) {
        spin_lock(&ch->lock);
        if (el0 && srvconn_is_kernel_attached(cn)) {
            spin_unlock(&ch->lock);
            ret = -1;
            break;
        }
        if (ch->count > 0) {
            ret = chan_ring_read(ch, buf, n);
            spin_unlock(&ch->lock);
            // #348: draining s2c made room -> wake a blocked server send
            // (srvconn_server_send_blocking parks on wrendez when s2c
            // fills). Wake OUTSIDE ch->lock (wakeup takes wrendez->lock --
            // the consumer-mutates-then-wakes discipline, mirroring how
            // chan_produce wakes ch->rendez after a write). A no-op when no
            // producer is parked.
            wakeup(&ch->wrendez);
            // ... and s2c room is the SERVER endpoint's POLLOUT edge: a
            // nonblocking server that polled after EAGAIN is parked on it.
            poll_wake_deferred(&cn->poll_owed);
            break;
        }
        if (ch->eof) {
            spin_unlock(&ch->lock);
            ret = 0;                          // EOF — torn down, drained
            break;
        }
        spin_unlock(&ch->lock);

        // Block until data, EOF, or the deadline. tsleep re-checks the
        // condition under rendez->lock; a wakeup that arrives between
        // the unlock above and the sleep transition is not lost
        // (specs/scheduler.tla NoMissedWakeup, specs/tsleep.tla).
        // 11b-9p: the WAIT-path election reader (recv_caught_ok set by
        // reader_recv_frame) is caught-note-interruptible; the server side is a
        // different function and the SQPOLL/send-path pumps pass caught_ok=false,
        // so they keep the plain death/stop-only tsleep.
        struct Thread *self = current_thread();
        int (*cond)(void *) = el0 ? chan_cond_readable_el0 : chan_cond_readable;
        void *carg = el0 ? (void *)cn : (void *)ch;
        int ts = (self && self->recv_caught_ok)
                     ? tsleep_noteintr(&ch->rendez, cond, carg,
                                       cn->client_deadline_ns)
                     : tsleep(&ch->rendez, cond, carg, cn->client_deadline_ns);
        if (ts == TSLEEP_TIMEDOUT) {
            ret = -1;                         // corvus hung past the deadline
            break;
        }
        // #811 (ARCH §8.8.1): death-interrupted -> Proc group-terminating;
        // return so the Thread unwinds to its EL0-return die-check.
        if (ts == TSLEEP_INTR) {
            ret = -1;
            break;
        }
        // 11b-9p: a CAUGHT note unwound this recv (the sched caught branch set
        // note_unwound for the client_wait classifier). Map to -1 exactly as
        // the death-interrupt -- reader_recv_frame returns, the client reads
        // note_unwound + hands off the reader role + returns
        // CLIENT_WAIT_NOTEINTR. This call copied nothing, and the client keeps
        // what earlier calls copied of the frame (ARCH 8.8.1.1), so the stream
        // stays synced and the transport reusable.
        if (ts == TSLEEP_NOTEINTR) {
            ret = -1;
            break;
        }
        // TSLEEP_AWOKEN — loop, re-check the channel under the lock.
    }

    chan_role_release(ch, /*writer=*/false);
    return ret;
}

long srvconn_client_recv(struct SrvConn *cn, u8 *buf, long n) {
    return client_recv(cn, buf, n, false);
}

long srvconn_client_recv_user(struct SrvConn *cn, u8 *buf, long n) {
    return client_recv(cn, buf, n, true);
}

long srvconn_client_recv_now(struct SrvConn *cn, u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;

    struct srvconn_chan *ch = &cn->s2c;
    long ret;
    spin_lock(&ch->lock);
    // A role holder may be mid-read; reading around it would split its bytes.
    if (ch->reading)        ret = -(long)T_E_AGAIN;
    else if (ch->count > 0) ret = chan_ring_read(ch, buf, n);
    else                    ret = ch->eof ? 0 : -(long)T_E_AGAIN;
    spin_unlock(&ch->lock);
    if (ret > 0) {
        // As srvconn_client_recv: room for a parked server send, and the
        // server endpoint's POLLOUT edge. Outside ch->lock.
        wakeup(&ch->wrendez);
        poll_wake_deferred(&cn->poll_owed);
    }
    return ret;
}

#ifdef KERNEL_TESTS
long srvconn_server_send(struct SrvConn *cn, const u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;
    long put = chan_produce(&cn->s2c, buf, n, NULL);
    // s2c fill is the CLIENT endpoint's POLLIN edge (srvconn_poll).
    if (put > 0) poll_wake_deferred(&cn->poll_owed);
    return put;
}
#endif // KERNEL_TESTS

// The mark goes up only over a ring that is still full, the bell after it: a
// reader that looked before the mark hears the bell (I-9).
static void chan_mark_starved(struct srvconn_chan *ch) {
    spin_lock(&ch->lock);
    bool up = !ch->eof && !ch->starved && ch->count == ch->cap;
    if (up) {
        __atomic_store_n(&ch->starved, true, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_srvconn_starved, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_srvconn_marks, 1u, __ATOMIC_RELAXED);
    }
    spin_unlock(&ch->lock);
    if (up) srvconn_ring_bell();
}

// srvconn_server_send_blocking — #348. The BLOCKING s2c producer: deliver
// the WHOLE buffer, parking on s2c.wrendez when the ring is full until the
// kernel client drains it (srvconn_client_recv wakes wrendez) or teardown
// latches eof. The c2s side waits for room before it builds a frame
// (client_await_frame_locked); here the frame is the server's and is already
// whole. See srvconn.h for the contract + the EPIPE-close hazard it closes.
//
// The `writing` busy-guard mirrors srvconn_client_recv's `reading`: only
// ONE blocking producer parks on wrendez (stratumd is thread-per-conn; a
// 2nd concurrent producer parks on the role list, #354, never as a 2nd
// single-waiter waiter). The guard is held across the WHOLE multi-chunk
// write, so the n bytes enter s2c contiguously vs any other producer
// (frame-atomicity). A mid-fill reader drain is safe: the kernel s2c
// reader already reassembles partial frames by size — it MUST, since the
// non-blocking srvconn_server_send already short-writes today.
//
// Deadlock-free composed with the #349 c2s blocking send: a full s2c always
// gets a reader. A caller of the kernel's client that waits for an answer
// reads for all, and one back-pressured on c2s pumps for itself; when nobody
// waits, the starved mark below brings the poll pump thread
// (specs/srv_drain.tla). No lock is held across the park (chan_produce
// releases ch->lock; `writing` is a plain bool guard, not a lock, and the
// reader uses the separate `reading` flag).
long srvconn_server_send_blocking(struct SrvConn *cn, const u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;

    struct srvconn_chan *ch = &cn->s2c;

    // #354 (CF-3 B): claim the single-writer role, PARKING on contention.
    // Pre-#354 a 2nd concurrent blocking writer on one s2c was refused -1
    // -- which a 9P-server Proc's write_full treats as fatal -> mount close
    // (the very #348 cascade). That was recorded latent-only while stratumd
    // was one-thread-per-conn; CF-2's threaded request processing made the
    // kernel's soundness rest on stratumd's own write_mu, a cross-project
    // pre-condition this role-park retires. The role is held across the
    // WHOLE multi-chunk delivery (frame-atomicity vs any other producer);
    // deadline 0 = indefinite (the holder's wait for room brings a reader if
    // there is none); a death-interrupt unwinds (#811).
    int ra = chan_role_acquire(ch, /*writer=*/true, 0u, NULL);
    if (ra != CHAN_ROLE_HELD) return -1;

    long done = 0;
    long ret;
    for (;;) {
        // chan_produce writes what fits (eof-checked) + wakes the blocked
        // client reader (s2c.rendez). put < (n-done) means the ring filled
        // (chan_ring_write writes min(avail, n), so a short write exhausted
        // avail). put == 0 with bytes left likewise means a full ring.
        long put = chan_produce(ch, buf + done, n - done, NULL);
        if (put < 0) {                        // eof latched (teardown)
            ret = (done > 0) ? done : -1;
            break;
        }
        done += put;
        // EVERY accepted chunk is the client endpoint's POLLIN edge, walked
        // per chunk for the reason srvconn_client_send_blocking gives: a
        // poll-then-read client is the drainer this send may be about to park
        // waiting for, so deferring the walk to end-of-delivery is a circular
        // wait.
        if (put > 0) poll_wake_deferred(&cn->poll_owed);
        if (done >= n) {
            // #210: one whole server reply buffer delivered (one 9P reply
            // frame on the devsrv server arm). The #354 writer role makes
            // this single-writer; the atomic is for the ctl walker's
            // concurrent cross-CPU read (audit F5 — the tree's convention
            // for lock-free counter pairs, e.g. g_srvconn_created).
            __atomic_fetch_add(&cn->s2c_frames, 1u, __ATOMIC_RELAXED);
            ret = done;
            break;                            // whole buffer delivered
        }

        // Ring full -> park until the kernel client drains s2c (wakes
        // wrendez) or teardown latches eof. tsleep re-checks chan_cond_
        // writable under wrendez->lock, so a drain between chan_produce and
        // here is not lost (specs/tsleep.tla register-then-observe). A reader
        // at work gets the grace; then the mark goes up, and while it stands
        // the wait has no end of its own. A byte-mode conn's reader is its
        // program, which nobody can stand in for.
        // ARCH 8.8.3: a call's own wait. note_interruptible is false in every
        // kernel pump, so they ride a note out.
        bool ask = srvconn_is_kernel_attached(cn) &&
                   !__atomic_load_n(&ch->starved, __ATOMIC_ACQUIRE);
        int ts = tsleep_noteintr(&ch->wrendez, chan_cond_writable, ch,
                                 ask ? timer_now_ns() + SRVCONN_STARVED_GRACE_NS : 0u);
        if (ts == TSLEEP_TIMEDOUT && ask) {
            chan_mark_starved(ch);
            continue;
        }
        if (ts == TSLEEP_NOTEINTR) {
            ret = (done > 0) ? done : -(long)T_E_INTR;
            break;
        }
        if (ts == TSLEEP_TIMEDOUT) {          // unreachable with deadline 0; defense in depth
            // #348 audit F4: a future non-zero server deadline here would need a
            // caller-visible `server_timed_out` signal (analog to client_timed_
            // out) so write_full distinguishes a deadline expiry from a short
            // write -- else the retry loop just re-parks. Add it WITH any deadline.
            ret = (done > 0) ? done : -1;
            break;
        }
        // #811 (ARCH §8.8.1): death-interrupted -> the Proc is group-
        // terminating; return so the Thread unwinds to its die-check.
        if (ts == TSLEEP_INTR) {
            ret = (done > 0) ? done : -1;
            break;
        }
        // TSLEEP_AWOKEN — loop, chan_produce again.
    }

    chan_role_release(ch, /*writer=*/true);
    return ret;
}

// srvconn_client_send_blocking — CF-3 B: the c2s twin of the #348
// blocking server send above (see srvconn.h for the contract + the
// third-producer EPIPE hazard it closes). Byte-mode-client path only:
// a kernel-attached conn's c2s is driven by the kernel 9P client's
// all-or-nothing frame send with #349 flow control, and devsrv_write's
// CSRVCLIENT arm refuses kernel-attached conns before routing here.
//
// Deadlock-freedom: the c2s drainer is the SERVER's read loop
// (srvconn_server_recv / _blocking, which wake c2s.wrendez on every
// drain). A server that never reads while the client never reads s2c is
// the classic full-duplex application deadlock POSIX AF_UNIX shares --
// teardown / #811 death still unwinds both parked parties.
long srvconn_client_send_blocking(struct SrvConn *cn, const u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;

    struct srvconn_chan *ch = &cn->c2s;

    // #354 role-park: one blocking producer at a time; the whole buffer
    // enters c2s contiguously (call atomicity vs peer-thread writers on a
    // shared pouch socket fd). Deadline 0 = indefinite; death unwinds. An
    // EL0 write (this is devsrv's only) takes no role on a conn the kernel 9P
    // client has taken, and ends at the take: what went in before it is the
    // EL0 client's own prefix; nothing goes in after (vote M67).
    int ra = chan_role_acquire(ch, /*writer=*/true, 0u, cn);
    if (ra != CHAN_ROLE_HELD) return -1;

    long done = 0;
    long ret;
    for (;;) {
        long put = chan_produce(ch, buf + done, n - done, cn);
        if (put < 0) {                        // eof latched (teardown), or the take
            ret = (done > 0) ? done : -1;
            break;
        }
        done += put;
        // EVERY accepted chunk is a POLLIN edge for the server's pollers
        // (audit F1): a poll-then-read byte server parked in poll() must
        // see the ring fill NOW -- it is the drainer this send is about
        // to park waiting for. Deferring the wake to end-of-delivery is
        // a circular wait (the send can't finish until the server
        // drains; the server never wakes until the send finishes).
        // chan_produce woke the blocking-recv rendez; this wakes the
        // registered poll hooks (per-write, mirroring the non-blocking
        // srvconn_client_send).
        if (put > 0) poll_wake_deferred(&cn->poll_owed);
        if (done >= n) { ret = done; break; } // whole buffer delivered

        // Ring full -> park until the server drains c2s (wakes wrendez)
        // or teardown latches eof, or the kernel 9P client takes the conn.
        // Same register-then-observe as the s2c twin (specs/tsleep.tla).
        int ts = tsleep_noteintr(&ch->wrendez, chan_cond_writable_el0, cn, 0u);
        if (ts == TSLEEP_NOTEINTR) {          // ARCH 8.8.3
            ret = (done > 0) ? done : -(long)T_E_INTR;
            break;
        }
        if (ts == TSLEEP_TIMEDOUT) {          // unreachable with deadline 0
            ret = (done > 0) ? done : -1;
            break;
        }
        if (ts == TSLEEP_INTR) {              // #811 death-interrupt
            ret = (done > 0) ? done : -1;
            break;
        }
        // TSLEEP_AWOKEN — loop, chan_produce again.
    }

    chan_role_release(ch, /*writer=*/true);
    return ret;
}

long srvconn_server_recv(struct SrvConn *cn, u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;
    long got = chan_consume_nonblock(&cn->c2s, buf, n);
    // c2s room is the CLIENT endpoint's POLLOUT edge (srvconn_poll), and the
    // room a kernel client's back-pressured frame waits for.
    if (got > 0) {
        poll_wake_deferred(&cn->poll_owed);
        poll_wake_deferred(&cn->room_owed);
    }
    return got;
}

// srvconn_server_recv_blocking — F1 close (P6-pouch-sockets audit).
//
// The non-blocking srvconn_server_recv above is designed for corvus's
// 9P-server pattern (poll-then-read; the userspace 9P responder uses
// t_poll on the listener + per-conn POLLIN signals before pulling
// frames off c2s). A POSIX userspace server reading SOCK_STREAM bytes
// — pouch's AF_UNIX consumer — expects blocking semantics: a read on
// an empty-but-live connection should block until data arrives, not
// return 0 (POSIX EOF). Returning 0 to a POSIX server is a spurious
// EOF that breaks the round trip when accept-wake races the client's
// first write across SMP CPUs.
//
// This blocking variant mirrors srvconn_client_recv's discipline
// against c2s instead of s2c: spin_lock the channel, check count > 0
// (read) / eof (return 0), else tsleep on the channel's Rendez until
// chan_produce wakes it or srvconn_teardown latches eof. Deadline = 0
// blocks indefinitely — a future per-connection idle timer would
// extend by setting a server_deadline_ns analog to client_deadline_ns.
long srvconn_server_recv_blocking(struct SrvConn *cn, u8 *buf, long n) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return -1;
    if (!buf || n < 0) return -1;
    if (n == 0) return 0;

    struct srvconn_chan *ch = &cn->c2s;

    // RW-4 R2-F1 + #354: claim the single-reader role, PARKING on
    // contention (this is the byte-mode POSIX-server read() path, the most
    // exposed concurrent-reader case -- peer server Threads may read one
    // accepted fd concurrently, POSIX-legally). Pre-#354 the 2nd reader
    // was refused (-1). Deadline 0 = indefinite; death unwinds (#811).
    int ra = chan_role_acquire(ch, /*writer=*/false, 0u, NULL);
    if (ra != CHAN_ROLE_HELD) return -1;

    long ret;
    for (;;) {
        spin_lock(&ch->lock);
        if (ch->count > 0) {
            ret = chan_ring_read(ch, buf, n);
            spin_unlock(&ch->lock);
            // CF-3 B: draining made room -> wake a client producer parked
            // on c2s.wrendez (srvconn_client_send_blocking); the #348
            // drain-wake discipline, outside ch->lock.
            wakeup(&ch->wrendez);
            // ... and c2s room is the CLIENT endpoint's POLLOUT edge, and the
            // room a kernel client's back-pressured frame waits for.
            poll_wake_deferred(&cn->poll_owed);
            poll_wake_deferred(&cn->room_owed);
            break;
        }
        if (ch->eof) {
            spin_unlock(&ch->lock);
            ret = 0;                          // EOF — connection torn down
            break;
        }
        spin_unlock(&ch->lock);

        // tsleep with deadline=0 — block indefinitely. wake fires from
        // srvconn_client_send's chan_produce (data arrived) or
        // srvconn_teardown's eof latch on c2s (peer closed).
        int ts = tsleep_noteintr(&ch->rendez, chan_cond_readable, ch, 0u);
        if (ts == TSLEEP_NOTEINTR) {          // ARCH 8.8.3
            ret = -(long)T_E_INTR;
            break;
        }
        if (ts == TSLEEP_TIMEDOUT) {
            ret = -1;                         // Unreachable with deadline=0; defense in depth.
            break;
        }
        // #811 (ARCH §8.8.1): death-interrupted -> Proc group-terminating;
        // return so the Thread unwinds to its EL0-return die-check.
        if (ts == TSLEEP_INTR) {
            ret = -1;
            break;
        }
        // TSLEEP_AWOKEN — loop, re-check the channel under the lock.
    }

    chan_role_release(ch, /*writer=*/false);
    return ret;
}

// =============================================================================
// poll — readiness probe on a connection endpoint (P5-poll-b; both endpoints
// since 2026-09-21, ARCH 23.3).
// =============================================================================
//
// `client` selects whose view is sampled. The two are mirror images: an
// endpoint READS one channel and WRITES the other.
//
//               reads   writes   POLLIN        POLLOUT            HUP      ERR
//   server      c2s     s2c      c2s.count>0   s2c live + room    c2s.eof  s2c.eof
//   client      s2c     c2s      s2c.count>0   c2s live + room    s2c.eof  c2s.eof
//
// Pipe-like on purpose: no POLLIN at a drained EOF. The POSIX stream-socket
// shape is the pouch boundary line's to add in its poll(); native 9P servers
// are written to these rows.
//
// ONE hook list serves both endpoints, and EVERY ring mutation in this file
// walks it after dropping the channel lock it mutated under -- c2s fill (server
// POLLIN), s2c fill (client POLLIN), s2c drain (server POLLOUT), c2s drain
// (client POLLOUT), teardown. So a walk is a real edge for some pollers and
// noise for the rest, which is sound because sys_poll_for_proc re-arms and
// sleeps again on an empty re-sample (poll.h, "A FLAG IS A HINT"). A new ring
// mutator without a walk is a lost wake for one endpoint that the OTHER
// endpoint's tests cannot see.
//
// Both channel locks are taken in a fixed order (c2s → s2c) across the
// sample-and-register critical section, matching kernel/pipe.c's r->lock-
// across-sample-and-register discipline. No other path takes both locks
// except srvconn_teardown, in the same order (chan_produce /
// chan_consume_nonblock each take a single ch->lock), so this dual-lock
// acquire cannot deadlock with itself or with any producer.
//
// pw != NULL atomically registers the hook with the sample under the same
// locks — the register-then-observe step. sys_poll_for_proc passes a hook on
// every pass (each re-arm pass re-registers); pw == NULL is a pure sample.
//
// Readiness is the RING's, not the I/O ROLE's (B-0 audit round 4 F7). A
// nonblocking try (srvconn_io_nonblock) answers EAGAIN while a blocking reader
// or writer of the same channel holds its role, though this sample says POLLIN
// or POLLOUT: an event loop polls, is told ready, tries, gets EAGAIN, polls
// again. The spin is bounded by the holder's own progress -- a reader holds its
// role over bytes that are there only while it is taking them, a writer over
// room it is filling -- and a userspace poller re-enters the kernel through the
// EL0 tail, where the tick preempts it for the holder. Linux has the same shape
// for a socket one thread reads blocking while another polls it. The role is
// deliberately not folded into the sample: it is per-operation serialization,
// not a readiness level, and a role-aware POLLIN would need a walk at every
// role release, which is not a ring mutation.

short srvconn_poll(struct SrvConn *cn, bool client, short events,
                   struct poll_waiter *pw) {
    if (!cn || cn->magic != SRV_CONN_MAGIC) return POLLERR;

    spin_lock(&cn->c2s.lock);
    spin_lock(&cn->s2c.lock);

    const struct srvconn_chan *rd = client ? &cn->s2c : &cn->c2s;
    const struct srvconn_chan *wr = client ? &cn->c2s : &cn->s2c;

    short revents = 0;
    if (rd->count > 0)                    revents |= POLLIN;   // bytes to read
    if (rd->eof)                          revents |= POLLHUP;  // teardown latched it
    if (!wr->eof && wr->count < wr->cap)  revents |= POLLOUT;  // room to write
    if (wr->eof)                          revents |= POLLERR;  // writes EPIPE

    if (pw) {
        poll_waiter_list_register(&cn->poll_list, pw);
    }

    spin_unlock(&cn->s2c.lock);
    spin_unlock(&cn->c2s.lock);

    // POSIX: POLLIN/POLLOUT only when requested; POLLHUP/POLLERR always.
    return (short)(revents & (events | POLL_OUTPUT_ONLY));
}

// =============================================================================
// Diagnostics.
// =============================================================================

#ifdef KERNEL_TESTS
u64 srvconn_total_created(void) {
    return __atomic_load_n(&g_srvconn_created, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// #210: walk every live conn for /ctl/9p-sessions. Registry lock held
// across the walk (see srvconn_ctl_unlink for why that pins lifetimes);
// each chan's counters snapshot under its own lock — registry -> ch->lock
// is the documented order and no path takes them in reverse.
void srvconn_ctl_iterate(srvconn_ctl_cb cb, void *arg) {
    if (!cb) return;
    spin_lock(&g_srvconn_ctl_lock);
    for (struct SrvConn *cn = g_srvconn_ctl_head; cn; cn = cn->ctl_next) {
        struct srvconn_ctl_row row;
        row.session_domain = cn->domain != NULL;
        struct srv_admission_snapshot admission;
        srv_domain_snapshot(cn->domain, &admission);
        row.domain_used = admission.local_count;
        row.domain_credits = admission.local_credits;
        row.peer_pid        = cn->peer_pid;
        row.peer_principal  = cn->peer_principal;
        row.server_principal = cn->server_principal;
        row.msize           = cn->msize;
        row.state           = (u8)cn->state;
        row.byte_mode       = __atomic_load_n(&cn->byte_mode, __ATOMIC_ACQUIRE);
        row.kernel_attached = __atomic_load_n(&cn->kernel_attached, __ATOMIC_ACQUIRE);
        row.s2c_frames      = __atomic_load_n(&cn->s2c_frames, __ATOMIC_RELAXED);

        spin_lock(&cn->c2s.lock);
        row.c2s_produced = cn->c2s.produced;
        row.c2s_consumed = cn->c2s.consumed;
        row.c2s_buffered = cn->c2s.count;
        row.c2s_eof      = cn->c2s.eof;
        spin_unlock(&cn->c2s.lock);

        spin_lock(&cn->s2c.lock);
        row.s2c_produced = cn->s2c.produced;
        row.s2c_consumed = cn->s2c.consumed;
        row.s2c_buffered = cn->s2c.count;
        row.s2c_eof      = cn->s2c.eof;
        spin_unlock(&cn->s2c.lock);

        if (!cb(&row, arg)) break;
    }
    spin_unlock(&g_srvconn_ctl_lock);
}

#ifdef KERNEL_TESTS
u64 srvconn_total_freed(void) {
    return __atomic_load_n(&g_srvconn_freed, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

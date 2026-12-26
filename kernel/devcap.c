// devcap — the hostowner-elevation `cap` device.
//
// Per CORVUS-DESIGN.md §5.5 + §5.5.1. The kernel side of corvus's two-
// phase, file-mediated grant of CAP_HOSTOWNER (or any future elevation-
// only capability). Two write-only files under /cap:
//
//   /grant — corvus writes {cap_mask, target_stripes} (CAP_GRANT_WRITE_LEN
//            bytes); kernel records a pending grant. Gated on the writer
//            holding CAP_GRANT_HOSTOWNER. The 32-byte form is the A-4a
//            clearance grant; the 40-byte form (IM-2) is the clearance
//            grant with a flags word (CAP_GRANT_FLAG_PROPAGATING: the
//            redeemed caps flow to the legate root's rfork descendants).
//   /use   — the target Proc writes {cap_mask} (CAP_USE_WRITE_LEN bytes);
//            kernel ORs cap_mask into writer's caps, consumes the grant.
//            Gated on the writer holding PROC_FLAG_CONSOLE_ATTACHED AND
//            a non-expired pending grant existing for the writer's stripes
//            with a matching cap_mask.
//
// Defense in depth: corvus (userspace) verifies the system passphrase, a
// check the kernel has no notion of. The kernel verifies console
// attachment at redemption — the load-bearing gate that holds even if
// corvus is buggy or compromised. A compromised corvus can register
// grants for arbitrary stripes, but only a console-attached writer may
// redeem; corvus elevating a network process is structurally impossible.
//
// Spec: specs/corvus.tla — HostownerGrant + HostownerRequiresConsole.

#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/devcap.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/proc.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../arch/arm64/timer.h"
#include "../mm/slub.h"

// =============================================================================
// The pending grant.
// =============================================================================
//
// At most one waits for a Proc, and it waits IN that Proc (struct cap_grant, proc.h). So
// nobody's grant keeps another's out, and none is there for a process that has ended.
// Everything about it happens under g_proc_table_lock, which also orders a redeem against
// a peer thread's rfork, the legate walk, a debug stop and the seat's failure paths.

// A pending grant is one of two kinds. The kind is set at register and
// determines the redeem gate + effect (see cap_redeem_grant_for_writer).
enum cap_grant_kind {
    CAP_GRANT_KIND_HOSTOWNER = 0,  // legacy console-gated CAP_HOSTOWNER grant
    CAP_GRANT_KIND_CLEARANCE = 1,  // A-4a clearance grant -> creates a legate
};

_Static_assert(CAP_GRANT_FLAGS_VALID <= 0xFFu, "every valid flag fits cap_grant.flags");

// =============================================================================
// Spoor aux (the leaf-file kind tag).
// =============================================================================

// Each walked leaf Spoor carries a small kmalloc'd aux holding only a
// magic that identifies which leaf this is. Two magics, no payload — the
// magic alone discriminates /grant vs /use at write time.
#define DEVCAP_GRANT_MAGIC  0x444341505F47524EULL   // 'DCAPGRN' or similar
#define DEVCAP_USE_MAGIC    0x444341505F555345ULL   // 'DCAP_USE' or similar

struct devcap_leaf_ref {
    u64 magic;
};

// =============================================================================
// Grant + redeem cores (exposed for tests + the Dev write op).
// =============================================================================

static void cap_grant_clear(struct cap_grant *g) {
    *g = (struct cap_grant){ 0 };
}

// PRECONDITION: g_proc_table_lock held; the writer and the mask have been judged.
// Whatever waits for the target is replaced as a whole, so nothing of a grant of the
// other kind survives under this one's mask: a stale PROPAGATING flag would make a plain
// redeem propagate. False: no living Proc carries these stripes.
static bool cap_grant_put_locked(u64 target_stripes, const struct cap_grant *g) {
    struct Proc *target = proc_find_by_stripes_locked(target_stripes);
    if (!target) return false;
    target->cap_grant = *g;
    target->cap_grant.expiry_ns = timer_now_ns() + CAP_GRANT_EXPIRY_NS;
    return true;
}

long cap_register_grant_for_writer(struct Proc *writer,
                                   caps_t cap_mask, u64 target_stripes) {
    if (!writer)                                      return -1;
    if (target_stripes == 0)                          return -1;
    if (cap_mask == 0)                                return -1;
    if ((cap_mask & ~(caps_t)CAP_GRANTABLE) != 0)    return -1;
    // Writer gate: must hold CAP_GRANT_HOSTOWNER. Single point — the
    // CAP_GRANT_HOSTOWNER bit is the only authority to register a grant.
    if ((__atomic_load_n(&writer->caps, __ATOMIC_ACQUIRE) & (caps_t)CAP_GRANT_HOSTOWNER) == 0) return -1;

    const struct cap_grant g = { .cap_mask = cap_mask, .kind = CAP_GRANT_KIND_HOSTOWNER };
    irq_state_t s = proc_table_lock_acquire();
    bool put = cap_grant_put_locked(target_stripes, &g);
    proc_table_lock_release(s);
    return put ? (long)CAP_GRANT_WRITE_LEN : -1;
}

// IM-2 imperium /grant core (40-byte form) -- the clearance core with a flags
// word. See devcap.h. Gated on CAP_GRANT_CLEARANCE; cap_mask must be a
// non-empty subset of CAP_GRANTABLE_CLEARANCE (of CAP_GRANTABLE_IMPERIUM instead when
// PROPAGATING); session_id must be nonzero (sentinel) and fit u32; flags must
// be within CAP_GRANT_FLAGS_VALID. PRECONDITION: g_proc_table_lock held.
static long register_imperium_locked(struct Proc *writer,
                                     caps_t cap_mask, u64 target_stripes,
                                     u64 valid_for_ns, u64 session_id,
                                     u64 flags, bool seat_held) {
    if (!writer)                                              return -1;
    if (target_stripes == 0)                                 return -1;
    if (cap_mask == 0)                                       return -1;
    if (session_id == 0 || session_id > 0xFFFFFFFFull)       return -1;
    if ((flags & ~(u64)CAP_GRANT_FLAGS_VALID) != 0)          return -1;
    // A PROPAGATING grant is bounded to the imperium level: the caps that may
    // flow to descendants are exactly CAP_GRANTABLE_IMPERIUM (devcap.h says
    // why CAP_DEBUG / CAP_JIT / CAP_AUDIO_GRAPH are excluded by construction, and
    // CAP_POWER from every other grant).
    caps_t may = (flags & CAP_GRANT_FLAG_PROPAGATING) ? CAP_GRANTABLE_IMPERIUM
                                                      : CAP_GRANTABLE_CLEARANCE;
    if ((cap_mask & ~may) != 0)                              return -1;
    // Writer gate: must hold CAP_GRANT_CLEARANCE (corvus). The clearance
    // analog of the hostowner grant's CAP_GRANT_HOSTOWNER gate.
    if ((__atomic_load_n(&writer->caps, __ATOMIC_ACQUIRE) & (caps_t)CAP_GRANT_CLEARANCE) == 0) return -1;

    const struct cap_grant g = {
        .cap_mask     = cap_mask,
        .valid_for_ns = valid_for_ns,
        .session_id   = (u32)session_id,
        .kind         = CAP_GRANT_KIND_CLEARANCE,
        .flags        = (u8)flags,
        .seat_held    = seat_held,
    };
    return cap_grant_put_locked(target_stripes, &g) ? (long)CAP_GRANT_IMPERIUM_WRITE_LEN : -1;
}

// Only the trusted-seat state machine uses the held form, from inside its own hold of the
// lock. The held bit is part of the grant as it is put there, so a requester that polls
// finds no gap between the publication and the hold.
long cap_register_seat_grant_locked(struct Proc *writer, caps_t caps, u64 stripes,
                                    u64 term, u64 session, u64 flags) {
    return register_imperium_locked(writer, caps, stripes, term, session, flags, true);
}
long cap_register_imperium_grant_for_writer(struct Proc *writer, caps_t caps,
                                            u64 stripes, u64 term, u64 session,
                                            u64 flags) {
    irq_state_t s = proc_table_lock_acquire();
    long rc = register_imperium_locked(writer, caps, stripes, term, session, flags, false);
    proc_table_lock_release(s);
    return rc;
}

// The clearance grant of decision `session` that waits for `stripes`, or NULL.
// PRECONDITION: g_proc_table_lock held.
static struct cap_grant *cap_clearance_of_locked(u64 stripes, u32 session) {
    struct Proc *p = session != 0 ? proc_find_by_stripes_locked(stripes) : NULL;
    if (!p) return NULL;
    struct cap_grant *g = &p->cap_grant;
    return g->cap_mask != 0 && g->kind == CAP_GRANT_KIND_CLEARANCE &&
           g->session_id == session ? g : NULL;
}

// A refused release consumes nothing.
bool cap_release_seat_grant_locked(u64 stripes, u32 session) {
    struct cap_grant *g = cap_clearance_of_locked(stripes, session);
    if (!g || !g->seat_held || g->expiry_ns <= timer_now_ns()) return false;
    g->seat_held = false;
    return true;
}

void cap_cancel_grant_locked(u64 stripes, u32 session) {
    struct cap_grant *g = cap_clearance_of_locked(stripes, session);
    if (g) cap_grant_clear(g);
}

// A-4a clearance /grant core (32-byte form): the imperium core with flags == 0.
// Kept as its own entry point so the 32-byte Dev write, SYS_CAP_GRANT_CLEARANCE
// and every A-4a caller are byte-unchanged; the return value is the form's own
// length (the Dev write echoes it).
long cap_register_clearance_grant_for_writer(struct Proc *writer,
                                             caps_t cap_mask, u64 target_stripes,
                                             u64 valid_for_ns, u64 session_id) {
    long rc = cap_register_imperium_grant_for_writer(writer, cap_mask, target_stripes,
                                                     valid_for_ns, session_id, 0u);
    return (rc < 0) ? -1 : (long)CAP_GRANT_CLEARANCE_WRITE_LEN;
}

static long cap_redeem_grant_locked(struct Proc *writer, caps_t cap_mask) {
    if (!writer)        return -1;
    if (cap_mask == 0)  return -1;    // a redeem must request >= one cap
    // The precursor gate, on BOTH arms below rather than the clearance one only:
    // an image that has been under debug control, or that is still shared with
    // another Proc, does not gain authority. Checked under the LIFECYCLE lock,
    // so it is atomic against a peer thread's rfork -- publication takes that
    // same lock, so a sharer either already exists here or is published after
    // the caps have landed, where the fork carve bounds the child instead.
    if (!proc_elevation_allowed_locked(writer)) return -1;

    struct cap_grant *g = &writer->cap_grant;
    if (g->cap_mask == 0) return -1;

    // Expired? As good as none; clear it.
    u64 now = timer_now_ns();
    if (g->expiry_ns <= now) {
        cap_grant_clear(g);
        return -1;
    }

    // Even a malicious requester polling /use cannot get authority while the
    // trusted display is active or restoring.
    if (g->seat_held) return -1;

    if (g->kind == CAP_GRANT_KIND_CLEARANCE) {
        // A-4a clearance redeem -> creates a legate. NO console gate (the
        // high-stakes auth was enforced corvus-side via auth_required BEFORE
        // the grant was ever registered; CAP_GRANT_CLEARANCE is corvus-only).
        // self_restriction (I-2): the request must be a non-empty SUBSET of the
        // granted set -- the Proc voluntarily narrows below the ceiling. A
        // request reaching BEYOND the grant is a bug/attack -> fail closed
        // WITHOUT consuming (the legitimate holder may still redeem).
        if ((cap_mask & ~g->cap_mask) != 0) {
            return -1;
        }
        caps_t to_or     = cap_mask;          // == cap_mask & g->cap_mask (subset)
        u64    valid_for = g->valid_for_ns;
        u32    session   = g->session_id;
        u32    lflags    = (g->flags & CAP_GRANT_FLAG_PROPAGATING)
                         ? LEGATE_FLAG_PROPAGATING : 0u;

        // IM-2 (IMPERIUM-DESIGN.md 11.4 G6; imperium.tla): a PROPAGATING grant
        // is redeemable only by a writer in NO scope -- propagating never nests
        // (a member of a plain scope would start elevating its children; a
        // member of an imperium scope would widen what its children receive;
        // imperium_buggy_nest.cfg). Refused WITHOUT consuming (the grant stays
        // pending for its window; the writer may abdicate and retry).
        if (lflags != 0u &&
            __atomic_load_n(&writer->legate_scope_id, __ATOMIC_ACQUIRE) != 0u) {
            return -1;
        }

        // The legate window opens NOW -- when the caps actually land -- not at
        // grant-register time, so a slow redeem doesn't shorten the window and
        // there is no userspace/kernel clock-domain dependency. Saturating add
        // (A-4a audit F3): a valid_for so large that now + valid_for would wrap
        // is clamped to ~0 ("never expires by time"; still scope-bounded by the
        // root's exit) rather than wrapping to a small deadline -- or, in the
        // pathological wrap-to-exactly-0 case, silently aliasing the 0 sentinel
        // that means "no time bound." Fail-safe either way; the clamp removes the
        // alias so a nonzero request never degrades into an unbounded window.
        u64 valid_until = (valid_for == 0)                ? 0
                        : (valid_for > (~0ull - now))     ? ~0ull
                        : now + valid_for;

        // The lock serializes two redeems by peer threads of one Proc (both
        // could otherwise read scope 0 and mint two roots, the second
        // overwriting the first's flowing set -- IM-2 made that a privilege
        // question), and stamping before the consume means a refusal inside the
        // stamp (the defensive twin of the check above) never loses the grant.
        if (proc_become_legate_locked(writer, to_or, session, valid_until, lflags) != 0) {
            return -1;
        }
        cap_grant_clear(g);                   // one-shot consume
        return (long)CAP_USE_WRITE_LEN;
    }

    // HOSTOWNER redeem (unchanged v1.0 semantics): console-gated + the request
    // must EQUAL the granted cap. Gate console AFTER the lookup so the kind is
    // known -- a clearance grant was already handled above,
    // so this arm only ever sees a hostowner grant. Equality (not subset) keeps
    // the protocol explicit (a /use asking for a different cap is a bug/attack);
    // the grant is NOT consumed on a gate failure (the legitimate console
    // holder may still redeem).
    if (!proc_is_console_attached(writer)) return -1;
    if (g->cap_mask != cap_mask)           return -1;

    caps_t to_or = g->cap_mask;
    cap_grant_clear(g);

    // The capability lands on the WRITER's Proc. Atomic: p->caps has writers and
    // readers that do not hold this lock.
    __atomic_fetch_or(&writer->caps, to_or, __ATOMIC_ACQ_REL);
    return (long)CAP_USE_WRITE_LEN;
}

// One hold across the whole redeem, so the elevation check, the legate stamp
// and the caps OR are one atom with respect to a peer thread's rfork.
long cap_redeem_grant_for_writer(struct Proc *writer, caps_t cap_mask) {
    irq_state_t s = proc_table_lock_acquire();
    long rc = cap_redeem_grant_locked(writer, cap_mask);
    proc_table_lock_release(s);
    return rc;
}

#ifdef KERNEL_TESTS
static int count_cb(struct Proc *p, void *arg) {
    if (p->cap_grant.cap_mask != 0 && p->cap_grant.expiry_ns > timer_now_ns()) (*(int *)arg)++;
    return 0;
}

int cap_pending_count(void) {
    int n = 0;
    proc_for_each(count_cb, &n);
    return n;
}

static int drop_cb(struct Proc *p, void *arg) {
    (void)arg;
    cap_grant_clear(&p->cap_grant);
    return 0;
}

void cap_pending_drop_all(void) {
    proc_for_each(drop_cb, NULL);
}
#endif // KERNEL_TESTS

// =============================================================================
// Dev vtable.
// =============================================================================

static void devcap_reset(void)    { /* no-op */ }
static void devcap_init(void)     { /* no-op */ }
static void devcap_shutdown(void) { /* no-op */ }

// attach — produce the /cap root directory Spoor. `spec` is unused.
static struct Spoor *devcap_attach(const char *spec) {
    (void)spec;
    return dev_simple_attach(&devcap, QTDIR);
}

// Length-bounded name equality against a literal C string.
static bool devcap_name_eq(const char *s, u32 slen, const char *lit) {
    for (u32 i = 0; i < slen; i++) {
        if (lit[i] == '\0') return false;
        if (s[i] != lit[i]) return false;
    }
    return lit[slen] == '\0';
}

// walk — the /cap root walks two single-component names: "grant" and
// "use". Each yields a leaf Spoor (QTFILE) whose aux carries the magic
// identifying which leaf.
static struct Walkqid *devcap_walk(struct Spoor *c, struct Spoor *nc,
                                   const char **name, int nname) {
    if (!c || c->dc != 'k' || c->aux != NULL) return NULL;   // root only
    if (!nc || nname < 0)                     return NULL;

    if (nname == 0) {
        // Clone — nc is the caller's shallow copy of the root (aux NULL).
        struct Walkqid *w = walkqid_alloc(1);
        if (!w) return NULL;
        w->nqid  = 0;
        w->spoor = nc;
        return w;
    }
    if (nname != 1) return NULL;

    const char *s = name[0];
    if (!s) return NULL;
    u32 len = 0;
    while (len < 16 && s[len] != '\0') len++;
    if (len == 0 || s[len] != '\0') return NULL;

    u64 leaf_magic;
    if      (devcap_name_eq(s, len, "grant")) leaf_magic = DEVCAP_GRANT_MAGIC;
    else if (devcap_name_eq(s, len, "use"))   leaf_magic = DEVCAP_USE_MAGIC;
    else                                       return NULL;

    struct devcap_leaf_ref *ref = kmalloc(sizeof(*ref), KP_ZERO);
    if (!ref) { dev_walk_failed(-T_E_NOMEM); return NULL; }
    ref->magic = leaf_magic;

    struct Walkqid *w = walkqid_alloc(1);
    if (!w) { kfree(ref); return NULL; }

    nc->aux      = ref;
    nc->qid.type = QTFILE;
    nc->qid.path = leaf_magic;
    nc->qid.vers = 0;
    w->nqid    = 1;
    w->qid[0]  = nc->qid;
    w->spoor   = nc;
    return w;
}

static int devcap_stat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

// open — leaf files accept OWRITE only (and OWRITE | OTRUNC variants); a
// read attempt fails-closed (these are write-only by CORVUS-DESIGN §5.5.1).
// The root Spoor isn't opened directly.
static struct Spoor *devcap_open(struct Spoor *c, int omode) {
    if (!c || c->dc != 'k' || !c->aux) return NULL;
    u64 m = *(const u64 *)c->aux;
    if (m != DEVCAP_GRANT_MAGIC && m != DEVCAP_USE_MAGIC) return NULL;
    // Accept any mode that includes write; refuse read-only or exec.
    // OWRITE / ORDWR are both fine — we just need a write path.
    int access = omode & 3;     // OREAD=0, OWRITE=1, ORDWR=2, OEXEC=3
    if (access == 0 || access == 3) return NULL;   // no OREAD, no OEXEC
    c->flag |= COPEN;
    return c;
}

static struct Spoor *devcap_create(struct Spoor *c, const char *name, int omode, u32 perm, u32 gid) {
    (void)c; (void)name; (void)omode; (void)perm; (void)gid;
    return NULL;
}

// close — release the kmalloc'd leaf-ref aux. The root has no aux.
static int devcap_close(struct Spoor *c) {
    if (!c || c->dc != 'k' || !c->aux) return 0;
    u64 m = *(const u64 *)c->aux;
    if (m != DEVCAP_GRANT_MAGIC && m != DEVCAP_USE_MAGIC)
        extinction("devcap_close: Spoor aux has unknown magic (corruption)");
    struct devcap_leaf_ref *ref = (struct devcap_leaf_ref *)c->aux;
    ref->magic = 0;
    kfree(ref);
    c->aux = NULL;
    return 0;
}

// read — write-only files; reading is a hard error.
static long devcap_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)buf; (void)n; (void)off;
    return -1;
}

static struct Block *devcap_bread(struct Spoor *c, long n, s64 off) {
    (void)c; (void)n; (void)off;
    return NULL;
}

// Decode a u64 LE from a byte buffer. Caller has bounds-checked.
static u64 le64(const u8 *p) {
    return (u64)p[0] | ((u64)p[1] << 8) | ((u64)p[2] << 16) | ((u64)p[3] << 24)
         | ((u64)p[4] << 32) | ((u64)p[5] << 40) | ((u64)p[6] << 48) | ((u64)p[7] << 56);
}

// write — dispatch to grant or use core based on the leaf magic.
// Message-oriented: each write is exactly one fixed-size frame.
// Returns the frame length on success, -1 on any fail-closed condition.
static long devcap_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)off;
    if (!c || c->dc != 'k' || !c->aux) return -1;
    if (n < 0 || !buf)                  return -1;
    u64 m = *(const u64 *)c->aux;

    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;
    struct Proc *writer = t->proc;

    const u8 *b = (const u8 *)buf;

    if (m == DEVCAP_GRANT_MAGIC) {
        // Length-discriminated: 16 bytes = hostowner grant; 32 = A-4a clearance
        // grant; 40 = IM-2 imperium grant (clearance + flags). The three never
        // collide. Any other length fails closed.
        if (n == (long)CAP_GRANT_WRITE_LEN) {
            caps_t cap_mask        = (caps_t)le64(b);
            u64    target_stripes  = le64(b + 8);
            return cap_register_grant_for_writer(writer, cap_mask, target_stripes);
        }
        if (n == (long)CAP_GRANT_CLEARANCE_WRITE_LEN) {
            caps_t cap_mask        = (caps_t)le64(b);
            u64    target_stripes  = le64(b + 8);
            u64    valid_for_ns    = le64(b + 16);
            u64    session_id      = le64(b + 24);
            return cap_register_clearance_grant_for_writer(writer, cap_mask,
                       target_stripes, valid_for_ns, session_id);
        }
        if (n == (long)CAP_GRANT_IMPERIUM_WRITE_LEN) {
            caps_t cap_mask        = (caps_t)le64(b);
            u64    target_stripes  = le64(b + 8);
            u64    valid_for_ns    = le64(b + 16);
            u64    session_id      = le64(b + 24);
            u64    flags           = le64(b + 32);
            return cap_register_imperium_grant_for_writer(writer, cap_mask,
                       target_stripes, valid_for_ns, session_id, flags);
        }
        return -1;
    }
    if (m == DEVCAP_USE_MAGIC) {
        if (n != (long)CAP_USE_WRITE_LEN) return -1;
        caps_t cap_mask = (caps_t)le64(b);
        return cap_redeem_grant_for_writer(writer, cap_mask);
    }
    extinction("devcap_write: Spoor aux has unknown magic (corruption)");
    return -1;   // unreachable
}

static long devcap_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}

static void devcap_remove(struct Spoor *c) { (void)c; }
static int  devcap_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}
static struct Spoor *devcap_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

struct Dev devcap = {
    .dc       = 'k',          // 'k' for "kapability"; 'C' is taken by devctl
    .name     = "cap",

    .reset    = devcap_reset,
    .init     = devcap_init,
    .shutdown = devcap_shutdown,

    .attach   = devcap_attach,
    .walk     = devcap_walk,
    .stat     = devcap_stat,

    .open     = devcap_open,
    .create   = devcap_create,
    .close    = devcap_close,

    .read     = devcap_read,
    .bread    = devcap_bread,
    .write    = devcap_write,
    .bwrite   = devcap_bwrite,

    .poll     = NULL,        // not pollable at v1.0 (write-only message channels)

    .remove   = devcap_remove,
    .wstat    = devcap_wstat,
    .power    = devcap_power,
};

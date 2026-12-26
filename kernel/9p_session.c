// 9P2000.L session state machine — P5-session.
//
// Per `kernel/include/thylacine/9p_session.h`. Composes the wire codec
// at `kernel/9p_wire.c` into the spec-described state machine at
// `specs/9p_client.tla`.
//
// Implementation map:
//
//   Spec action          | Impl                            | Wire helpers
//   ─────────────────────┼─────────────────────────────────┼────────────────────────────
//   OpenSession (vers)   | p9_session_send_version         | p9_build_tversion
//   OpenSession (attach) | p9_session_send_attach          | p9_build_tattach
//   CloseSession         | p9_session_close                | (no wire op)
//   SendWalk             | p9_session_send_walk            | p9_build_twalk
//   SendClunk            | p9_session_send_clunk           | p9_build_tclunk
//                        |                                 |   + Send-time unbind (slot reserved)
//   ReceiveOp (kind: walk) | p9_session_dispatch_rmsg     | p9_parse_rwalk
//                        |                                 |   + slot_bind (the walk's slot)
//   ReceiveOp (kind: clunk) | p9_session_dispatch_rmsg   | p9_parse_rclunk
//   ReceiveOp (Rlerror)  | p9_session_dispatch_rmsg       | p9_parse_rlerror
//                        |                                 |   (no fid mutation)
//
// State-machine guarantees:
//
//   1. Tag uniqueness (I-10): alloc_tag returns the lowest inactive
//      entry of the tag table. It refuses to return an entry already
//      `active`. The outstanding bookkeeping ensures no two in-flight
//      ops share a tag.
//
//   2. Fid stability (I-11): a fid's number is its slot (ARCH 21.12
//      part 4). SendClunk Send-time-unbinds the target fid, keeping its
//      slot reserved; subsequent sends targeting that fid fail the
//      `fid_bound` precondition, and the number is handed out again only
//      once the slot is FREE: after the server let the fid go, or never
//      saw it.
//
//   3. Out-of-order correctness: dispatch_rmsg looks up the
//      outstanding entry by TAG (`entry(s, tag)`), not by arrival
//      order. The op_id stored in the outstanding entry pairs the
//      Send with the correct Receive.
//
//   4. Flow control: alloc_tag returns -1 when the op share is full or
//      the table cannot grow (ARCH 21.11). Back-pressure surfaces as a
//      send-side -1, never as a silent overflow.

#include <thylacine/9p_session.h>
#include <thylacine/9p_wire.h>
#include <thylacine/errno.h>     // T_E_IO for the synthetic local-failure ecode
#include <thylacine/memaccount.h>
#include <thylacine/page.h>      // KP_ZERO
#include <thylacine/types.h>

#include "../mm/phys.h"          // alloc_user_bytes
#include "../mm/slub.h"

// =============================================================================
// Compile-time invariants.
// =============================================================================

_Static_assert(P9_TAG_LIMIT <= P9_NOTAG,
               "tags must leave room for NOTAG (0xFFFF)");
_Static_assert(P9_TAG_CHUNK >= 1u && P9_TAG_CHUNKS * P9_TAG_CHUNK >= P9_TAG_LIMIT,
               "the chunks must cover every tag");
_Static_assert(2u * P9_OPS_MAX <= P9_TAG_LIMIT,
               "a Tflush must always find a tag: flushes <= ops <= P9_OPS_MAX");
_Static_assert(P9_ASYNC_MAX < P9_OPS_MAX,
               "async ops must leave part of the op share to sync ops");
_Static_assert(P9_OPS_PART >= 2u && P9_ASYNC_PART > P9_OPS_PART && P9_TAG_CHUNK % P9_ASYNC_PART == 0,
               "and the same in a table of any size");
_Static_assert(P9_FID_CHUNK >= 2u,
               "the first chunk holds the root and a walk's fid");
_Static_assert(P9_FID_CHUNKS * P9_FID_CHUNK == P9_SESSION_FIDS_MAX,
               "the fid chunks cover the cap exactly");

// Default dialect version Thylacine speaks.
static const u8 P9_DEFAULT_VERSION[] = {'9', 'P', '2', '0', '0', '0', '.', 'L'};

// =============================================================================
// The fid table (ARCH 21.12 parts 3 and 4): one state per fid number, in
// chunks; a fid's number is its slot's index. Every slot not FREE lies in an
// allocated chunk and is counted once: n_bound_fids, n_reserved_slots or
// n_held_slots.
// =============================================================================

static struct p9_fid_chunk *fid_chunk(struct p9_session *s, u32 k) {
    return k == 0 ? &s->fids0 : s->fid_dir[k];
}

static const struct p9_fid_chunk *fid_chunk_c(const struct p9_session *s, u32 k) {
    return k == 0 ? &s->fids0 : s->fid_dir[k];
}

// FREE past the allocated chunks, P9_NOFID among them.
static enum p9_fid_state fid_state(const struct p9_session *s, u32 fid) {
    u32 k = fid / P9_FID_CHUNK;
    if (k >= s->n_fid_chunks) return P9_FID_FREE;
    return (enum p9_fid_state)fid_chunk_c(s, k)->state[fid % P9_FID_CHUNK];
}

// `fid` lies in an allocated chunk.
static void fid_set(struct p9_session *s, u32 fid, enum p9_fid_state st) {
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u8 *cell = &ch->state[fid % P9_FID_CHUNK];
    if (*cell == P9_FID_FREE && st != P9_FID_FREE) ch->n_used++;
    if (*cell != P9_FID_FREE && st == P9_FID_FREE) ch->n_used--;
    *cell = (u8)st;
}

static bool fid_bound(const struct p9_session *s, u32 fid) {
    return fid_state(s, fid) == P9_FID_BOUND;
}

// The lowest FREE slot of the allocated chunks, or P9_NOFID; full chunks are
// skipped.
static u32 fid_lowest_free(const struct p9_session *s) {
    for (u32 k = 0; k < s->n_fid_chunks; k++) {
        const struct p9_fid_chunk *ch = fid_chunk_c(s, k);
        if (ch->n_used == P9_FID_CHUNK) continue;
        for (u32 i = 0; i < P9_FID_CHUNK; i++)
            if (ch->state[i] == P9_FID_FREE) return k * P9_FID_CHUNK + i;
    }
    return P9_NOFID;
}

// What the tables grow by. How many requests wait and how many files are open is for
// the session's users to say, so where they or its server are not the system's
// (p9_session_use_pool) it is memory of the user pool, on the account of whoever makes
// the table grow. A thread of the kernel's does it for somebody else: the session's own
// payer pays. The caller holds the client's spinlock: neither sleeps, what the pool reclaims
// first is under locks below that one, and where the payer has a limit there is nothing to
// have (p9_session_tag_lack).
static struct MemoryAccount *table_payer(const struct p9_session *s) { return account_current_or(s->payer); }
static void *table_alloc(const struct p9_session *s, size_t bytes, enum p9_grow how) {
    return s->pooled ? alloc_user_bytes(table_payer(s), bytes, KP_ZERO, how == P9_GROW_SPARE, how == P9_GROW_EXEMPT)
                     : kmalloc(bytes, KP_ZERO);
}
static void table_free(const struct p9_session *s, void *at, size_t bytes) {
    if (s->pooled) free_user_bytes(at, bytes);
    else           kfree(at);
}
#define TAG_DIR_BYTES   (P9_TAG_CHUNKS * sizeof(struct p9_tag_chunk *))
#define FID_DIR_BYTES   (P9_FID_CHUNKS * sizeof(struct p9_fid_chunk *))
// A page holds several fid chunks, and is allocated with the first of them.
#define FID_PAGE_CHUNKS ((u32)(PAGE_SIZE / sizeof(struct p9_fid_chunk)))

void p9_session_use_pool(struct p9_session *s, struct MemoryAccount *payer,
                         struct p9_tag_chunk *own, u32 n) {
    // What it has grown by already is the kernel's, and is freed as such.
    if (s->n_chunks != 1 || s->fid_dir) return;
    s->pooled   = true;
    s->payer    = payer;
    s->tags_own = own;
    s->n_own    = n;
}

// Add a chunk: 0, or -1 at the cap, at fid_alloc_limit, or when an allocation
// fails. The directory is allocated with the first chunk past fids0.
static int fid_grow(struct p9_session *s, enum p9_grow how) {
    u32 k = s->n_fid_chunks;
    if (k >= P9_FID_CHUNKS || k * P9_FID_CHUNK >= s->fid_alloc_limit) return -1;
    if (!s->fid_dir) {
        s->fid_dir = table_alloc(s, FID_DIR_BYTES, how);
        if (!s->fid_dir) return -1;
    }
    struct p9_fid_chunk *ch = (k - 1u) % FID_PAGE_CHUNKS ? s->fid_dir[k - 1u] + 1
                                                         : table_alloc(s, PAGE_SIZE, how);
    if (!ch) return -1;
    s->fid_dir[k]   = ch;
    s->n_fid_chunks = k + 1;
    return 0;
}

// Drop slot `fid`'s charge, if it has one (ARCH 21.12 part 5).
static void fid_charge_drop(struct p9_session *s, u32 fid) {
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u32 i = fid % P9_FID_CHUNK;
    void *payer = ch->payer[i];
    if (!payer) return;
    bool share = (ch->share >> i) & 1u;
    ch->payer[i] = NULL;
    ch->share &= ~(1ull << i);
    s->fid_uncharge(payer, share);
}

// The session's end: the server holds none of its fids now.
static void fid_charges_drop_all(struct p9_session *s) {
    for (u32 k = 0; k < s->n_fid_chunks; k++)
        for (u32 i = 0; i < P9_FID_CHUNK; i++) fid_charge_drop(s, k * P9_FID_CHUNK + i);
}

// Clear slot `fid`'s hand-over bits. Returns whether it was queued to the
// closer, and in *queued_ne whether a close for a Proc that is not exempt queued it.
static bool fid_handover_clear(struct p9_session *s, u32 fid, bool *queued_ne) {
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u64 bit = 1ull << (fid % P9_FID_CHUNK);
    bool queued = (ch->queued & bit) != 0;
    *queued_ne  = (ch->queued_ne & bit) != 0;
    if (ch->parked & bit) { ch->parked &= ~bit; s->n_parked_fids--; }
    if (queued)           { ch->queued &= ~bit; s->n_queued_fids--; }
    if (*queued_ne)       { ch->queued_ne &= ~bit; s->n_queued_nonexempt--; }
    return queued;
}

static void fid_queue_set(struct p9_session *s, u32 fid, bool exempt) {
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u64 bit = 1ull << (fid % P9_FID_CHUNK);
    ch->queued |= bit;
    s->n_queued_fids++;
    if (!exempt) { ch->queued_ne |= bit; s->n_queued_nonexempt++; }
}

// Every allocated slot FREE, charged to nobody, and every count zero; the
// chunks stay. Drops no charge: the caller dropped them or there were none.
static void fid_table_clear(struct p9_session *s) {
    for (u32 k = 0; k < s->n_fid_chunks; k++) {
        struct p9_fid_chunk *ch = fid_chunk(s, k);
        for (u32 i = 0; i < P9_FID_CHUNK; i++) {
            ch->state[i] = P9_FID_FREE;
            ch->payer[i] = NULL;
        }
        ch->n_used    = 0;
        ch->share     = 0;
        ch->parked    = 0;
        ch->queued    = 0;
        ch->queued_ne = 0;
        ch->held      = 0;
    }
    s->n_bound_fids         = 0;
    s->n_reserved_slots     = 0;
    s->n_unsent_slots       = 0;
    s->n_reserved_nonexempt = 0;
    s->n_held_slots         = 0;
    s->n_parked_fids        = 0;
    s->n_queued_fids        = 0;
    s->n_queued_nonexempt   = 0;
}

// The Rattach binds the root. Nothing reserves a slot before the session is
// OPEN, so the root's is FREE; anything else is a second Rattach.
static int fid_bind_root(struct p9_session *s) {
    if (fid_state(s, s->root_fid) != P9_FID_FREE) return -1;
    fid_set(s, s->root_fid, P9_FID_BOUND);
    s->n_bound_fids++;
    return 0;
}

// =============================================================================
// Reserved fid slots (docs/FID-LIFECYCLE-DESIGN.md section 9). An outstanding
// op that may leave a fid bound when it ends holds that fid's slot: a walk the
// slot of the number it took, a Tclunk the slot of the fid its build unbound.
// The slot is held by number, so a take-back or a walk's bind turns it back
// into a bound one with no search, and no other request is handed its number
// until the holder ends (ARCH 21.12 part 4).
// =============================================================================

static struct p9_outstanding *entry(struct p9_session *s, u32 t);

static u32 slot_of(const struct p9_outstanding *e) {
    return e->kind == P9_TCLUNK ? e->fid : e->new_fid;
}

// A reservation is made at the build, before the frame is pushed: it starts
// unsent, and the push marks it on the wire (p9_session_mark_sent). The caller
// has made the slot RESERVED.
static void slot_reserve(struct p9_session *s, u16 t, bool exempt) {
    struct p9_outstanding *e = entry(s, t);
    e->holds_slot  = true;
    e->slot_unsent = true;
    e->slot_exempt = exempt;
    s->n_reserved_slots++;
    s->n_unsent_slots++;
    if (!exempt) s->n_reserved_nonexempt++;
}

// Drop an entry's hold on its slot, leaving the slot's state to the caller.
// False if it held none.
static bool slot_drop(struct p9_session *s, struct p9_outstanding *e) {
    if (!e->holds_slot) return false;
    if (e->slot_unsent) {
        e->slot_unsent = false;
        s->n_unsent_slots--;
    }
    if (!e->slot_exempt) s->n_reserved_nonexempt--;
    e->holds_slot  = false;
    e->slot_exempt = false;
    s->n_reserved_slots--;
    return true;
}

// The request ended binding nothing: its Rclunk, the walk's refusal, a
// take-back, or the Rflush of an abandoned walk with no Rwalk before it. The
// server holds no fid under the number, so it may be handed out again.
static void slot_release(struct p9_session *s, u16 t) {
    struct p9_outstanding *e = entry(s, t);
    if (!slot_drop(s, e)) return;
    fid_charge_drop(s, slot_of(e));
    fid_set(s, slot_of(e), P9_FID_FREE);
}

// Turn op `t`'s reserved slot into a bound fid: a walk's Rwalk, or the
// take-back of a Tclunk. -1 if the op holds no slot (a duplicate late reply).
static int slot_bind(struct p9_session *s, u16 t) {
    struct p9_outstanding *e = entry(s, t);
    if (!slot_drop(s, e)) return -1;
    fid_set(s, slot_of(e), P9_FID_BOUND);
    s->n_bound_fids++;
    return 0;
}

// At a walker's limit with `reserved` reservations and `queued` fids queued to
// the closer that it may wait for: a reply owed (a reservation it waits for and
// some frame on the wire, of any class: the waiter reads whatever comes), every
// such request still off the wire or only a queued fid (the closer's push will
// put its Tclunk on the wire, part 7), or nothing to wait for.
static enum p9_slot_room slot_wait(const struct p9_session *s, size_t reserved,
                                   size_t queued) {
    if (reserved == 0 && queued == 0) return P9_SLOT_FULL;
    return reserved > 0 && s->n_reserved_slots > s->n_unsent_slots ? P9_SLOT_OWED
                                                                   : P9_SLOT_STAGED;
}

static size_t slots_used(const struct p9_session *s) {
    return s->n_bound_fids + s->n_reserved_slots + s->n_held_slots;
}

// ARCH 21.12 parts 3 and 6. The limit is the cap for an exempt walker and the
// reserve boundary for the others. At the cap the walk waits while any slot
// is reserved; at the boundary only while one is reserved for a request of a
// Proc that is not exempt, since the TCB's overlapping walks could keep some
// reply owed forever (vote M95; fid_table.tla's wait_on_tcb cfg).
static enum p9_slot_room slot_room(const struct p9_session *s, bool exempt) {
    size_t used  = slots_used(s);
    size_t limit = exempt ? P9_SESSION_FIDS_MAX
                          : P9_SESSION_FIDS_MAX - P9_FID_RESERVE;
    if (used < limit)
        return used < (size_t)s->n_fid_chunks * P9_FID_CHUNK ? P9_SLOT_FREE
                                                             : P9_SLOT_GROW;
    return exempt ? slot_wait(s, s->n_reserved_slots, s->n_queued_fids)
                  : slot_wait(s, s->n_reserved_nonexempt, s->n_queued_nonexempt);
}

// =============================================================================
// The tag table (ARCH 21.11); tag value == table index.
// =============================================================================

static struct p9_tag_chunk *chunk(struct p9_session *s, u32 k) {
    return k == 0 ? &s->tags0 : k <= s->n_own ? &s->tags_own[k - 1u] : s->tag_dir[k];
}

static struct p9_outstanding *entry(struct p9_session *s, u32 t) {
    u32 k = t / P9_TAG_CHUNK;
    if (k >= s->n_chunks) return NULL;
    return &chunk(s, k)->e[t % P9_TAG_CHUNK];
}

// Owned by a sync waiter: the entries the reader handoff looks for.
static bool sync_owned(const struct p9_outstanding *e) {
    return e->owner != NULL && !e->async;
}

static void entry_zero(struct p9_outstanding *e) {
    e->active         = false;
    e->kind           = 0;
    e->fid            = 0;
    e->new_fid        = 0;
    e->op_id          = 0;
    e->awaiting_flush = false;
    e->owner_waits    = false;
    e->abandoned      = false;
    e->sent           = false;
    e->holds_slot     = false;
    e->slot_unsent    = false;
    e->slot_exempt    = false;
    e->clunk_queued   = false;
    e->clunk_queued_ne = false;
    e->flush_oldtag   = 0;
    e->walk_nwname    = 0;
    e->flush_tag      = 0;
    e->async          = false;
    e->parks          = false;
    e->owner          = NULL;
}

static void chunk_clear(struct p9_tag_chunk *ch) {
    for (u32 i = 0; i < P9_TAG_CHUNK; i++) entry_zero(&ch->e[i]);
    ch->n_active = 0;
    ch->n_sync   = 0;
}

// Add a chunk: 0, or -1 at tag_limit or when an allocation fails. The session's own
// come first; the directory is allocated with the first chunk past them.
static int grow(struct p9_session *s, enum p9_grow how) {
    u32 k = s->n_chunks;
    if (k >= P9_TAG_CHUNKS || k * P9_TAG_CHUNK >= s->tag_limit) return -1;
    if (k <= s->n_own) {
        chunk_clear(&s->tags_own[k - 1u]);
        s->n_chunks = k + 1;
        return 0;
    }
    if (!s->tag_dir) {
        s->tag_dir = table_alloc(s, TAG_DIR_BYTES, how);
        if (!s->tag_dir) return -1;
    }
    struct p9_tag_chunk *ch = table_alloc(s, sizeof(*ch), how);
    if (!ch) return -1;
    s->tag_dir[k] = ch;
    s->n_chunks   = k + 1;
    return 0;
}

// `held` ops of a kind have room for one more, in a share of 1/`part` of the table as
// it stands and at most `most`; the table grows for it. So the shares hold in a table
// that memory does not let grow, and there too a Tflush finds a tag and async ops
// leave some to sync ones. A table at tag_limit is as large as it is meant to be, and
// `most` alone bounds the share.
static bool share_room(struct p9_session *s, u32 held, u32 part, u32 most, enum p9_grow how) {
    u32 tags = s->n_chunks * P9_TAG_CHUNK;
    if (held >= most) return false;
    return tags >= s->tag_limit || held < tags / part || grow(s, how) == 0;
}

static bool op_room(struct p9_session *s, enum p9_grow how) {
    return share_room(s, s->n_active - s->n_flush, P9_OPS_PART, s->ops_max, how);
}

// Allocate the lowest free tag. An op needs room in the op share; a Tflush takes any
// free tag. Returns the tag, or -1.
static int alloc_tag(struct p9_session *s, bool flush) {
    if (!flush && !op_room(s, P9_GROW_RECLAIM)) return -1;
    for (u32 k = 0; k < s->n_chunks; k++) {
        struct p9_tag_chunk *ch = chunk(s, k);
        if (ch->n_active == P9_TAG_CHUNK) continue;
        for (u32 i = 0; i < P9_TAG_CHUNK; i++) {
            u32 t = k * P9_TAG_CHUNK + i;
            if (t >= s->tag_limit) return -1;
            if (!ch->e[i].active) return (int)t;
        }
    }
    return -1;
}

// Does a server running this kind change what a client caches? A Tlopen does when
// it truncates (p9_session_send_lopen).
bool p9_session_kind_mutates(u8 kind) {
    switch (kind) {
    case P9_TLCREATE: case P9_TWRITE:   case P9_TSETATTR: case P9_TSYMLINK:
    case P9_TMKNOD:   case P9_TRENAME:  case P9_TLINK:    case P9_TMKDIR:
    case P9_TRENAMEAT: case P9_TUNLINKAT:
        return true;
    default:
        return false;
    }
}

// Mark tag `t` active with the given op shape. Caller validates `t` is
// free.
static void mark_outstanding(struct p9_session *s, u16 t,
                              u8 kind, u32 fid, u32 new_fid) {
    struct p9_outstanding *e = entry(s, t);
    s->next_op_id++;
    entry_zero(e);
    e->active  = true;
    e->kind    = kind;
    e->fid     = fid;
    e->new_fid = new_fid;
    e->op_id   = s->next_op_id;
    e->mutates = p9_session_kind_mutates(kind);
    chunk(s, t / P9_TAG_CHUNK)->n_active++;
    s->n_active++;
    if (kind == P9_TFLUSH) s->n_flush++;
    s->total_sent++;
}

// Clear tag `t`. Caller validates `t` was active.
static void clear_outstanding(struct p9_session *s, u16 t) {
    struct p9_outstanding *e = entry(s, t);
    slot_release(s, t);
    if (e->kind == P9_TFLUSH) s->n_flush--;
    if (e->parks)             s->n_async--;
    if (sync_owned(e))        chunk(s, t / P9_TAG_CHUNK)->n_sync--;
    entry_zero(e);
    chunk(s, t / P9_TAG_CHUNK)->n_active--;
    s->n_active--;
    s->total_completed++;
}

// The active entry at the lowest tag >= *t, or NULL; skips idle chunks.
static struct p9_outstanding *next_active(struct p9_session *s, u32 *t) {
    for (u32 k = *t / P9_TAG_CHUNK; k < s->n_chunks; k++) {
        struct p9_tag_chunk *ch = chunk(s, k);
        u32 i = (k == *t / P9_TAG_CHUNK) ? *t % P9_TAG_CHUNK : 0;
        if (ch->n_active == 0) continue;
        for (; i < P9_TAG_CHUNK; i++) {
            if (!ch->e[i].active) continue;
            *t = k * P9_TAG_CHUNK + i;
            return &ch->e[i];
        }
    }
    return NULL;
}

// Check whether any LIVE in-flight op targets `fid` (as either `fid` or
// `new_fid`). Used by SendClunk / SendWalk(new_fid) / SendLopen / SendLcreate /
// SendWalkgetattr / SendSetattr / SendRename (SEVEN callers -- keep this list
// current: a stale list narrows future audit scoping, R2-F2) to
// enforce the spec's "no other in-flight op on the same fid" discipline.
//
// A FLUSHED op whose owner is gone (awaiting_flush without owner_waits, #845)
// is EXCLUDED: it has been cancelled, its reply is discarded (the I-10
// ownerless-demux path), and it will not act on the fid, so it does not block a
// fid op. A flushed op whose owner still waits (flush(5)) stays LIVE: a reply
// that beats its Rflush is honoured in full. This makes Tflush-then-Tclunk -- the
// standard cancel-then-close pattern -- legal: #294's cancel-at-close abandons
// (Tflush) an outstanding readiness op then IMMEDIATELY clunks its fid, before any
// Rflush has cleared the tag; counting the awaiting_flush entry here would refuse
// the clunk (-> the netd `ready`-fd Tclunk never goes out -> the slot leaks --
// exactly the leak the cancel-at-close was meant to close). The tag itself stays
// reserved until its Rflush (the I-10 reuse guard) -- that is orthogonal to this
// precondition, which is about whether a LIVE op references the fid.
static bool any_outstanding_on_fid(struct p9_session *s, u32 fid) {
    struct p9_outstanding *e;
    for (u32 t = 0; (e = next_active(s, &t)) != NULL; t++) {
        // A Tflush acts on no fid; its entry holds root_fid only as a
        // placeholder, which would refuse a setattr of a raw attach root fd.
        if (e->kind == P9_TFLUSH) continue;
        if (e->awaiting_flush && !e->owner_waits) continue;   // cancelled -> not live
        if (e->abandoned) continue;        // rolled-back abandon (#53-F1)
        if (e->fid == fid) return true;
        if (e->new_fid == fid) return true;
    }
    return false;
}

// =============================================================================
// Lifecycle.
// =============================================================================

int p9_session_init(struct p9_session *s, u32 root_fid, u32 msize) {
    if (!s) return -1;
    // The root's slot is in the first chunk, which needs no growth.
    if (root_fid >= P9_FID_CHUNK) return -1;
    if (msize == 0) return -1;
    s->magic            = P9_SESSION_MAGIC;
    s->state            = P9_SESS_INIT;
    s->root_fid         = root_fid;
    s->msize            = msize;
    s->negotiated_msize = 0;
    s->pooled           = false;
    s->fid_dir          = NULL;
    s->n_fid_chunks     = 1;
    s->fid_alloc_limit  = P9_SESSION_FIDS_MAX;
    s->fid_uncharge     = NULL;
    s->park_events      = 0;
    fid_table_clear(s);
    chunk_clear(&s->tags0);
    s->tags_own         = NULL;
    s->n_own            = 0;
    s->tag_dir          = NULL;
    s->n_chunks         = 1;
    s->n_active         = 0;
    s->n_flush          = 0;
    s->n_async          = 0;
    s->ops_max          = P9_OPS_MAX;
    s->async_max        = P9_ASYNC_MAX;
    s->tag_limit        = P9_TAG_LIMIT;
    s->next_op_id       = 0;
    s->total_sent       = 0;
    s->total_completed  = 0;
    return 0;
}

void p9_session_destroy(struct p9_session *s) {
    if (!s) return;
    if (s->magic != P9_SESSION_MAGIC) return;     // defensive: not ours
    // Clobber magic FIRST so subsequent calls into a freed/destroyed
    // session fast-fail (R9 F148 mirror — see docs/reference/39-hw-handles.md
    // caveat #2 for the kobj_*_unref pattern).
    s->magic            = 0;
    s->state            = P9_SESS_CLOSED;
    fid_charges_drop_all(s);
    if (s->fid_dir) {
        for (u32 k = 1; k < s->n_fid_chunks; k += FID_PAGE_CHUNKS) table_free(s, s->fid_dir[k], PAGE_SIZE);
        table_free(s, s->fid_dir, FID_DIR_BYTES);
        s->fid_dir = NULL;
    }
    s->n_fid_chunks     = 1;
    fid_table_clear(s);
    chunk_clear(&s->tags0);
    if (s->tag_dir) {
        for (u32 k = s->n_own + 1u; k < s->n_chunks; k++)
            table_free(s, s->tag_dir[k], sizeof(*s->tag_dir[k]));
        table_free(s, s->tag_dir, TAG_DIR_BYTES);
        s->tag_dir = NULL;
    }
    s->tags_own         = NULL;
    s->n_own            = 0;
    s->n_chunks         = 1;
    s->n_active         = 0;
    s->n_flush          = 0;
    s->n_async          = 0;
}

int p9_session_close(struct p9_session *s) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    // Refuse close while ops are in flight (spec's CloseSession action
    // requires Inflight = {}).
    if (s->n_active != 0) return -1;
    s->state            = P9_SESS_CLOSED;
    fid_charges_drop_all(s);
    fid_table_clear(s);
    return 0;
}

// =============================================================================
// Send: Tversion.
// =============================================================================

int p9_session_send_version(struct p9_session *s,
                            u8 *out, size_t cap,
                            const u8 *version, size_t version_len) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_INIT) return -1;
    if (!out) return -1;
    // Tversion uses NOTAG and never enters the tag table: it is out of band
    // relative to the tag pool, and dispatch_rmsg takes Rversion specially
    // (valid only in state INIT).
    const u8 *ver = (version != NULL) ? version : P9_DEFAULT_VERSION;
    size_t    ver_len = (version != NULL) ? version_len : sizeof(P9_DEFAULT_VERSION);
    int rc = p9_build_tversion(out, cap, P9_NOTAG, s->msize, ver, ver_len);
    if (rc < 0) return -1;
    // No outstanding slot taken; Tversion is out-of-band.
    s->total_sent++;
    return rc;
}

// =============================================================================
// Send: Tattach.
// =============================================================================

int p9_session_send_attach(struct p9_session *s,
                           u8 *out, size_t cap,
                           const u8 *uname, size_t uname_len,
                           const u8 *aname, size_t aname_len,
                           u32 n_uname) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_VERSIONED) return -1;
    if (!out) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tattach(out, cap, (u16)t,
                              s->root_fid, P9_NOFID,
                              uname, uname_len,
                              aname, aname_len,
                              n_uname);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TATTACH, s->root_fid, s->root_fid);
    return rc;
}

// =============================================================================
// Send: Twalk.
// =============================================================================

// The slot a walk's new fid takes: FREE below the walker's limit (the caller
// grew the table if it had to), the lowest such number. P9_NOFID otherwise.
static u32 walk_slot(const struct p9_session *s, bool exempt) {
    if (slot_room(s, exempt) != P9_SLOT_FREE) return P9_NOFID;
    return fid_lowest_free(s);
}

static bool slot_held(const struct p9_session *s, u32 fid) {
    return fid_state(s, fid) == P9_FID_RESERVED &&
           ((fid_chunk_c(s, fid / P9_FID_CHUNK)->held >> (fid % P9_FID_CHUNK)) & 1u);
}

u32 p9_session_hold_slot(struct p9_session *s, bool exempt) {
    if (!s || s->magic != P9_SESSION_MAGIC || s->state != P9_SESS_OPEN) return P9_NOFID;
    u32 f = walk_slot(s, exempt);
    if (f == P9_NOFID) return P9_NOFID;
    fid_set(s, f, P9_FID_RESERVED);
    fid_chunk(s, f / P9_FID_CHUNK)->held |= 1ull << (f % P9_FID_CHUNK);
    s->n_held_slots++;
    return f;
}

// End the hold, leaving the slot RESERVED for the caller to pass on or free.
static void hold_end(struct p9_session *s, u32 fid) {
    fid_chunk(s, fid / P9_FID_CHUNK)->held &= ~(1ull << (fid % P9_FID_CHUNK));
    s->n_held_slots--;
}

int p9_session_drop_held(struct p9_session *s, u32 fid) {
    if (!s || s->magic != P9_SESSION_MAGIC || !slot_held(s, fid)) return -1;
    hold_end(s, fid);
    fid_charge_drop(s, fid);
    fid_set(s, fid, P9_FID_FREE);
    return 0;
}

// Build a Twalk into slot `held`, or with P9_NOFID into one taken here. A failure
// leaves a held slot held.
static int walk_build(struct p9_session *s,
                      u8 *out, size_t cap,
                      u32 src_fid, bool exempt, u32 held, u32 *new_fid,
                      u16 nwname,
                      const u8 *const *names,
                      const size_t *name_lens) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out || !new_fid) return -1;
    if (!fid_bound(s, src_fid)) return -1;
    if (nwname > P9_MAX_WALK) return -1;
    // A table with no slot for this walker fails the walk CLOSED here (clean
    // -1, no server round-trip, no shared-session death); the client asked
    // first and waited or refused (ARCH 21.12). The walk then reserves the
    // slot its fid will bind, so no peer can take it while the walk waits for
    // its Rwalk (FID-LIFECYCLE section 9).
    if (held != P9_NOFID && !slot_held(s, held)) return -1;
    u32 nf = held != P9_NOFID ? held : walk_slot(s, exempt);
    if (nf == P9_NOFID) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_twalk(out, cap, (u16)t,
                            src_fid, nf,
                            nwname, names, name_lens);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TWALK, src_fid, nf);
    entry(s, (u32)t)->walk_nwname = nwname;
    if (held != P9_NOFID) hold_end(s, nf);           // the walk's entry holds it now
    else                  fid_set(s, nf, P9_FID_RESERVED);
    slot_reserve(s, (u16)t, exempt);
    *new_fid = nf;
    return rc;
}

int p9_session_send_walk(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 src_fid, bool exempt, u32 *new_fid,
                         u16 nwname,
                         const u8 *const *names,
                         const size_t *name_lens) {
    return walk_build(s, out, cap, src_fid, exempt, P9_NOFID, new_fid,
                      nwname, names, name_lens);
}

int p9_session_send_walk_held(struct p9_session *s,
                              u8 *out, size_t cap,
                              u32 src_fid, bool exempt, u32 held,
                              u16 nwname,
                              const u8 *const *names,
                              const size_t *name_lens) {
    u32 nf;
    if (held == P9_NOFID) return -1;
    return walk_build(s, out, cap, src_fid, exempt, held, &nf,
                      nwname, names, name_lens);
}

// =============================================================================
// Send: Twalkgetattr (POUNCE, 140).
// =============================================================================

int p9_session_send_walkgetattr(struct p9_session *s,
                                u8 *out, size_t cap,
                                u32 src_fid, bool exempt, u32 *new_fid,
                                u64 request_mask,
                                u16 nwname,
                                const u8 *const *names,
                                const size_t *name_lens) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, src_fid)) return -1;
    if (nwname > P9_MAX_WALK) return -1;
    // send_walk's slot applies only when a fid will bind; the query names no
    // destination (nothing binds, nothing to reserve).
    u32 nf = P9_NOFID;
    if (new_fid) {
        nf = walk_slot(s, exempt);
        if (nf == P9_NOFID) return -1;
    }
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_twalkgetattr(out, cap, (u16)t,
                                   src_fid, nf, request_mask,
                                   nwname, names, name_lens);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TWALKGETATTR, src_fid, nf);
    entry(s, (u32)t)->walk_nwname = nwname;
    if (new_fid) {
        fid_set(s, nf, P9_FID_RESERVED);
        slot_reserve(s, (u16)t, exempt);
        *new_fid = nf;
    }
    return rc;
}

void p9_session_drop_charges(struct p9_session *s) {
    if (!s || s->magic != P9_SESSION_MAGIC) return;
    fid_charges_drop_all(s);
}

int p9_session_fid_handover(struct p9_session *s, u32 fid, enum p9_handover how,
                            bool exempt) {
    if (!s || s->magic != P9_SESSION_MAGIC) return -1;
    if (fid == s->root_fid || fid_state(s, fid) != P9_FID_BOUND) return -1;
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u64 bit = 1ull << (fid % P9_FID_CHUNK);
    if (ch->queued & bit) return -1;
    if (ch->parked & bit) {
        // A parked fid whose Tclunk could not be sent goes to the closer.
        if (how != P9_HANDOVER_QUEUE) return -1;
        ch->parked &= ~bit;
        s->n_parked_fids--;
    }
    fid_charge_drop(s, fid);
    if (how == P9_HANDOVER_PARK) {
        ch->parked |= bit;
        s->n_parked_fids++;
        s->park_events++;
    } else if (how == P9_HANDOVER_QUEUE) {
        fid_queue_set(s, fid, exempt);
    }
    return 0;
}

int p9_session_fid_unpark(struct p9_session *s, u32 fid) {
    if (!s || s->magic != P9_SESSION_MAGIC || fid_state(s, fid) != P9_FID_BOUND) return -1;
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u64 bit = 1ull << (fid % P9_FID_CHUNK);
    if (!(ch->parked & bit)) return -1;
    ch->parked &= ~bit;
    s->n_parked_fids--;
    return 0;
}

int p9_session_fid_unqueue(struct p9_session *s, u32 fid) {
    if (!s || s->magic != P9_SESSION_MAGIC || fid_state(s, fid) != P9_FID_BOUND) return -1;
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u64 bit = 1ull << (fid % P9_FID_CHUNK);
    if (!(ch->queued & bit)) return -1;
    bool ne;
    (void)fid_handover_clear(s, fid, &ne);
    return 0;
}

int p9_session_charge_bound(struct p9_session *s, u32 fid, void *payer, bool share) {
    if (!s || s->magic != P9_SESSION_MAGIC || !s->fid_uncharge || !payer) return -1;
    if (fid == s->root_fid || fid_state(s, fid) != P9_FID_BOUND) return -1;
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u32 i = fid % P9_FID_CHUNK;
    u64 bit = 1ull << i;
    if (ch->payer[i] || ((ch->parked | ch->queued) & bit)) return -1;
    ch->payer[i] = payer;
    if (share) ch->share |= bit;
    return 0;
}

int p9_session_charge_slot(struct p9_session *s, u32 fid, void *payer, bool share) {
    if (!s || s->magic != P9_SESSION_MAGIC || !s->fid_uncharge || !payer) return -1;
    if (fid_state(s, fid) != P9_FID_RESERVED) return -1;
    struct p9_fid_chunk *ch = fid_chunk(s, fid / P9_FID_CHUNK);
    u32 i = fid % P9_FID_CHUNK;
    if (ch->payer[i]) return -1;
    ch->payer[i] = payer;
    if (share) ch->share |= 1ull << i;
    return 0;
}

// =============================================================================
// Send: Tclunk.
// =============================================================================

int p9_session_send_clunk(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, bool exempt) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    if (fid == s->root_fid) return -1;
    // Spec's SendClunk precondition: no other in-flight op targets fid.
    if (any_outstanding_on_fid(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tclunk(out, cap, (u16)t, fid);
    if (rc < 0) return -1;
    // Send-time unbind (spec's client discipline: no further ops on
    // this fid even while Tclunk's Rmsg is in flight). The fid's slot stays
    // reserved until the Rclunk, so a take-back can always re-bind it and no
    // walk is handed the number while the server may still hold the fid.
    mark_outstanding(s, (u16)t, P9_TCLUNK, fid, fid);
    // The kernel's hand-over ends here too (part 7); a take-back of the
    // closer's Tclunk queues the fid again.
    struct p9_outstanding *ce = entry(s, (u16)t);
    ce->clunk_queued = fid_handover_clear(s, fid, &ce->clunk_queued_ne);
    // The share is uncharged here, not at the Rclunk, so a Proc at its share
    // is never refused for its own unread Rclunks (ARCH 21.12 part 5).
    fid_charge_drop(s, fid);
    fid_set(s, fid, P9_FID_RESERVED);
    s->n_bound_fids--;
    slot_reserve(s, (u16)t, exempt);
    return rc;
}

// =============================================================================
// Send: Tflush -- cancel an in-flight request: its owner gone (#845), or still
// waiting for whichever answer comes first (flush(5), owner_waits).
// =============================================================================

int p9_session_send_flush(struct p9_session *s,
                          u8 *out, size_t cap,
                          u16 oldtag) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    // Valid wherever a real-tag op can be outstanding: steady-state ops are
    // OPEN, the handshake's Tattach is VERSIONED. Tversion uses NOTAG and is
    // never in the tag table, so it is never flushable.
    if (s->state != P9_SESS_OPEN && s->state != P9_SESS_VERSIONED) return -1;
    if (!out) return -1;
    struct p9_outstanding *victim = entry(s, oldtag);
    if (!victim || !victim->active) return -1;   // nothing in flight under oldtag
    if (victim->kind == P9_TFLUSH) return -1;    // never flush a flush
    if (victim->awaiting_flush) return -1;       // already being flushed
    int t = alloc_tag(s, true);
    if (t < 0) return -1;                        // no tag: the table cannot grow
    int rc = p9_build_tflush(out, cap, (u16)t, oldtag);
    if (rc < 0) return -1;
    // The flush op is fid-less; root_fid is a placeholder (matches
    // version/attach), which any_outstanding_on_fid skips. alloc_tag skipped
    // the active `oldtag`, so t != oldtag, and a growth moves no entry, so the
    // victim pointer survives. Record oldtag so the Rflush can free it, and
    // reserve oldtag against reuse until that Rflush (9P: oldtag not reusable
    // until Rflush -- the I-10 guard); the victim records the flush's tag, so
    // an unstage finds it without a search.
    mark_outstanding(s, (u16)t, P9_TFLUSH, s->root_fid, s->root_fid);
    entry(s, (u32)t)->flush_oldtag = oldtag;
    victim->awaiting_flush = true;
    victim->flush_tag      = (u16)t;
    return rc;
}

// #52: reclaim the tag of an op whose frame NEVER reached the wire (a
// never-sent abort). The transport send contract is all-or-nothing (zero
// bytes pushed on back-pressure; a genuine break latches the session dead
// elsewhere), so on the never-sent paths -- a self-dying sender refusing to
// park, a spill-OOM under back-pressure -- the server has NEVER seen this tag.
// Clearing it is therefore I-10-safe: no late reply can ever arrive for a request that was
// never sent, so immediate reuse cannot be mis-attributed. Without this,
// each such abort leaks a tag of the op share on a LIVE shared session, and
// enough of them leave every op on the mount waiting for a tag forever.
//
// Fail-soft guards: an inactive tag is a no-op; an awaiting_flush tag is
// owned by the #845 flush protocol (freed only by its Rflush) and is left
// alone -- a never-sent op can never be a flush victim (flush targets
// in-flight ops), so hitting that guard means the caller is wrong and
// leaving the slot is the conservative disposition.
void p9_session_abort_unsent(struct p9_session *s, u16 tag) {
    if (!s) return;
    if (s->magic != P9_SESSION_MAGIC) return;
    struct p9_outstanding *e = entry(s, tag);
    if (!e || !e->active) return;
    if (e->awaiting_flush) return;
    if (e->abandoned) return;   // sent (rolled-back abandon) -- not ours
    clear_outstanding(s, tag);
}

// abort_unsent leaves a never-sent Tclunk's fid unbound, which is right only
// on a dead session: the fid died with it. On a live session the server still
// holds the fid, so its Tclunk must be resubmitted or handed to the closer
// (FID-LIFECYCLE section 9), and a take-back restores the fid too. That is
// also what 9p_client.tla says: it has no step for a send that never
// happened. The re-bind uses the slot the Tclunk kept reserved, so it cannot
// fail on capacity even when the caller dropped the lock to park after the
// build. A walk taken back frees its slot, which the server never saw.
int p9_session_retract_unsent(struct p9_session *s, u16 tag) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    struct p9_outstanding *op = entry(s, tag);
    if (!op || !op->active || op->awaiting_flush || op->abandoned) return -1;
    int rc = 0;
    if (op->kind == P9_TCLUNK) {
        rc = slot_bind(s, tag);
        if (rc == 0 && op->clunk_queued) fid_queue_set(s, slot_of(op), !op->clunk_queued_ne);
    }
    clear_outstanding(s, tag);
    return rc;
}

// #53: roll back a Tflush whose frame could NOT be pushed because the c2s
// ring is transiently FULL (P9_TRANSPORT_EAGAIN) -- back-pressure, not a
// break. The DIED-path / abandon-path senders must neither park (a dying
// thread is unwinding; an abandoner holds c->lock in a teardown) nor latch
// the WHOLE shared session dead (the #349 collapse on a different send
// path). Undo exactly what send_flush staged: free the flush op's own tag
// (never sent -> I-10-safe, as above) and clear the victim's
// awaiting_flush, restoring the pre-#845 ownerless reclaim -- the victim
// tag stays ACTIVE until its late original reply is drained ownerlessly by
// a survivor's reader, or session teardown reclaims it (the documented
// no-regression fallback the flush-BUILD-failure path already takes).
//
// The victim names its flush's tag (flush_tag): at most one flush per oldtag
// can exist (send_flush rejects an already-awaiting_flush victim), and a real
// flush entry is (active && kind==TFLUSH && flush_oldtag==oldtag). If the
// victim is not awaiting_flush, or its flush_tag names no such entry, the
// state did not come from send_flush -- leave everything untouched
// (fail-soft).
// #52/#53 R2-F1: the flush-BUILD-failure fallback (tag pool full at the
// abandon instant, or a non-OPEN state) stages NO flush, so flush_rollback
// (which requires awaiting_flush) cannot run -- yet the owner is exactly as
// gone as on the EAGAIN path. Mark the victim abandoned directly so the
// #294 cancel-then-close Tclunk is not refused on this rarer sibling path.
// Fail-soft: only an active, un-flushed, un-abandoned tag is marked; a tag
// with a flush in flight is owned by the flush protocol.
void p9_session_mark_abandoned(struct p9_session *s, u16 tag) {
    if (!s) return;
    if (s->magic != P9_SESSION_MAGIC) return;
    struct p9_outstanding *e = entry(s, tag);
    if (!e || !e->active) return;
    if (e->awaiting_flush) return;
    e->abandoned = true;
}

// Free the never-sent flush that send_flush staged for `oldtag` and clear
// the victim's awaiting_flush. True when the (victim, flush-slot) pair matched.
static bool flush_unstage(struct p9_session *s, u16 oldtag) {
    if (!s) return false;
    if (s->magic != P9_SESSION_MAGIC) return false;
    struct p9_outstanding *victim = entry(s, oldtag);
    if (!victim || !victim->active || !victim->awaiting_flush) return false;
    struct p9_outstanding *fl = entry(s, victim->flush_tag);
    if (!fl || !fl->active || fl->kind != P9_TFLUSH || fl->flush_oldtag != oldtag)
        return false;
    clear_outstanding(s, victim->flush_tag);
    victim->awaiting_flush = false;
    victim->owner_waits    = false;
    victim->flush_tag      = 0;
    return true;
}

void p9_session_flush_rollback(struct p9_session *s, u16 oldtag) {
    // #53-audit F1: the victim's owner is gone and no flush is in flight.
    // Without this bit the victim counts LIVE in any_outstanding_on_fid
    // and the #294 cancel-then-close Tclunk that dev9p_close issues NEXT
    // is refused with no retry -- re-opening the #294 netd slot leak (+
    // tag accumulation on deferred-reply servers) on the exact congestion
    // path #53 targets. The late original reply still frees the tag.
    if (flush_unstage(s, oldtag)) entry(s, oldtag)->abandoned = true;
}

// The owner still waits, so the victim goes back to being an ordinary
// in-flight op: its reply completes it and frees its tag.
void p9_session_flush_retract(struct p9_session *s, u16 oldtag) {
    (void)flush_unstage(s, oldtag);
}

void p9_session_flush_owner_waits(struct p9_session *s, u16 oldtag, bool waits) {
    if (!s) return;
    if (s->magic != P9_SESSION_MAGIC) return;
    struct p9_outstanding *e = entry(s, oldtag);
    if (!e || !e->active) return;
    if (!e->awaiting_flush) return;
    e->owner_waits = waits;
}

// =============================================================================
// Send: IO family (Tlopen / Tlcreate / Tread / Twrite). Each shares the
// OPEN-state + fid-bound preconditions; mutation-shaped ops (lopen,
// lcreate) additionally require no other in-flight op on fid.
// =============================================================================

int p9_session_send_lopen(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, u32 flags) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Tlopen mutates server-side fid state; refuse concurrent ops on fid.
    if (any_outstanding_on_fid(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tlopen(out, cap, (u16)t, fid, flags);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TLOPEN, fid, fid);
    if (flags & 01000u) entry(s, (u16)t)->mutates = true;   // 9P2000.L's O_TRUNC
    return rc;
}

int p9_session_send_lcreate(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid,
                            const u8 *name, size_t name_len,
                            u32 flags, u32 mode, u32 gid) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    if (name_len == 0 || name_len > P9_NAME_MAX) return -1;
    if (!name) return -1;
    // Tlcreate rebinds fid to the new file at server-side; refuse
    // concurrent ops on fid (the binding is observable as soon as the
    // server processes the request).
    if (any_outstanding_on_fid(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tlcreate(out, cap, (u16)t, fid,
                               name, name_len, flags, mode, gid);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TLCREATE, fid, fid);
    return rc;
}

int p9_session_send_read(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 fid, u64 offset, u32 count) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Tread permits concurrent ops on fid (offset is explicit on the wire).
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tread(out, cap, (u16)t, fid, offset, count);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TREAD, fid, fid);
    return rc;
}

int p9_session_send_write(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, u64 offset,
                          u32 count, const u8 *data) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    if (count > 0 && !data) return -1;
    // Twrite permits concurrent ops on fid (offset is explicit on the wire).
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_twrite(out, cap, (u16)t, fid, offset, count, data);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TWRITE, fid, fid);
    return rc;
}

// =============================================================================
// Send: metadata family (Tgetattr / Tsetattr / Treaddir / Tstatfs / Tfsync).
// Read-shaped ops permit concurrent fids; setattr is mutation-shaped and
// requires fid-exclusion.
// =============================================================================

int p9_session_send_getattr(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid, u64 request_mask) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Tgetattr is read-shaped — concurrent ops on fid permitted.
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tgetattr(out, cap, (u16)t, fid, request_mask);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TGETATTR, fid, fid);
    return rc;
}

int p9_session_send_setattr(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid, const struct p9_setattr *attr) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    if (!attr) return -1;
    // Tsetattr mutates server-side metadata; refuse concurrent ops on fid.
    if (any_outstanding_on_fid(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tsetattr(out, cap, (u16)t, fid, attr);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TSETATTR, fid, fid);
    return rc;
}

int p9_session_send_readdir(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid, u64 offset, u32 count) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Treaddir permits concurrent ops on fid (offset is explicit on the wire).
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_treaddir(out, cap, (u16)t, fid, offset, count);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TREADDIR, fid, fid);
    return rc;
}

int p9_session_send_statfs(struct p9_session *s,
                           u8 *out, size_t cap,
                           u32 fid) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Tstatfs is read-only at the fid — concurrent permitted.
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tstatfs(out, cap, (u16)t, fid);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TSTATFS, fid, fid);
    return rc;
}

int p9_session_send_fsync(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, u32 datasync) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Tfsync is a barrier; concurrent calls on the same fid are wasteful
    // but not undefined (idempotent). Permitted.
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tfsync(out, cap, (u16)t, fid, datasync);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TFSYNC, fid, fid);
    return rc;
}

// A lock request's proc_id is its fid, never a pid. Its client_id is the caller's
// to name: the identity a take's records count against, which a server keying
// owners by the two also reads, so a fid's requests must all name the same one.
int p9_session_send_lock(struct p9_session *s, u8 *out, size_t cap,
                         u32 fid, u8 type, u32 flags, u64 start, u64 length,
                         const u8 *client, u16 client_len) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    // Stratum keys a lock by its fid, and counts a take's records against
    // client_id, which names the identity and not the owner. proc_id names the
    // owner within one session; fid numbers restart per session.
    int rc = p9_build_tlock(out, cap, (u16)t, fid, type, flags, start, length,
                            fid, client, client_len);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TLOCK, fid, fid);
    return rc;
}

int p9_session_send_getlock(struct p9_session *s, u8 *out, size_t cap,
                            u32 fid, u8 type, u64 start, u64 length,
                            const u8 *client, u16 client_len) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tgetlock(out, cap, (u16)t, fid, type, start, length,
                               fid, client, client_len);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TGETLOCK, fid, fid);
    return rc;
}

// =============================================================================
// Send: mutation family. All ops require state OPEN + fid_bound on the
// targeting fid. Trename is fid-exclusive (server-side identity mutation);
// other mutation ops permit concurrent ops on the same fid (server
// serializes per directory entry internally).
// =============================================================================

int p9_session_send_symlink(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid,
                            const u8 *name, size_t name_len,
                            const u8 *symtgt, size_t symtgt_len,
                            u32 gid) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    if (name_len == 0 || name_len > P9_NAME_MAX) return -1;
    if (!name) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tsymlink(out, cap, (u16)t, fid,
                               name, name_len, symtgt, symtgt_len, gid);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TSYMLINK, fid, fid);
    return rc;
}

int p9_session_send_mknod(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 dfid,
                          const u8 *name, size_t name_len,
                          u32 mode, u32 major, u32 minor, u32 gid) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, dfid)) return -1;
    if (name_len == 0 || name_len > P9_NAME_MAX) return -1;
    if (!name) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tmknod(out, cap, (u16)t, dfid,
                             name, name_len, mode, major, minor, gid);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TMKNOD, dfid, dfid);
    return rc;
}

int p9_session_send_rename(struct p9_session *s,
                           u8 *out, size_t cap,
                           u32 fid, u32 dfid,
                           const u8 *name, size_t name_len) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    if (!fid_bound(s, dfid)) return -1;
    if (name_len == 0 || name_len > P9_NAME_MAX) return -1;
    if (!name) return -1;
    // Trename mutates server-side identity of fid; refuse concurrent ops.
    if (any_outstanding_on_fid(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_trename(out, cap, (u16)t, fid, dfid, name, name_len);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TRENAME, fid, fid);
    return rc;
}

int p9_session_send_readlink(struct p9_session *s,
                             u8 *out, size_t cap,
                             u32 fid) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_treadlink(out, cap, (u16)t, fid);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TREADLINK, fid, fid);
    return rc;
}

int p9_session_send_link(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 dfid, u32 fid,
                         const u8 *name, size_t name_len) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, dfid)) return -1;
    if (!fid_bound(s, fid)) return -1;
    if (name_len == 0 || name_len > P9_NAME_MAX) return -1;
    if (!name) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tlink(out, cap, (u16)t, dfid, fid, name, name_len);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TLINK, dfid, fid);
    return rc;
}

int p9_session_send_mkdir(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 dfid,
                          const u8 *name, size_t name_len,
                          u32 mode, u32 gid) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, dfid)) return -1;
    if (name_len == 0 || name_len > P9_NAME_MAX) return -1;
    if (!name) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tmkdir(out, cap, (u16)t, dfid, name, name_len, mode, gid);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TMKDIR, dfid, dfid);
    return rc;
}

int p9_session_send_renameat(struct p9_session *s,
                             u8 *out, size_t cap,
                             u32 olddirfid,
                             const u8 *oldname, size_t oldname_len,
                             u32 newdirfid,
                             const u8 *newname, size_t newname_len) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, olddirfid)) return -1;
    if (!fid_bound(s, newdirfid)) return -1;
    if (oldname_len == 0 || oldname_len > P9_NAME_MAX) return -1;
    if (newname_len == 0 || newname_len > P9_NAME_MAX) return -1;
    if (!oldname || !newname) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_trenameat(out, cap, (u16)t,
                                olddirfid, oldname, oldname_len,
                                newdirfid, newname, newname_len);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TRENAMEAT, olddirfid, newdirfid);
    return rc;
}

int p9_session_send_unlinkat(struct p9_session *s,
                             u8 *out, size_t cap,
                             u32 dfid,
                             const u8 *name, size_t name_len,
                             u32 flags) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, dfid)) return -1;
    if (name_len == 0 || name_len > P9_NAME_MAX) return -1;
    if (!name) return -1;
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tunlinkat(out, cap, (u16)t, dfid, name, name_len, flags);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TUNLINKAT, dfid, dfid);
    return rc;
}

// =============================================================================
// Send: Weft extension (Weft-6) -- request the per-flow zero-copy ring.
// =============================================================================

int p9_session_send_weft(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 fid) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Tweft is read-shaped (returns the flow's stable share_id + geometry;
    // idempotent on the netd side, no client-side fid mutation) -- concurrent
    // ops on fid permitted.
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tweft(out, cap, (u16)t, fid);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TWEFT, fid, fid);
    return rc;
}

int p9_session_send_weftio(struct p9_session *s,
                           u8 *out, size_t cap,
                           u32 fid, u32 off, u32 len, u32 dir) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (s->state != P9_SESS_OPEN) return -1;
    if (!out) return -1;
    if (!fid_bound(s, fid)) return -1;
    // Tweftio is read/write-shaped (the descriptor is kernel-validated; the
    // server acts on the ring in place + returns a count); no client-side fid
    // mutation -- concurrent ops on fid permitted, the elected reader demuxes
    // by tag.
    int t = alloc_tag(s, false);
    if (t < 0) return -1;
    int rc = p9_build_tweftio(out, cap, (u16)t, fid, off, len, dir);
    if (rc < 0) return -1;
    mark_outstanding(s, (u16)t, P9_TWEFTIO, fid, fid);
    return rc;
}

// =============================================================================
// Receive: dispatch by tag, apply state mutation.
// =============================================================================

static void zero_result(struct p9_dispatch_result *out) {
    out->kind          = 0;
    out->fid           = 0;
    out->new_fid       = 0;
    out->bound_new_fid = P9_NOFID;
    out->bound_exempt  = false;
    out->op_id         = 0;
    out->is_error      = false;
    out->ecode         = 0;
    out->nwqid         = 0;
    out->version_msize = 0;
    out->version_len   = 0;
    out->version_ptr   = NULL;
    out->attach_qid.type    = 0;
    out->attach_qid.version = 0;
    out->attach_qid.path    = 0;
    for (size_t i = 0; i < P9_MAX_WALK; i++) {
        out->qids[i].type    = 0;
        out->qids[i].version = 0;
        out->qids[i].path    = 0;
    }
    out->open_qid.type    = 0;
    out->open_qid.version = 0;
    out->open_qid.path    = 0;
    out->open_iounit      = 0;
    out->read_count       = 0;
    out->read_data        = NULL;
    out->write_count      = 0;
    // Metadata family zero-init.
    out->attr.valid       = 0;
    out->attr.qid.type    = 0;
    out->attr.qid.version = 0;
    out->attr.qid.path    = 0;
    out->attr.mode        = 0;
    out->attr.uid         = 0;
    out->attr.gid         = 0;
    out->attr.nlink       = 0;
    out->attr.rdev        = 0;
    out->attr.size        = 0;
    out->attr.blksize     = 0;
    out->attr.blocks      = 0;
    out->attr.atime_sec   = 0;
    out->attr.atime_nsec  = 0;
    out->attr.mtime_sec   = 0;
    out->attr.mtime_nsec  = 0;
    out->attr.ctime_sec   = 0;
    out->attr.ctime_nsec  = 0;
    out->attr.btime_sec   = 0;
    out->attr.btime_nsec  = 0;
    out->attr.gen         = 0;
    out->attr.data_version = 0;
    out->statfs.type      = 0;
    out->statfs.bsize     = 0;
    out->statfs.blocks    = 0;
    out->statfs.bfree     = 0;
    out->statfs.bavail    = 0;
    out->statfs.files     = 0;
    out->statfs.ffree     = 0;
    out->statfs.fsid      = 0;
    out->statfs.namelen   = 0;
    out->readdir_count    = 0;
    out->readdir_data     = NULL;
    out->created_qid.type    = 0;
    out->created_qid.version = 0;
    out->created_qid.path    = 0;
    out->readlink_target     = NULL;
    out->readlink_target_len = 0;
    out->weft_geom.share_id     = 0;
    out->weft_geom.ring_size    = 0;
    out->weft_geom.ring_entries = 0;
    out->weftio_count           = 0;
}

// Special path for Rversion: tag is NOTAG; not from the tag table;
// only valid in state INIT.
static int dispatch_rversion(struct p9_session *s,
                              const u8 *rmsg, size_t len,
                              struct p9_dispatch_result *out) {
    if (s->state != P9_SESS_INIT) return -1;
    u16 tag;
    u32 msize;
    const u8 *version_ptr;
    u16 version_len;
    int rc = p9_parse_rversion(rmsg, len, &tag, &msize, &version_ptr, &version_len);
    if (rc < 0) return -1;
    if (tag != P9_NOTAG) return -1;
    // AS-R1: parsing a version string is not agreement on the dialect. This
    // engine only implements 9P2000.L. Refuse before publishing VERSIONED;
    // otherwise an "unknown" reply can enable .L operations on a non-.L peer.
    if (version_len != sizeof(P9_DEFAULT_VERSION)) return -1;
    for (size_t i = 0; i < sizeof(P9_DEFAULT_VERSION); i++)
        if (version_ptr[i] != P9_DEFAULT_VERSION[i]) return -1;
    if (msize < P9_HDR_LEN || s->msize < P9_HDR_LEN) return -1;
    // Negotiate down: per spec the server's msize is the final value.
    s->negotiated_msize  = (msize <= s->msize) ? msize : s->msize;
    s->state             = P9_SESS_VERSIONED;
    s->total_completed++;
    out->kind            = P9_TVERSION;
    out->fid             = s->root_fid;
    out->new_fid         = s->root_fid;
    out->op_id           = 0;
    out->version_msize   = s->negotiated_msize;
    out->version_len     = version_len;
    out->version_ptr     = version_ptr;
    return 0;
}

// flush(5): "If a response to the flushed request is received before the
// Rflush, the client must honor the response as if it had not been flushed."
// The only fid state a reply creates is a walk's new fid, so a late successful
// walk binds it -- into the slot the walk reserved -- and reports it in
// out->bound_new_fid for the closer, since its owner is gone
// (FID-LIFECYCLE section 9). The bind rule is the ordinary arms' (only a full
// walk binds). holds_slot doubles
// as "not yet honoured": a duplicate late reply finds it clear and binds
// nothing. The tag itself stays reserved until the Rflush, as before.
static void honour_late_walk(struct p9_session *s, struct p9_outstanding *op,
                             u16 tag, u8 type, const u8 *rmsg, size_t len,
                             struct p9_dispatch_result *out) {
    if (!op->holds_slot) return;
    if (type != (u8)(op->kind + 1)) return;          // an Rlerror binds nothing
    u16 tag_check;
    u16 nwqid;
    if (op->kind == P9_TWALK) {
        if (p9_parse_rwalk(rmsg, len, &tag_check, &nwqid,
                           out->qids, op->walk_nwname) < 0) return;
        if (nwqid != op->walk_nwname) return;
    } else if (op->kind == P9_TWALKGETATTR) {
        const u8 *body = NULL;
        if (p9_parse_rwalkgetattr(rmsg, len, &tag_check, &nwqid,
                                  out->qids, op->walk_nwname, &body) < 0) return;
        if (nwqid != op->walk_nwname) return;
    } else {
        return;
    }
    if (tag_check != tag) return;
    bool exempt = op->slot_exempt;
    if (slot_bind(s, tag) == 0) {
        out->bound_new_fid = op->new_fid;
        out->bound_exempt  = exempt;
    }
}

// Apply a reply to the op it answers: check its type, parse it, make its
// state mutation and fill *out. Whether the tag is freed is the caller's.
static int apply_rmsg(struct p9_session *s, struct p9_outstanding *op,
                      u16 tag, u8 type, const u8 *rmsg, size_t len,
                      struct p9_dispatch_result *out) {
    int rc;
    // Type must match (or be Rlerror). The R-msg of T-msg `kind` is
    // numerically kind + 1.
    u8 expected_r = (u8)(op->kind + 1);
    if (type != expected_r && type != P9_RLERROR) {
        return -1;
    }

    // Apply state mutation based on the actual response type.
    if (type == P9_RLERROR) {
        u16 tag_check;
        u32 ecode;
        rc = p9_parse_rlerror(rmsg, len, &tag_check, &ecode);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // No fid mutation on Rlerror (note: clunk's Send-time unbind
        // STAYS — the client already treated the fid as gone).
        out->is_error = true;
        out->ecode    = ecode;
    } else if (op->kind == P9_TATTACH) {
        u16 tag_check;
        struct p9_qid qid;
        rc = p9_parse_rattach(rmsg, len, &tag_check, &qid);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // Bind the root fid.
        if (fid_bind_root(s) < 0) return -1;
        s->state          = P9_SESS_OPEN;
        out->attach_qid   = qid;
    } else if (op->kind == P9_TWALK) {
        u16 tag_check;
        u16 nwqid;
        rc = p9_parse_rwalk(rmsg, len, &tag_check, &nwqid, out->qids, op->walk_nwname);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // Per 9P2000.L: bind new_fid into the fid table at Rwalk time
        // (server-side WalkBindsWithCurrentGen — see
        // `stratum/docs/reference/20-9p.md` §"fid.tla composition"), and only
        // for a full walk: a shorter one bound nothing on the server, and its
        // caller, which asked for every name, reports the walk failed.
        bool exempt = op->slot_exempt;
        if (nwqid != op->walk_nwname) {
            out->nwqid = nwqid;
        } else if (slot_bind(s, tag) < 0) {
            // The bind goes into the slot send_walk reserved, so capacity
            // cannot refuse it; only an op holding no slot can, a LOCAL
            // condition -- the server's Rwalk is conformant. Surface it as a
            // per-op error (a synthetic Rlerror) so this op completes with -EIO
            // + the common tail clears the tag, WITHOUT the -1 that R3-F1's
            // mark_dead-on-drc<0 reads as a protocol violation (round-2 R-B-F1:
            // a local fid-table condition must NOT latch the shared root-FS
            // session dead).
            out->is_error = true;
            out->ecode    = T_E_IO;   // EIO (POSIX-aligned 9P2000.L wire errno)
        } else {
            out->nwqid         = nwqid;
            out->bound_new_fid = op->new_fid;
            out->bound_exempt  = exempt;
        }
    } else if (op->kind == P9_TWALKGETATTR) {
        u16 tag_check;
        u16 nwqid;
        const u8 *body = NULL;
        rc = p9_parse_rwalkgetattr(rmsg, len, &tag_check, &nwqid,
                                   out->qids, op->walk_nwname, &body);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // Bind new_fid ONLY on a FULL walk with a real destination -- the
        // correct partial-walk semantics (a partial Rwalkgetattr binds
        // nothing server-side; the NOFID query never names a destination).
        if (op->new_fid != P9_NOFID && nwqid == op->walk_nwname) {
            bool exempt = op->slot_exempt;
            if (slot_bind(s, tag) < 0) {
                // Same LOCAL-failure posture as the TWALK arm: a slotless
                // bind completes THIS op with -EIO; it must not latch the
                // shared session dead.
                out->is_error = true;
                out->ecode    = T_E_IO;
            } else {
                out->nwqid         = nwqid;
                out->wga_data      = body;
                out->bound_new_fid = op->new_fid;
                out->bound_exempt  = exempt;
            }
        } else {
            out->nwqid    = nwqid;
            out->wga_data = body;
        }
    } else if (op->kind == P9_TCLUNK) {
        u16 tag_check;
        rc = p9_parse_rclunk(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // Send-time already unbound; the slot it kept is released with the
        // tag below.
    } else if (op->kind == P9_TFLUSH) {
        // Rflush (#845): the server guarantees it will not answer the
        // abandoned oldtag, so this Rflush is the SOLE authority that frees it
        // (the I-10 reuse-race guard). Clear the reserved original; the common
        // tail clears this flush's own tag. The guard is maximal: `awaiting_flush`
        // is set only on a reserved NORMAL op (a flush entry never carries it),
        // so this can never clear an unrelated in-flight flush, and the bounds +
        // active checks reject a malformed flush_oldtag. The one residual is a
        // NON-CONFORMANT server that sends a DUPLICATE Rflush after this flush
        // tag was freed + reused for a new flush: the duplicate is
        // indistinguishable on the wire (9P carries no per-tag generation) and
        // would free the new flush's reserved oldtag. That is the generic
        // "server sends exactly one reply per tag" assumption the whole client
        // rests on -- a duplicate same-type reply mis-attributes for ANY op kind
        // -- so it adds no class of hazard beyond what already exists; it does
        // not arise with the v1.0 trusted servers (stratumd / kernel dev9p), and
        // closing it for an untrusted/remote 9P server needs wire-level tag
        // generations (a v1.x ABI lift, the same seam as the n_uname trust-stamp).
        u16 tag_check;
        rc = p9_parse_rflush(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        u16 oldtag = op->flush_oldtag;
        struct p9_outstanding *victim = entry(s, oldtag);
        if (victim && victim->active && victim->awaiting_flush) {
            clear_outstanding(s, oldtag);
        }
    } else if (op->kind == P9_TLOPEN) {
        u16 tag_check;
        struct p9_qid qid;
        u32 iounit;
        rc = p9_parse_rlopen(rmsg, len, &tag_check, &qid, &iounit);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // No fid table mutation: fid stays bound; server's view shifts
        // from "walked (closed)" to "opened-with-mode".
        out->open_qid    = qid;
        out->open_iounit = iounit;
    } else if (op->kind == P9_TLCREATE) {
        u16 tag_check;
        struct p9_qid qid;
        u32 iounit;
        rc = p9_parse_rlcreate(rmsg, len, &tag_check, &qid, &iounit);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // No fid table mutation: fid stays bound; server's view shifts
        // from "parent dir" to "newly opened file". The client-app caller
        // is responsible for understanding the semantic rebind.
        out->open_qid    = qid;
        out->open_iounit = iounit;
    } else if (op->kind == P9_TREAD) {
        u16 tag_check;
        u32 count;
        const u8 *data;
        // Use the session's negotiated_msize as the upper bound on the
        // server-supplied count (R111 doctrine). msize - 11 is the
        // theoretical max single-read count (msize - header - count
        // field), but the parser only needs to refuse oversize claims;
        // strict-equality below catches the rest.
        u32 data_cap = (s->negotiated_msize > P9_HDR_LEN + 4)
            ? (s->negotiated_msize - P9_HDR_LEN - 4)
            : 0;
        rc = p9_parse_rread(rmsg, len, &tag_check, &count, &data, data_cap);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        out->read_count = count;
        out->read_data  = data;
    } else if (op->kind == P9_TWRITE) {
        u16 tag_check;
        u32 count;
        rc = p9_parse_rwrite(rmsg, len, &tag_check, &count);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        out->write_count = count;
    } else if (op->kind == P9_TGETATTR) {
        u16 tag_check;
        rc = p9_parse_rgetattr(rmsg, len, &tag_check, &out->attr);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TSETATTR) {
        u16 tag_check;
        rc = p9_parse_rsetattr(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TREADDIR) {
        u16 tag_check;
        u32 count;
        const u8 *data;
        // Same R111 cap-derivation as Tread: max single-message readdir
        // count is negotiated_msize - 11 (header + count field).
        u32 data_cap = (s->negotiated_msize > P9_HDR_LEN + 4)
            ? (s->negotiated_msize - P9_HDR_LEN - 4)
            : 0;
        rc = p9_parse_rreaddir(rmsg, len, &tag_check, &count, &data, data_cap);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        out->readdir_count = count;
        out->readdir_data  = data;
    } else if (op->kind == P9_TSTATFS) {
        u16 tag_check;
        rc = p9_parse_rstatfs(rmsg, len, &tag_check, &out->statfs);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TFSYNC) {
        u16 tag_check;
        rc = p9_parse_rfsync(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TLOCK) {
        u16 tag_check;
        rc = p9_parse_rlock(rmsg, len, &tag_check, &out->lock_status);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TGETLOCK) {
        u16 tag_check;
        rc = p9_parse_rgetlock(rmsg, len, &tag_check, &out->getlock);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TSYMLINK) {
        u16 tag_check;
        struct p9_qid qid;
        rc = p9_parse_rsymlink(rmsg, len, &tag_check, &qid);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        out->created_qid = qid;
    } else if (op->kind == P9_TMKNOD) {
        u16 tag_check;
        struct p9_qid qid;
        rc = p9_parse_rmknod(rmsg, len, &tag_check, &qid);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        out->created_qid = qid;
    } else if (op->kind == P9_TMKDIR) {
        u16 tag_check;
        struct p9_qid qid;
        rc = p9_parse_rmkdir(rmsg, len, &tag_check, &qid);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        out->created_qid = qid;
    } else if (op->kind == P9_TRENAME) {
        u16 tag_check;
        rc = p9_parse_rrename(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TRENAMEAT) {
        u16 tag_check;
        rc = p9_parse_rrenameat(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TLINK) {
        u16 tag_check;
        rc = p9_parse_rlink(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TUNLINKAT) {
        u16 tag_check;
        rc = p9_parse_runlinkat(rmsg, len, &tag_check);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
    } else if (op->kind == P9_TREADLINK) {
        u16 tag_check;
        const u8 *target;
        u16 target_len;
        rc = p9_parse_rreadlink(rmsg, len, &tag_check, &target, &target_len);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        out->readlink_target     = target;
        out->readlink_target_len = target_len;
    } else if (op->kind == P9_TWEFT) {
        u16 tag_check;
        rc = p9_parse_rweft(rmsg, len, &tag_check, &out->weft_geom);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // No fid table mutation: the flow's data fid stays bound; Tweft
        // queries the per-flow ring's stable share_id + geometry.
    } else if (op->kind == P9_TWEFTIO) {
        u16 tag_check;
        rc = p9_parse_rweftio(rmsg, len, &tag_check, &out->weftio_count);
        if (rc < 0) return -1;
        if (tag_check != tag) return -1;
        // No fid table mutation: the flow's data fid stays bound; Tweftio
        // moves payload through the per-flow ring + returns the byte count.
    } else {
        // Unknown / unsupported kind.
        return -1;
    }

    // Echo back what we completed.
    out->kind    = op->kind;
    out->fid     = op->fid;
    out->new_fid = op->new_fid;
    out->op_id   = op->op_id;
    return 0;
}

int p9_session_dispatch_rmsg(struct p9_session *s,
                             const u8 *rmsg, size_t len,
                             struct p9_dispatch_result *out) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (!out) return -1;
    if (!rmsg) return -1;
    zero_result(out);

    u32 size; u8 type; u16 tag;
    int rc = p9_peek_header(rmsg, len, &size, &type, &tag);
    if (rc < 0) return -1;

    // Rversion is the only Rmsg that lives outside the tag table
    // bookkeeping (it uses NOTAG). Dispatch it specially.
    if (type == P9_RVERSION) {
        return dispatch_rversion(s, rmsg, len, out);
    }

    // For every other Rmsg, the tag must index a live outstanding entry.
    struct p9_outstanding *op = entry(s, tag);
    if (!op || !op->active) return -1;

    // A reply for a tag reserved by a pending Tflush (#845) is a LATE reply
    // for an abandoned op (its owner Proc died). Consume it WITHOUT freeing
    // the tag: per 9P, oldtag is reusable only after the Rflush, so freeing
    // here would let the tag be reused while a stray duplicate / twin reply
    // is still possible -> a future reply mis-attributed to the reused tag
    // (the I-10 violation the naive fix introduces). The flush's Rflush
    // (dispatched via its own tag, below) is the SOLE authority that frees an
    // awaiting_flush tag. The one fid mutation it makes is a walk's new fid,
    // which flush(5) says the client must honour (honour_late_walk).
    if (op->awaiting_flush) {
        // Absorb (do not complete): the tag stays reserved. Only the ownerless
        // demux path reaches an awaiting_flush tag here: an owner that still
        // waits on its flush has its reply applied by
        // p9_session_dispatch_flushed_rmsg instead. The ownerless caller reads
        // only out->bound_new_fid, which honour_late_walk sets when it binds.
        // A 0 return here means "ownerless late reply absorbed", NOT "op
        // completed"; no clear_outstanding.
        honour_late_walk(s, op, tag, type, rmsg, len, out);
        return 0;
    }

    if (apply_rmsg(s, op, tag, type, rmsg, len, out) < 0) return -1;
    clear_outstanding(s, tag);
    return 0;
}

int p9_session_dispatch_flushed_rmsg(struct p9_session *s,
                                     const u8 *rmsg, size_t len,
                                     struct p9_dispatch_result *out) {
    if (!s) return -1;
    if (s->magic != P9_SESSION_MAGIC) return -1;
    if (!out) return -1;
    if (!rmsg) return -1;
    zero_result(out);

    u32 size; u8 type; u16 tag;
    if (p9_peek_header(rmsg, len, &size, &type, &tag) < 0) return -1;
    struct p9_outstanding *op = entry(s, tag);
    if (!op || !op->active || !op->awaiting_flush) return -1;
    // No clear_outstanding: the tag stays reserved until the flush's Rflush
    // (the I-10 guard). The walk arms' slot_bind releases the slot, so a
    // duplicate reply reaching the ownerless arm above binds nothing. The op
    // has acted, so its fid is free for the owner's next op.
    int rc = apply_rmsg(s, op, tag, type, rmsg, len, out);
    op->owner_waits = false;
    op->mutates     = false;   // the owner has its answer and invalidates for itself
    return rc;
}

// =============================================================================
// Query helpers.
// =============================================================================

bool p9_session_is_open(const struct p9_session *s) {
    if (!s) return false;
    if (s->magic != P9_SESSION_MAGIC) return false;
    return s->state == P9_SESS_OPEN;
}

bool p9_session_fid_bound(const struct p9_session *s, u32 fid) {
    if (!s) return false;
    if (s->magic != P9_SESSION_MAGIC) return false;
    return fid_bound(s, fid);
}

size_t p9_session_inflight(const struct p9_session *s) {
    if (!s) return 0;
    if (s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_active;
}

// The client asks before a build, so a sync op waits for a tag (ARCH 21.11
// part 3) and the async clunk drains one instead of leaking its fid. The
// growth an alloc_tag here makes is the one the build's alloc_tag would make:
// the chunk stays, and the build under the same lock hold finds the tag.
bool p9_session_tag_room(struct p9_session *s, enum p9_grow how) {
    if (!s) return false;
    if (s->magic != P9_SESSION_MAGIC) return false;
    return op_room(s, how) && alloc_tag(s, false) >= 0;
}

bool p9_session_has_free_tag(struct p9_session *s) { return p9_session_tag_room(s, P9_GROW_RECLAIM); }

// share_room would say no, and yes if the table grew.
static bool share_wants(const struct p9_session *s, u32 held, u32 part, u32 most) {
    u32 tags = s->n_chunks * P9_TAG_CHUNK;
    return held < most && held >= tags / part && tags < s->tag_limit;
}

bool p9_session_wants_memory(const struct p9_session *s) {
    if (!s || s->magic != P9_SESSION_MAGIC) return false;
    return share_wants(s, s->n_active - s->n_flush, P9_OPS_PART, s->ops_max);
}

// What grow and fid_grow would allocate next, or NONE: at the cap, or in memory they have.
static enum p9_lack tag_piece(const struct p9_session *s) {
    u32 k = s->n_chunks;
    if (k >= P9_TAG_CHUNKS || k * P9_TAG_CHUNK >= s->tag_limit || k <= s->n_own) return P9_LACK_NONE;
    return s->tag_dir ? P9_LACK_TAGS : P9_LACK_TAG_DIR;
}
static enum p9_lack fid_piece(const struct p9_session *s) {
    u32 k = s->n_fid_chunks;
    if (k >= P9_FID_CHUNKS || k * P9_FID_CHUNK >= s->fid_alloc_limit) return P9_LACK_NONE;
    if (!s->fid_dir) return P9_LACK_FID_DIR;
    return (k - 1u) % FID_PAGE_CHUNKS ? P9_LACK_NONE : P9_LACK_FIDS;
}

static bool payer_limited(const struct p9_session *s) {
    return s && s->magic == P9_SESSION_MAGIC && s->pooled && account_limited(table_payer(s), CLASS_ALLOC);
}

static bool tags_wanted(const struct p9_session *s, bool async) {
    return p9_session_wants_memory(s) || (async && share_wants(s, s->n_async, P9_ASYNC_PART, s->async_max));
}

enum p9_lack p9_session_tag_lack(const struct p9_session *s, bool async) {
    return payer_limited(s) && tags_wanted(s, async) ? tag_piece(s) : P9_LACK_NONE;
}

enum p9_lack p9_session_fid_lack(const struct p9_session *s, bool exempt) {
    return payer_limited(s) && slot_room(s, exempt) == P9_SLOT_GROW ? fid_piece(s) : P9_LACK_NONE;
}

static size_t piece_bytes(enum p9_lack lack) {
    switch (lack) {
    case P9_LACK_TAG_DIR: return TAG_DIR_BYTES;
    case P9_LACK_TAGS:    return sizeof(struct p9_tag_chunk);
    case P9_LACK_FID_DIR: return FID_DIR_BYTES;
    case P9_LACK_FIDS:    return PAGE_SIZE;
    case P9_LACK_NONE:    break;
    }
    return 0;
}

void *p9_session_piece_alloc(const struct p9_session *s, enum p9_lack lack, enum p9_grow how) {
    size_t bytes = piece_bytes(lack);
    return bytes ? alloc_user_bytes_asking(table_payer(s), bytes, KP_ZERO, how == P9_GROW_EXEMPT) : NULL;
}

void p9_session_piece_free(enum p9_lack lack, void *piece) { free_user_bytes(piece, piece_bytes(lack)); }

bool p9_session_give(struct p9_session *s, enum p9_lack lack, void *piece) {
    if (!s || s->magic != P9_SESSION_MAGIC || !s->pooled || !piece) return false;
    if (lack == P9_LACK_NONE || (lack != tag_piece(s) && lack != fid_piece(s))) return false;
    // A chunk of tags is followed by one of the same kind, so whether it is late is for the shares to say.
    if (lack == P9_LACK_TAGS && !tags_wanted(s, true)) return false;
    switch (lack) {
    case P9_LACK_TAG_DIR: s->tag_dir = piece; break;
    case P9_LACK_TAGS:    s->tag_dir[s->n_chunks++] = piece; break;
    case P9_LACK_FID_DIR: s->fid_dir = piece; break;
    case P9_LACK_FIDS:    s->fid_dir[s->n_fid_chunks++] = piece; break;
    case P9_LACK_NONE:    break;
    }
    return true;
}

// The client asks before a walk that names a new fid, so the walk reads while a
// reply is owed, parks while every request it may wait for is still off the
// wire, and fails ENFILE when nothing it may wait for holds a slot (ARCH
// 21.12). A foreign or destroyed session (bad magic) reads FULL; the client
// checks c->dead first.
enum p9_slot_room p9_session_slot_room(const struct p9_session *s, bool exempt) {
    if (!s || s->magic != P9_SESSION_MAGIC) return P9_SLOT_FULL;
    return slot_room(s, exempt);
}

// Growth comes before any wait (part 3): memory is cheaper than a reply. A
// chunk not had is a wait while a reply is owed -- a reply frees or binds a
// slot with no memory -- and ENOMEM with none, never ENFILE, which would say
// the table is at its cap.
enum p9_slot_room p9_session_fid_room(struct p9_session *s, bool exempt) {
    if (!s || s->magic != P9_SESSION_MAGIC) return P9_SLOT_FULL;
    enum p9_slot_room r = slot_room(s, exempt);
    if (r != P9_SLOT_GROW) return r;
    if (fid_grow(s, exempt ? P9_GROW_EXEMPT : P9_GROW_RECLAIM) == 0) return P9_SLOT_FREE;
    r = slot_wait(s, s->n_reserved_slots, s->n_queued_fids);
    return r == P9_SLOT_FULL ? P9_SLOT_NOMEM : r;
}

// One call per push records both: the frame may now be answered, and a slot it
// holds is owed that answer.
bool p9_session_mark_sent(struct p9_session *s, u16 tag) {
    if (!s || s->magic != P9_SESSION_MAGIC) return false;
    struct p9_outstanding *e = entry(s, tag);
    if (!e || !e->active) return false;
    e->sent = true;
    if (!e->holds_slot || !e->slot_unsent) return false;
    e->slot_unsent = false;
    s->n_unsent_slots--;
    return true;
}

int p9_session_reserve_tags(struct p9_session *s, u32 tags) {
    if (!s || s->magic != P9_SESSION_MAGIC || !tags || tags > P9_TAG_LIMIT) return -1;
    while (s->n_chunks * P9_TAG_CHUNK < tags)
        if (grow(s, P9_GROW_RECLAIM) < 0) return -1;
    // The last chunk holds 0xFFFF, NOTAG, which names no request: the table
    // stops below it, as an unreserved one does.
    u32 end = s->n_chunks * P9_TAG_CHUNK;
    s->tag_limit = end < P9_TAG_LIMIT ? end : P9_TAG_LIMIT;
    return 0;
}

int p9_session_reserve_fids(struct p9_session *s, u32 fids) {
    if (!s || s->magic != P9_SESSION_MAGIC || !fids || fids > P9_SESSION_FIDS_MAX)
        return -1;
    while (s->n_fid_chunks * P9_FID_CHUNK < fids)
        if (fid_grow(s, P9_GROW_RECLAIM) < 0) return -1;
    s->fid_alloc_limit = s->n_fid_chunks * P9_FID_CHUNK;
    return 0;
}

bool p9_session_has_flush_tag(struct p9_session *s) {
    if (!s) return false;
    if (s->magic != P9_SESSION_MAGIC) return false;
    return alloc_tag(s, true) >= 0;
}

bool p9_session_async_room(struct p9_session *s, enum p9_grow how) {
    if (!s) return false;
    if (s->magic != P9_SESSION_MAGIC) return false;
    return share_room(s, s->n_async, P9_ASYNC_PART, s->async_max, how);
}

struct p9_outstanding *p9_session_entry(struct p9_session *s, u32 tag) {
    if (!s) return NULL;
    if (s->magic != P9_SESSION_MAGIC) return NULL;
    return entry(s, tag);
}

struct p9_outstanding *p9_session_next_active(struct p9_session *s, u32 *tag) {
    if (!s || !tag) return NULL;
    if (s->magic != P9_SESSION_MAGIC) return NULL;
    return next_active(s, tag);
}

void *p9_session_owner(struct p9_session *s, u32 tag) {
    struct p9_outstanding *e = p9_session_entry(s, tag);
    return (e && e->active) ? e->owner : NULL;
}

bool p9_session_set_owner(struct p9_session *s, u32 tag, void *owner) {
    struct p9_outstanding *e = p9_session_entry(s, tag);
    if (!e || !e->active) return false;
    struct p9_tag_chunk *ch = chunk(s, tag / P9_TAG_CHUNK);
    if (sync_owned(e)) ch->n_sync--;
    e->owner = owner;
    if (sync_owned(e)) ch->n_sync++;
    return true;
}

struct p9_outstanding *p9_session_next_sync_owned(struct p9_session *s, u32 *tag) {
    if (!s || s->magic != P9_SESSION_MAGIC) return NULL;
    for (u32 k = *tag / P9_TAG_CHUNK; k < s->n_chunks; k++) {
        struct p9_tag_chunk *ch = chunk(s, k);
        u32 i = (k == *tag / P9_TAG_CHUNK) ? *tag % P9_TAG_CHUNK : 0;
        if (ch->n_sync == 0) continue;
        for (; i < P9_TAG_CHUNK; i++) {
            if (!ch->e[i].active || !sync_owned(&ch->e[i])) continue;
            *tag = k * P9_TAG_CHUNK + i;
            return &ch->e[i];
        }
    }
    return NULL;
}

void p9_session_mark_async(struct p9_session *s, u16 tag, bool parks) {
    struct p9_outstanding *e = p9_session_entry(s, tag);
    if (!e || !e->active || e->async || e->kind == P9_TFLUSH) return;
    if (sync_owned(e)) chunk(s, tag / P9_TAG_CHUNK)->n_sync--;
    e->async = true;
    e->parks = parks;
    if (parks) s->n_async++;
}

u64 p9_session_park_events(const struct p9_session *s) {
    if (!s || s->magic != P9_SESSION_MAGIC) return 0;
    return s->park_events;
}

bool p9_session_at_reserve(const struct p9_session *s, bool exempt) {
    if (!s || s->magic != P9_SESSION_MAGIC || exempt) return false;
    return slots_used(s) >= P9_SESSION_FIDS_MAX - P9_FID_RESERVE;
}

#ifdef KERNEL_TESTS
size_t p9_session_n_bound_fids(const struct p9_session *s) {
    if (!s) return 0;
    if (s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_bound_fids;
}

size_t p9_session_n_parked_fids(const struct p9_session *s) {
    if (!s || s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_parked_fids;
}

size_t p9_session_n_queued_fids(const struct p9_session *s, bool nonexempt) {
    if (!s || s->magic != P9_SESSION_MAGIC) return 0;
    return nonexempt ? s->n_queued_nonexempt : s->n_queued_fids;
}

size_t p9_session_n_reserved_slots(const struct p9_session *s) {
    if (!s) return 0;
    if (s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_reserved_slots;
}

size_t p9_session_n_unsent_slots(const struct p9_session *s) {
    if (!s) return 0;
    if (s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_unsent_slots;
}

size_t p9_session_n_reserved_nonexempt(const struct p9_session *s) {
    if (!s) return 0;
    if (s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_reserved_nonexempt;
}

size_t p9_session_n_held_slots(const struct p9_session *s) {
    if (!s || s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_held_slots;
}

u32 p9_session_fid_slots(const struct p9_session *s) {
    if (!s) return 0;
    if (s->magic != P9_SESSION_MAGIC) return 0;
    return s->n_fid_chunks * P9_FID_CHUNK;
}

size_t p9_session_fill_fids_for_test(struct p9_session *s, size_t used) {
    if (!s || s->magic != P9_SESSION_MAGIC) return 0;
    while (slots_used(s) < used) {
        u32 f = fid_lowest_free(s);
        if (f == P9_NOFID) {
            if (fid_grow(s, P9_GROW_RECLAIM) < 0) break;
            continue;
        }
        fid_set(s, f, P9_FID_BOUND);
        s->n_bound_fids++;
    }
    return slots_used(s);
}

int p9_session_free_fid_for_test(struct p9_session *s, u32 fid) {
    if (!s || s->magic != P9_SESSION_MAGIC) return -1;
    if (fid == s->root_fid || !fid_bound(s, fid)) return -1;
    fid_charge_drop(s, fid);
    bool ne;
    (void)fid_handover_clear(s, fid, &ne);
    fid_set(s, fid, P9_FID_FREE);
    s->n_bound_fids--;
    return 0;
}

void *p9_session_fid_payer_for_test(const struct p9_session *s, u32 fid, bool *share) {
    *share = false;
    if (!s || s->magic != P9_SESSION_MAGIC || fid / P9_FID_CHUNK >= s->n_fid_chunks) return NULL;
    const struct p9_fid_chunk *ch = fid_chunk_c(s, fid / P9_FID_CHUNK);
    u32 i = fid % P9_FID_CHUNK;
    *share = (ch->share >> i) & 1u;
    return ch->payer[i];
}
#endif // KERNEL_TESTS

// Weft -- the per-flow capability network dataplane descriptor ring (Weft-3).
//
// The Weft-3 substrate: the kernel snapshot-and-bounds-validate CONSUMER of the
// guest-produced split-ring (the spec's Consume action; specs/weft.tla). The
// guest posts {addr,len} descriptors into the shared ring; the kernel drains
// them, copying each to kernel memory and validating its bounds against the
// registered payload region, and acts only on that snapshot -- never re-reading
// the shared slot (the Loom I-30 ring TOCTOU lifted to the Weft descriptor;
// weft.tla DescPinnedToSnapshot + ActedDescValidated).
//
// The geometry (ring_entries / *_off / payload_size) lives in the kernel-private
// struct weft_ring_view, NOT read from the guest-mutable shared header on the
// hot path (the loom.c l->sq_entries precedent -- a guest scribble of the header
// mirror cannot move the kernel's geometry). The split-ring is single-writer per
// region: the guest owns prod_tail + the descriptor slots, the kernel owns
// cons_head, so no shared word has two concurrent writers (weft.tla leg (5)).
//
// See kernel/include/thylacine/weft.h + NET-THROUGHPUT.md section 5. The live
// guest<->netd wiring (under a 9P Tread/Twrite) + the EL0 share delivery is
// Weft-6 (SYS_WEFT_SHARE/MAP, keyed on the /net data fid).

#include <thylacine/visibility.h>
#include <thylacine/weft.h>
#include <thylacine/addrspace.h>    // the reaper pins and locks the target's address space
#include <thylacine/thread.h>       // current_thread: the test window's owner
#include <thylacine/9p_attach.h>    // G-3: p9_attached_is_open (the reaper's liveness test)
#include <thylacine/9p_client.h>    // G-3: p9_client_is_open (the test-path liveness source)
#include <thylacine/burrow.h>
#include <thylacine/dma_handle.h>   // G-2: the kernel-minted KObj_DMA weave bit
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>       // G-3: the reaper kthread's park/tick
#include <thylacine/sched.h>        // SCHED_LOOP_STRIDE
#include <thylacine/seat.h>         // proc_seat_relayed_stripes (the claim)
#include <thylacine/spinlock.h>
#include "../arch/arm64/timer.h"    // G-3: timer_now_ns for the grace clock
#include <thylacine/vma.h>          // G-2: vma_lookup for the clunk-unmap F1 guard

#include "../mm/slub.h"

// A descriptor is valid iff: its reserved flags are clear (fail-closed
// forward-compat), its length is non-zero, and [addr, addr+len) lies within the
// payload region. The addr+len sum is computed in u64 so a hostile u32 pair
// cannot wrap back in-bounds (weft.tla ActedDescValidated).
static bool weft_desc_valid(const struct weft_desc *d, u32 payload_size) {
    if (d->flags != 0u) return false;
    if (d->len == 0u) return false;
    if ((u64)d->addr + (u64)d->len > (u64)payload_size) return false;
    return true;
}

bool weft_should_ring(u32 len) {
    return len >= WEFT_HYBRID_THRESHOLD;
}

VISIBLE_IF_KERNEL_TESTS
int weft_ring_layout(u8 *base, size_t size, u32 ring_entries,
                     struct weft_ring_view *rv) {
    if (!base || !rv) return -1;
    if (ring_entries == 0u || (ring_entries & (ring_entries - 1u)) != 0u)
        return -1;                                      // must be a power of two
    if (ring_entries > WEFT_MAX_ENTRIES) return -1;

    // [ring_hdr][ready_hdr][desc[ring_entries]][payload]. The readiness header
    // (two cache lines, single-writer-per-word) sits in the fixed control region
    // between the ring header and the descriptor array.
    u64 ready_off   = sizeof(struct weft_ring_hdr);
    u64 desc_off    = ready_off + sizeof(struct weft_ready_hdr);
    u64 desc_bytes  = (u64)ring_entries * sizeof(struct weft_desc);
    u64 payload_off = desc_off + desc_bytes;
    payload_off = (payload_off + 15u) & ~(u64)15u;      // 16-align the payload region

    if (payload_off >= (u64)size) return -1;            // no room for a payload region
    u64 payload_size = (u64)size - payload_off;
    if (payload_size > 0xFFFFFFFFull) return -1;        // u32 descriptor addr/len domain

    rv->base         = base;
    rv->size         = size;
    rv->ring_entries = ring_entries;
    rv->desc_off     = (u32)desc_off;
    rv->payload_off  = (u32)payload_off;
    rv->payload_size = (u32)payload_size;
    rv->ready_off    = (u32)ready_off;
    rv->cons_head    = 0u;
    return 0;
}

#ifdef KERNEL_TESTS
void weft_ring_init_hdr(const struct weft_ring_view *rv) {
    struct weft_ring_hdr *h = (struct weft_ring_hdr *)rv->base;
    h->magic        = WEFT_MAGIC;
    h->ring_entries = rv->ring_entries;
    h->desc_off     = rv->desc_off;
    h->payload_off  = rv->payload_off;
    h->payload_size = rv->payload_size;
    h->prod_tail    = 0u;
    h->cons_head    = 0u;
    h->dropped      = 0u;
    h->ready_off    = rv->ready_off;
    for (int i = 0; i < 7; i++) h->_pad[i] = 0u;
}

int weft_ring_drain(struct weft_ring_view *rv, struct weft_desc *out, int max) {
    if (!rv || !out || max <= 0) return 0;

    struct weft_ring_hdr *h = (struct weft_ring_hdr *)rv->base;
    struct weft_desc *darr  = (struct weft_desc *)(rv->base + rv->desc_off);

    // Acquire-load the guest's producer tail: it pairs with the guest's
    // release-store of prod_tail (made after the guest finishes writing the
    // descriptor slot), so any slot < tail is fully published -- the kernel
    // never reads a half-written descriptor. (A guest mutation AFTER the post
    // is the TOCTOU the snapshot below defends, not this pairing.)
    u32 tail = __atomic_load_n(&h->prod_tail, __ATOMIC_ACQUIRE);

    int n = 0;
    u32 dropped = 0u;
    // `n < max` bounds the per-call work (out[] is kernel memory sized `max`). A
    // sane producer never advances prod_tail more than ring_entries past
    // cons_head (the ring-full back-pressure); a hostile over-advance only
    // wastes drained slots the bounds gate then rejects -- never an overrun.
    while (rv->cons_head != tail && n < max) {
        u32 pos = rv->cons_head & (rv->ring_entries - 1u);
        struct weft_desc kd = darr[pos];     // COPY to kernel memory -- the snapshot (TOCTOU)
        rv->cons_head++;
        if (weft_desc_valid(&kd, rv->payload_size))
            out[n++] = kd;                   // act only on the validated snapshot
        else
            dropped++;                       // reject out-of-bounds / malformed
    }

    if (dropped)
        __atomic_store_n(&h->dropped, h->dropped + dropped, __ATOMIC_RELAXED);
    // Publish the consumed head: release-store so the guest sees the freed slots
    // only after the kernel has finished reading them.
    __atomic_store_n(&h->cons_head, rv->cons_head, __ATOMIC_RELEASE);
    return n;
}
#endif // KERNEL_TESTS

// =============================================================================
// Readiness ring (Weft-4) -- the netd<->guest single-cache-line poke. The
// no-lost-wake is the store-buffer register-then-observe (specs/weft_readiness
// .tla; I-9): the consumer publishes its park-intent (wait_active) then re-reads
// ready_seq; the producer bumps ready_seq then reads wait_active. Each side does
// a seq-cst store THEN a seq-cst load on opposite words -- the StoreLoad barrier
// the SB litmus needs (the Linux set_current_state()+smp_mb() before a cond
// re-check) -- so in the global seq-cst order at least one side sees the other's
// write, and a readiness edge in the park window is never lost. Single-writer-
// per-word: the producer owns ready_seq/ready_mask, the consumer owns wait_seq/
// wait_active; neither writes the other's words (the producer's wake is a Rendez
// wakeup, wired at Weft-6, not a write of wait_active).
// =============================================================================

#ifdef KERNEL_TESTS
static struct weft_ready_hdr *weft_ready_of(struct weft_ring_view *rv) {
    return (struct weft_ready_hdr *)(rv->base + rv->ready_off);
}

void weft_ready_init_hdr(const struct weft_ring_view *rv) {
    struct weft_ready_hdr *rh = (struct weft_ready_hdr *)(rv->base + rv->ready_off);
    rh->ready_seq   = 0u;
    rh->ready_mask  = 0u;
    rh->wait_seq    = 0u;
    rh->wait_active = 0u;
    for (int i = 0; i < 14; i++) { rh->_ppad[i] = 0u; rh->_cpad[i] = 0u; }
}

bool weft_ready_signal(struct weft_ring_view *rv, u32 mask) {
    struct weft_ready_hdr *rh = weft_ready_of(rv);
    // Publish the readiness mask (relaxed -- ordered by the seq bump below), then
    // bump the edge counter with a seq-cst RMW. The seq-cst bump release-publishes
    // the mask to a concurrent acquire-observer AND is the StoreLoad barrier
    // before the wait_active load: it cannot float after the load, so a consumer
    // that armed concurrently is never missed (weft_readiness.tla ProducerEdge).
    __atomic_store_n(&rh->ready_mask, mask, __ATOMIC_RELAXED);
    u32 seq = __atomic_add_fetch(&rh->ready_seq, 1u, __ATOMIC_SEQ_CST);

    // Decide whether a parked consumer must be woken. Read the consumer-owned
    // park-intent (seq-cst, ordered AFTER the bump). A consumer armed at a seq
    // this edge passed (wseq != the new seq) is parked and must be woken; a
    // running consumer (wait_active == 0) needs no wakeup. We NEVER write the
    // wait_* words -- they are the consumer's (single-writer-per-word).
    bool armed = __atomic_load_n(&rh->wait_active, __ATOMIC_SEQ_CST) != 0u;
    u32  wseq  = __atomic_load_n(&rh->wait_seq, __ATOMIC_RELAXED);
    return armed && wseq != seq;
}

u32 weft_ready_observe(struct weft_ring_view *rv, u32 *mask_out) {
    struct weft_ready_hdr *rh = weft_ready_of(rv);
    // Acquire-load the edge counter: pairs with the producer's seq-cst bump
    // (which release-published the mask), so a new seq implies its mask is
    // visible. The caller compares the returned seq to its private last-seen.
    u32 seq = __atomic_load_n(&rh->ready_seq, __ATOMIC_ACQUIRE);
    if (mask_out) *mask_out = __atomic_load_n(&rh->ready_mask, __ATOMIC_RELAXED);
    return seq;
}

bool weft_ready_arm_park(struct weft_ring_view *rv, u32 last_seen) {
    struct weft_ready_hdr *rh = weft_ready_of(rv);
    // REGISTER: publish the park-intent. wait_seq first (relaxed -- ordered by the
    // seq-cst wait_active store), then wait_active seq-cst. We own these words.
    __atomic_store_n(&rh->wait_seq, last_seen, __ATOMIC_RELAXED);
    __atomic_store_n(&rh->wait_active, 1u, __ATOMIC_SEQ_CST);

    // OBSERVE: re-read the edge counter (seq-cst, the StoreLoad barrier after the
    // register). If it advanced, a producer edge raced our park -- un-arm and tell
    // the caller NOT to park (re-process). Else it is safe to park: a future edge
    // finds us armed and wakes us. Paired with weft_ready_signal's seq-cst
    // store+load, no edge in the window is lost (weft_readiness.tla ConsumerPark).
    u32 seq = __atomic_load_n(&rh->ready_seq, __ATOMIC_SEQ_CST);
    if (seq != last_seen) {
        __atomic_store_n(&rh->wait_active, 0u, __ATOMIC_SEQ_CST);   // un-arm
        return false;                                              // don't park, re-process
    }
    return true;                                                   // safe to park
}

void weft_ready_unpark(struct weft_ring_view *rv) {
    struct weft_ready_hdr *rh = weft_ready_of(rv);
    __atomic_store_n(&rh->wait_active, 0u, __ATOMIC_SEQ_CST);
}
#endif // KERNEL_TESTS

// =============================================================================
// F_NOTIF zero-copy-send completion contract (Weft-5). The kernel-private
// multi-holder tracker for one in-flight ZC send. The whole point is the
// notification-terminal pin release: the I-30 buffer pin is held while ANY of
// {netd stack, NIC DMA, peer ACK} still references the page, and released ONLY
// once the LAST clears -- the io_uring F_NOTIF two-CQE contract. Releasing at
// op-terminal (netd done) reuses a page the NIC may still DMA / TCP may still
// retransmit = the ubuf_info UAF (weft.tla PinHeldWhileInFlight + NoInFlightReuse;
// the ReleasePremature buggy cfg is the counterexample).
//
// The holder bitmask is the COMPLETE state -- in flight iff holders != 0 -- so no
// `armed`/`terminated` flag is needed: a clear of an already-clear holder (a stray
// or duplicate completion event, or any event after the terminal) finds the bit
// 0, no-ops, and returns HELD, so WEFT_NOTIF_RELEASE is emitted EXACTLY ONCE (on
// the nonzero->zero transition). A caller that releases the pin only on RELEASE
// therefore cannot drop it early -- ReleasePremature is unreachable through the
// API. These run on the kernel's per-op completion state under the engine's lock
// (the loom_async_op the live tracker rides at Weft-6); no shared memory.
// =============================================================================

#ifdef KERNEL_TESTS
void weft_notif_arm(struct weft_notif *n, u32 holders) {
    // Mask to the valid holder domain (a degenerate over-wide/empty argument
    // cannot manufacture a phantom holder; an empty result is a no-op send,
    // not-in-flight). weft.tla NetdAct sets holders = Holders.
    n->holders      = holders & WEFT_HOLDERS_ALL;
    n->result_flags = 0u;        // zero-copied: in flight until the notification
}

void weft_notif_arm_copied(struct weft_notif *n) {
    n->holders      = 0u;        // copied -> no in-flight window; reusable at once
    n->result_flags = WEFT_NOTIF_COPIED;
}

enum weft_notif_phase weft_notif_clear(struct weft_notif *n, u32 holder) {
    // A clear of a holder that is not currently pending (a stray/duplicate/late
    // completion, an event for a never-armed holder, or anything after the
    // terminal) is a no-op: the page is not freed twice, and RELEASE is never
    // emitted a second time. weft.tla HolderRelease requires h \in holders[b].
    if ((n->holders & holder) == 0u)
        return WEFT_NOTIF_HELD;

    n->holders &= ~holder;
    // RELEASE iff this clear emptied the set -- the notification-terminal. The
    // pin drops here (weft.tla ReleaseClean), never with a holder still pending.
    return (n->holders == 0u) ? WEFT_NOTIF_RELEASE : WEFT_NOTIF_HELD;
}

bool weft_notif_inflight(const struct weft_notif *n) {
    return n->holders != 0u;
}

u32 weft_notif_result_flags(const struct weft_notif *n) {
    return n->result_flags;
}
#endif // KERNEL_TESTS

// =============================================================================
// share_id registry (Weft-6a-2) -- the netd<->kernel join key for the per-flow
// ring (NET-THROUGHPUT.md section 6; weft.h). A small fixed table: an entry
// normally lives only for the Tweft round-trip window (SYS_WEFT_SHARE mints it,
// the kernel's SYS_WEFT_MAP claims it in the SAME call), so occupancy is ~0.
//
// The lifetime authority is the I-30 REGISTRATION PIN (a burrow_ref). It is
// taken at register, TRANSFERRED to the claimer (or to owner-death GC), and
// dropped exactly once -- so a ring Burrow that a netd shared but the kernel
// never claimed cannot leak (weft.tla ShareBoundedByFlow). g_weft_lock is a
// pure LEAF: every burrow_ref / burrow_unref runs OUTSIDE it (those take the
// per-Burrow v->lock + may free, which takes the buddy lock), so the registry
// lock never nests another lock and cannot deadlock.
// =============================================================================

struct weft_share {
    u64            share_id;   // 0 == free slot
    struct Burrow *burrow;     // registration pin held (burrow_ref)
    struct Proc   *owner;      // the registering netd Proc (owner-death GC key)
};

static struct weft_share g_weft_shares[WEFT_MAX_SHARES];
static u64               g_weft_next_id = 1;   // monotonic; never mints 0
static spin_lock_t       g_weft_lock = SPIN_LOCK_INIT;   // leaf; process context only

u64 weft_share_register(struct Proc *owner, struct Burrow *v) {
    if (!owner || !v) return 0u;
    if (!retain(burrow_retainee(v), owner->account)) return 0u;

    // Take the registration pin BEFORE publishing the entry, so the slot never
    // names a Burrow it does not hold alive (and so burrow_ref stays OUTSIDE
    // g_weft_lock -- the leaf discipline). On a full table the pin is dropped.
    burrow_ref(v);

    spin_lock(&g_weft_lock);
    int slot = -1;
    for (u32 i = 0; i < WEFT_MAX_SHARES; i++) {
        if (g_weft_shares[i].share_id == 0u) { slot = (int)i; break; }
    }
    if (slot < 0) {
        spin_unlock(&g_weft_lock);
        struct retain_claim own = retain_name(burrow_retainee(v), owner->account);
        burrow_unref(v);                 // table full: drop the pin we took
        retain_settle(&own);
        return 0u;
    }
    u64 id = g_weft_next_id++;
    if (g_weft_next_id == 0u) g_weft_next_id = 1u;   // never reuse 0 across the u64 wrap
    g_weft_shares[slot].share_id = id;
    g_weft_shares[slot].burrow   = v;
    g_weft_shares[slot].owner    = owner;
    spin_unlock(&g_weft_lock);
    return id;
}

struct Burrow *weft_share_claim_from(u64 share_id, u64 owner_stripes,
                                     struct retain_claim *sharer) {
    struct retain_claim own = { 0 };
    if (sharer) *sharer = own;
    // 0 is never a valid id, nor the tag of a live Proc.
    if (share_id == 0u || owner_stripes == 0u) return NULL;

    spin_lock(&g_weft_lock);
    for (u32 i = 0; i < WEFT_MAX_SHARES; i++) {
        if (g_weft_shares[i].share_id == share_id) {
            if (proc_stripes(g_weft_shares[i].owner) != owner_stripes) {
                spin_unlock(&g_weft_lock);
                return NULL;
            }
            struct Burrow *v = g_weft_shares[i].burrow;
            // Named here because the owner may be gone once the lock is dropped; its
            // account is not, while the claim stands.
            own = retain_name(burrow_retainee(v), g_weft_shares[i].owner->account);
            // Consume-exactly-once: free the slot. The registration pin is now
            // OWNED by the caller (transferred out of the registry) -- no extra
            // ref/unref. A replay of this id finds nothing -> NULL.
            g_weft_shares[i].share_id = 0u;
            g_weft_shares[i].burrow   = NULL;
            g_weft_shares[i].owner    = NULL;
            spin_unlock(&g_weft_lock);
            if (sharer) *sharer = own;
            else        retain_settle(&own);
            return v;
        }
    }
    spin_unlock(&g_weft_lock);
    return NULL;
}

struct Burrow *weft_share_claim_offered(u64 share_id, u64 server_stripes,
                                        struct retain_claim *sharer) {
    struct Burrow *v = weft_share_claim_from(share_id, server_stripes, sharer);
    return v ? v : weft_share_claim_from(share_id, proc_seat_relayed_stripes(server_stripes),
                                         sharer);
}

void weft_share_give_back(u64 share_id, u64 server_stripes) {
    struct retain_claim sharer;
    struct Burrow *v = weft_share_claim_offered(share_id, server_stripes, &sharer);
    if (!v) return;
    weft_pin_drop(v);
    retain_settle(&sharer);
}

void weft_pin_drop(struct Burrow *v) {
    struct burrow_charge paid;
    (void)burrow_unref_charged(v, &paid);
    if (paid.pages) proc_page_refund_space(paid.as_id, paid.pages);
}

void weft_sharer_settle(struct Burrow *v) {
    struct burrow_charge paid;
    burrow_shared_charged(v, &paid);
    if (paid.pages) proc_page_refund_space(paid.as_id, paid.pages);
}

// Drops a pin that `owner`'s registration held and gives its account the claim back.
static void share_let_go(struct Proc *owner, struct Burrow *v) {
    struct retain_claim own = retain_name(burrow_retainee(v), owner->account);
    weft_pin_drop(v);                    // the space that paid may be one the owner has left
    retain_settle(&own);
}

int weft_share_unregister(struct Proc *owner, u64 share_id) {
    if (!owner || share_id == 0u) return -1;

    // Find-and-remove under the leaf lock; drop the pin OUTSIDE it (the
    // release_owner discipline -- burrow_unref takes v->lock + may free, which
    // takes the buddy lock, never under the registry leaf). The owner gate:
    // only the registrant may disarm its own share -- a stranger's guess of a
    // live id (they count up from 1) cannot yank
    // another server's in-flight grant.
    struct Burrow *victim = NULL;
    spin_lock(&g_weft_lock);
    for (u32 i = 0; i < WEFT_MAX_SHARES; i++) {
        if (g_weft_shares[i].share_id == share_id &&
            g_weft_shares[i].owner == owner) {
            victim = g_weft_shares[i].burrow;
            g_weft_shares[i].share_id = 0u;
            g_weft_shares[i].burrow   = NULL;
            g_weft_shares[i].owner    = NULL;
            break;
        }
    }
    spin_unlock(&g_weft_lock);
    if (!victim) return -1;    // already claimed / GC'd / forged / not yours
    // #131: the registration pin is the LAST claim the sharer can hold on a
    // never-claimed region (it shared, then detached its own mapping, and the
    // pin is what kept the pages alive). If dropping it frees them, this is
    // where the sharer's I-32 charge is settled -- nothing downstream can do
    // it, because there IS no downstream. If it does not free, the sharer still
    // maps the region and its own detach will settle instead (that detach sees
    // freed == true once this pin is gone), so the record is left in place for it.
    // Removal-before-free (R2-F5) is unchanged: the entry is already unlinked.
    // AS-R9: the drop decides and settles under one hold of the Burrow's lock,
    // so a concurrent final drop by the sharer's own detach cannot strand the
    // record or leave this path writing through freed storage.
    share_let_go(owner, victim);
    return 0;
}

// A ring's geometry over `size` bytes of `v`. An ANON Burrow's pages are physically contiguous
// (alloc_pages), so the ring is one direct-map span; a lazy one has no pages and is no ring.
static int weft_ring_view_of(const struct Burrow *v, size_t size, u32 ring_entries,
                             struct weft_ring_view *rv) {
    if (!v->pages) return -1;
    return weft_ring_layout((u8 *)pa_to_kva(page_to_pa(v->pages)), size, ring_entries, rv);
}

int weft_claimed_kind(const struct Burrow *v, u32 ring_entries) {
    if (!v) return -1;
    // The kernel-minted Burrow type is the single source of truth; the
    // server's declared geometry must AGREE with it, else fail closed. Types +
    // the subtype bits are create-immutable -- lock-free reads are coherent.
    // Both map-only kinds (weave / gpu_bo) demand entries == 0: neither has a
    // descriptor ring, and a declared geometry over one is a contradiction.
    if (v->type == BURROW_TYPE_ANON) {
        struct weft_ring_view rv;
        return weft_ring_view_of(v, v->size, ring_entries, &rv) == 0 ? WEFT_BIND_RING : -1;
    }
    if (v->type == BURROW_TYPE_DMA && v->kobj_dma != NULL && v->kobj_dma->weave)
        return (ring_entries == 0u) ? WEFT_BIND_WEAVE : -1;
    if (v->type == BURROW_TYPE_DMA && v->kobj_dma != NULL && v->kobj_dma->gpu_bo)
        return (ring_entries == 0u) ? WEFT_BIND_GPU_BO : -1;
    // V-2: a Venus host-visible BAR subrange. Map-only like weave/gpu_bo (no
    // ring view); entries == 0 is the whole-region contract. kobj_pci non-NULL
    // is the type's liveness witness (create-immutable, coherent lock-free).
    if (v->type == BURROW_TYPE_HOSTMEM && v->kobj_pci != NULL)
        return (ring_entries == 0u) ? WEFT_BIND_HOSTMEM : -1;
    // Anything else in the registry would be a register-gate breach; the
    // claim-side re-check keeps it unmappable regardless (defense-in-depth).
    return -1;
}

void weft_share_release_owner(struct Proc *owner) {
    if (!owner) return;

    // Snapshot the orphaned Burrows under the lock, then drop the pins OUTSIDE
    // it (burrow_unref takes v->lock + may free via burrow_free_internal, which
    // takes the buddy lock -- never under the registry leaf).
    struct Burrow *orphans[WEFT_MAX_SHARES];
    u32 n = 0;
    spin_lock(&g_weft_lock);
    for (u32 i = 0; i < WEFT_MAX_SHARES; i++) {
        if (g_weft_shares[i].share_id != 0u && g_weft_shares[i].owner == owner) {
            orphans[n++] = g_weft_shares[i].burrow;
            g_weft_shares[i].share_id = 0u;
            g_weft_shares[i].burrow   = NULL;
            g_weft_shares[i].owner    = NULL;
        }
    }
    spin_unlock(&g_weft_lock);
    // #131: settle the sharer's charge on the same terms as the explicit
    // unregister above. Moot for the counter itself -- this Proc is being torn
    // down -- but it keeps "page_count == the sum of the regions this Proc is
    // still charged for" true on every path, which is what makes the accounting
    // auditable at an arbitrary instant rather than only at quiescence (the
    // same reason vma_drain uncharges the shared-in axis for a dying Proc).
    for (u32 i = 0; i < n; i++) share_let_go(owner, orphans[i]);
}

struct weft_binding *weft_binding_alloc(struct Burrow *burrow, u64 guest_va,
                                        u32 ring_size, u32 ring_entries,
                                        u32 map_pid) {
    if (!burrow || burrow->type != BURROW_TYPE_ANON) return NULL;   // G-2: rings are ANON
    // The kernel-private view. weft_ring_layout validates ring_entries + the
    // [hdr][ready][desc][payload] geometry against ring_size.
    struct weft_ring_view rv;
    if (weft_ring_view_of(burrow, ring_size, ring_entries, &rv) != 0) return NULL;

    struct weft_binding *b = kmalloc(sizeof(*b), KP_ZERO);
    if (!b) return NULL;
    b->burrow    = burrow;
    b->guest_va  = guest_va;
    b->ring_size = ring_size;
    b->kind      = WEFT_BIND_RING;
    b->map_pid   = map_pid;
    b->view      = rv;
    return b;
}

struct weft_binding *weft_binding_alloc_maponly(struct Burrow *burrow,
                                                u64 guest_va, u32 size,
                                                u32 map_pid) {
    // Defense-in-depth: only a kernel-minted map-only subtype (weave / gpu_bo /
    // hostmem) reaches here (the caller derived the kind via weft_claimed_kind);
    // re-check anyway so a future caller cannot mint a map-only binding over an
    // inadmissible region. The recorded kind names the actual subtype and MUST
    // agree with weft_claimed_kind's admission -- the two widen TOGETHER. V-2
    // added the HOSTMEM arm to weft_claimed_kind (line ~401) but not here, so a
    // hostmem share registered + claimed fell through to NULL (the client's
    // t_weft_map unwound to -1): the map-only claim path was a live-looking
    // half-widen (V-3b-1c-2b F1). The HOSTMEM arm closes it.
    if (!burrow) return NULL;
    u32 kind;
    if (burrow->type == BURROW_TYPE_DMA && burrow->kobj_dma != NULL) {
        if (burrow->kobj_dma->weave)       kind = WEFT_BIND_WEAVE;
        else if (burrow->kobj_dma->gpu_bo) kind = WEFT_BIND_GPU_BO;
        else                               return NULL;
    } else if (burrow->type == BURROW_TYPE_HOSTMEM && burrow->kobj_pci != NULL) {
        kind = WEFT_BIND_HOSTMEM;
    } else {
        return NULL;
    }

    struct weft_binding *b = kmalloc(sizeof(*b), KP_ZERO);
    if (!b) return NULL;
    b->burrow    = burrow;
    b->guest_va  = guest_va;
    b->ring_size = size;
    b->kind      = kind;
    b->map_pid   = map_pid;
    // b->view stays zeroed -- a map-only binding has no descriptor ring; the
    // kind gate in weft_binding_validate_rw keeps every Tweftio consumer off it.
    return b;
}

int weft_binding_validate_rw(const struct weft_binding *b, u64 ubuf_va,
                             u32 len, u32 *out_off) {
    if (!b || !out_off) return -1;
    // G-2 kind gate: only a RING binding carries a payload-region geometry.
    // This single check closes ALL Tweftio fast paths (sync dev9p_weft_try_
    // {read,write} + the Loom weft routing) for a WEAVE binding -- a weave fid
    // is a map capability, never a data-drive target; its reads/writes stay on
    // the ordinary byte path (the geometry text read).
    if (b->kind != WEFT_BIND_RING) return -1;
    // Direction-agnostic: a Tweftio READ and WRITE both name a region [off,
    // off+len) within the payload, so the descriptor validation is identical --
    // the buffer (the WRITE source, or the READ destination) must sit at or after
    // the payload region's base in the SAME address space the guest mapped the
    // ring into (guest_va is the guest mapping; ubuf_va is the same-Proc syscall
    // buffer that points INTO the ring).
    u64 payload_base = b->guest_va + (u64)b->view.payload_off;
    if (ubuf_va < payload_base) return -1;        // below the payload region
    u64 o = ubuf_va - payload_base;
    if (o > 0xFFFFFFFFull) return -1;             // beyond the u32 descriptor domain
    // Reuse the Weft-3 bounds gate: flags clear + len != 0 + (o + len) <=
    // payload_size, computed in u64 so a hostile pair cannot wrap in-bounds.
    struct weft_desc d = { (u32)o, len, 0u, 0u };
    if (!weft_desc_valid(&d, b->view.payload_size)) return -1;
    *out_off = (u32)o;
    return 0;
}

void weft_binding_release(struct weft_binding *b) {
    if (!b) return;
    // Drop the registration pin (handle_count). The guest's MAPPING
    // (mapping_count) is not the binding's: the close took it out before
    // (weft_binding_clunk_unmap), or it goes with the space. The sharer pays nothing that
    // this pin holds: a region that a guest has mapped is settled by its map, or by the
    // sharer's own last unmap.
    if (b->burrow) burrow_unref(b->burrow);
    b->burrow = NULL;
    retain_hold_put(b->hold);
    kfree(b);
}

int weft_binding_clunk_unmap(struct weft_binding *wb, struct Proc *closer) {
    if (!wb || !closer || !closer->as) return -1;     // dying: its mappings went with its space
    // proc_alloc issues only positive pids, so the conversion is exact.
    if ((u32)closer->pid != wb->map_pid) return -1;   // not the mapping Proc
    // The G-2 audit F1 guard: the binding's guest_va is a RECORD, not a live
    // claim -- the client may have SYS_BURROW_DETACHed the weave and a fresh
    // unrelated mapping may have landed at the same VA (vma_find_gap reuses
    // gaps). Unmap ONLY if the VMA at guest_va is still backed by THIS weave;
    // anything else survives untouched (the mapping Proc's own vma_drain, or
    // an earlier explicit detach, already handled -- or never will need to
    // handle -- the weave's mapping).
    return burrow_unmap_made(closer, wb->burrow, wb->guest_va, (size_t)wb->ring_size) ? 0 : -1;
}

static spin_lock_t g_weft_reap_lock;

s64 weft_binding_again(struct weft_binding *wb, struct Proc *p) {
    s64 va = -1;
    spin_lock(&g_weft_reap_lock);        // the reaper gives wb->burrow up, or puts zero pages for it
    spin_lock(&p->as->lock);
    const struct Vma *v = wb->burrow ? vma_lookup_in(p->as, wb->guest_va) : NULL;
    if (v && v->burrow == wb->burrow && v->vaddr_start == wb->guest_va) va = (s64)wb->guest_va;
    spin_unlock(&p->as->lock);
    spin_unlock(&g_weft_reap_lock);
    return va;
}

// =============================================================================
// G-3: the orphaned-weave force-reclaim (R2-F3; see weft.h for the contract
// + the lock-order argument).
// =============================================================================

static struct weft_binding *g_maponly_bindings; // weave + gpu_bo; singly-linked
static struct Rendez g_weft_reap_rendez;

void weft_reap_init(void) {
    spin_lock_init(&g_weft_reap_lock);
    rendez_init(&g_weft_reap_rendez);
    g_maponly_bindings = NULL;
}

// Every field the sweep reads is written here, before the link, for both a real
// and a test registration.
static bool weft_reap_link(struct weft_binding *wb, const struct p9_attached *att,
                           const struct p9_client *cl, bool test_only) {
    if (!wb || !weft_kind_maponly((int)wb->kind)) return false;
    wb->sess_att = att;
    wb->sess_cl = cl;
    wb->orphan_since_ns = 0;
    wb->reap_pass = 0;
    wb->ahead_pass = 0;
#ifdef KERNEL_TESTS
    wb->reap_test_only = test_only;
#else
    (void)test_only;
#endif
    spin_lock(&g_weft_reap_lock);
    wb->reap_next = g_maponly_bindings;
    g_maponly_bindings = wb;
    spin_unlock(&g_weft_reap_lock);
    return true;
}

void weft_reap_register(struct weft_binding *wb,
                        const struct p9_attached *att,
                        const struct p9_client *cl) {
    if (!weft_reap_link(wb, att, cl, false)) return;
    // First-registration wake: the reaper parks indefinitely on an empty
    // registry (tickless-idle-friendly -- no 1 Hz kthread tick on an idle
    // box); a registered binding starts its cadence.
    wakeup(&g_weft_reap_rendez);
}

void weft_reap_unregister(struct weft_binding *wb) {
    if (!wb) return;
    spin_lock(&g_weft_reap_lock);
    struct weft_binding **pp = &g_maponly_bindings;
    while (*pp) {
        if (*pp == wb) {
            *pp = wb->reap_next;
            wb->reap_next = NULL;
            break;
        }
        pp = &(*pp)->reap_next;
    }
    spin_unlock(&g_weft_reap_lock);
}

// The cross-Proc target FIND-AND-PIN callback (the G-3-audit F1 fix): the
// unmap must NOT run inside proc_for_each's irqsave-gptl region (a fullscreen
// weave is thousands of pages, each invalidated on every CPU).
// Nor may the callback take the space's lock there: an RFMEM sharer or the
// Proc itself can hold it for a walk over all its mappings, and the find would
// wait that long with the global lock held and IRQs off. So the callback only
// MATCHES the pid, gates ALIVE, and pins the space: a Proc on the table owns
// the space it names (exec swaps q->as under gptl, and an exit clears it),
// so the pin is taken on a live descriptor, and it keeps the descriptor and its
// page table alive once gptl drops. The sweep then takes the space's lock
// IRQs-on and unmaps under that lock only -- the same envelope as the normal
// clunk-unmap path.
//
// A batch holds the registry's lock, so it could not wait for a fork's copy of the
// space (addrspace_lock_change), and it has none to wait for: whatever it takes or
// refills is lent memory that is still mapped, and as long as a space counts any
// (shared_map_pages) no copy of it begins (copy_begin). What is taken down ahead of
// the batches (weft_reap_leaves_ahead) goes without that lock and holds copies off.
//
// The sweep uses only the space it pinned, never q->as again: once gptl drops
// q->as may name another space (an exec's swap; vmaguard audit F1).
//
// Whether to unmap is decided under the space's lock, from the space alone: a
// death path that walks the list without the lock (the device quiesce) first
// sets as->quiesced under it (addrspace_quiesce_mapped_devices), and from then
// on the list is that path's -- its drain takes the stale mapping. The flag is
// read under the lock the quiesce takes to set it, so a sweep either finishes
// its unmap before the quiesce's lock or sees the flag. A pin counts in `ref`
// but never in `owners`, which is what the quiesce and the image join read, so
// it reads as no sharer to either. The skip used to be read from the Proc:
// its exit-close flag and a `ref` of 1, which a kernel pin (a private ring's,
// held through the close) raised to 2 while the quiesce, reading `owners`,
// walked unlocked anyway.
struct weft_reap_find_ctx {
    u32 pid;
    struct AddrSpace *pinned;   // non-NULL => the caller holds a pin on this space
    bool exempt;                // the matched Proc's I-32 verdict, for a refill's insert
};

static int weft_reap_find_cb(struct Proc *q, void *arg) {
    struct weft_reap_find_ctx *c = arg;
    if ((u32)q->pid != c->pid) return 0;
    if (q->state != PROC_STATE_ALIVE) return 1;   // found; teardown owns it
    // L-7 F5: kproc is in this walk, is ALIVE, and has `as == NULL` (pid 0,
    // KP_ZERO'd through proc_init_fields). Reachability is gated only by the
    // bare-u32 pid compare against wb->map_pid -- the documented G-2 wrap seam
    // -- so it is unreachable in practice, not by construction. Fail closed
    // like the non-ALIVE arm: a Proc with no address space has no mapping for
    // the reaper to tear down.
    if (!q->as) return 1;
    addrspace_pin(q->as);
    c->pinned = q->as;
    c->exempt = proc_resource_exempt(q);
    return 1;   // pid matched -- stop the walk
}

// The window between the find and the unmap, where an exec's swap can land. A
// test runs a function there to prove the sweep works on the space it locked.
// Only the thread that set the hook runs it, so the live reaper kthread's own
// sweeps never do. Compiled out of production.
#ifdef KERNEL_TESTS
static void (*g_weft_reap_test_window)(void);
static struct Thread *g_weft_reap_test_owner;

void weft_reap_test_set_window_hook(void (*fn)(void)) {
    __atomic_store_n(&g_weft_reap_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_weft_reap_test_window, fn, __ATOMIC_RELEASE);
}

static inline void weft_reap_test_window(void) {
    void (*fn)(void) = __atomic_load_n(&g_weft_reap_test_window, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_weft_reap_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn();
}
#else
static inline void weft_reap_test_window(void) {}
#endif

// How many a batch reclaims or pins: what it takes off is dropped past the lock,
// from the stack. A sweep runs batches until it has looked at every entry once.
#define WEFT_REAP_MAX_DROP 8

// The refill (weft.h): a fresh demand-zero Burrow over the orphaned mapping
// `v` -- the caller's matched, whole mapping of the binding -- at its VA,
// length and prot, never executable, in the caller's as->lock hold. Returns
// the zero Burrow, whose construction ref becomes the binding's pin, or NULL
// with nothing changed: only the slab can refuse a whole mapping. `v` is
// freed by the replace, so its prot and ceiling are read first. The binding's
// pin holds the replaced Burrow, so the replace frees nothing; what it leaves
// goes to `*gone`, for the caller to finish past every lock. A
// refused zero Burrow was never mapped and has no page: its free takes only
// leaf locks, so it drops here.
static struct Burrow *weft_reap_refill_in(struct AddrSpace *as, bool exempt,
                                          const struct Vma *v, u64 va, u32 len,
                                          struct vma_dead *gone) {
    u32 prot = v->prot & ~(u32)VMA_PROT_EXEC;
    u32 ceiling = vma_prot_max(v) & ~(u32)VMA_PROT_EXEC;
    struct Burrow *z = burrow_create_anon_lazy((size_t)len);
    if (!z) return NULL;
    if (vma_replace_range_in(as, exempt, NULL, va, (u64)len, z, prot, 0, gone) != 0) {
        burrow_unref(z);
        return NULL;
    }
    struct Vma *nv = vma_lookup_in(as, va);
    if (nv) vma_set_prot_max(nv, ceiling);
    return z;
}

// Whether a sweep at `now_ns` takes `wb`: its session is dead, and was at a sweep the grace
// ago. Keeps the entry's clock. Registry lock held.
static bool weft_reap_due(struct weft_binding *wb, u64 now_ns) {
    bool dead = wb->sess_att ? !p9_attached_is_open(wb->sess_att)
                             : !p9_client_is_open(wb->sess_cl);
    if (!dead) {
        // A session can only die, never revive -- but keep the stamp
        // honest anyway (a cleared stamp on a live session costs nothing
        // and keeps the state machine two-valued).
        wb->orphan_since_ns = 0;
        return false;
    }
    if (wb->orphan_since_ns == 0) {
        wb->orphan_since_ns = now_ns;
        return false;
    }
    return now_ns - wb->orphan_since_ns >= WEFT_REAP_GRACE_NS;
}

// The batch below takes a mapping in one hold of its space's lock, with the registry's held
// too. So the leaves of a long one go ahead of it, in pieces and with the registry free: a
// close may end the binding meanwhile, and nothing of it is read again. What the client
// touches in between is left for the batch. True when it stopped with its array full.
static bool weft_reap_leaves_ahead(u64 now_ns, bool test_only, u64 pass) {
    struct { struct AddrSpace *as; const struct Burrow *of; u64 va; u32 len; } ahead[WEFT_REAP_MAX_DROP];
    u32 n = 0;
#ifndef KERNEL_TESTS
    (void)test_only;
#endif
    spin_lock(&g_weft_reap_lock);
    struct weft_binding *wb = g_maponly_bindings;
    for (; wb && n < WEFT_REAP_MAX_DROP; wb = wb->reap_next) {
        if (wb->ahead_pass >= pass || wb->ring_size <= SCHED_LOOP_STRIDE * PAGE_SIZE) continue;
#ifdef KERNEL_TESTS
        if (wb->reap_test_only != test_only) continue;
#endif
        wb->ahead_pass = pass;
        if (!weft_reap_due(wb, now_ns)) continue;
        struct weft_reap_find_ctx ctx = { .pid = wb->map_pid };
        (void)proc_for_each(weft_reap_find_cb, &ctx);
        if (!ctx.pinned) continue;
        ahead[n].as  = ctx.pinned;
        ahead[n].of  = wb->burrow;
        ahead[n].va  = wb->guest_va;
        ahead[n].len = wb->ring_size;
        n++;
    }
    const bool more = wb != NULL;
    spin_unlock(&g_weft_reap_lock);
    // A thread of the kernel's gives the CPU away between two pieces only as in a call's body.
    const struct sched_body body = sched_body_begin();
    for (u32 i = 0; i < n; i++) {
        // What is there by now may be the client's own memory, which a fork may copy.
        addrspace_hold_copies(ahead[i].as);
        burrow_made_leaves_ahead(ahead[i].as, ahead[i].of, ahead[i].va, ahead[i].len);
        addrspace_let_copies(ahead[i].as);
        addrspace_unpin(ahead[i].as);
    }
    sched_body_end(body);
    return more;
}

// One batch of sweep `pass`. *more when it stopped with its arrays full: entries
// the sweep has not looked at may follow.
static int weft_reap_batch(u64 now_ns, bool test_only, u64 pass, bool *more) {
    struct Burrow *drop[WEFT_REAP_MAX_DROP];
    struct retain_hold *paid[WEFT_REAP_MAX_DROP];
    struct AddrSpace *unpin[WEFT_REAP_MAX_DROP];
    struct vma_dead gone = { 0 };
    int ndrop = 0;
    int nunpin = 0;
    int reclaimed = 0;

#ifndef KERNEL_TESTS
    (void)test_only;
#endif
    spin_lock(&g_weft_reap_lock);
    struct weft_binding **pp = &g_maponly_bindings;
    // Each pass adds at most one to each array.
    while (*pp && ndrop < WEFT_REAP_MAX_DROP && nunpin < WEFT_REAP_MAX_DROP) {
        struct weft_binding *wb = *pp;
        // Looked at by this sweep, or by a later one that ran beside it.
        if (wb->reap_pass >= pass) {
            pp = &wb->reap_next;
            continue;
        }
#ifdef KERNEL_TESTS
        if (wb->reap_test_only != test_only) {
            pp = &wb->reap_next;
            continue;
        }
#endif
        wb->reap_pass = pass;
        if (!weft_reap_due(wb, now_ns)) {
            pp = &wb->reap_next;
            continue;
        }

        // Grace expired: force-reclaim. Find-and-pin the mapping Proc's
        // address space under gptl (the walk is the ONLY irqsave window),
        // then work IRQs-on under that space's lock alone, identity-guarded,
        // unless a death path's unlocked walk owns the list: a weave's stale
        // mapping is unmapped (the mapping ref + the shared-in budget drop
        // inside burrow_unmap_dead_in), a GPU buffer's or a host-visible range's
        // is refilled with the client's own zero pages (weft.h). Then strip
        // the registration pin (deferred unref -- the free path takes buddy
        // locks) and repoint wb->burrow under THIS lock, so the eventual
        // dev9p_close sees a binding either disarmed (NULL: clunk_unmap's
        // identity guard cannot match it; weft_binding_release NULL-guards
        // the unref) or armed on the zero pages (the clunk unmaps them, the
        // release drops their pin). The space's pin drops after this lock
        // too: it may be the last, which frees the page table.
        struct weft_reap_find_ctx ctx = { .pid = wb->map_pid, .pinned = NULL,
                                          .exempt = false };
        (void)proc_for_each(weft_reap_find_cb, &ctx);
        weft_reap_test_window();
        struct Burrow *refill = NULL;
        bool short_of_slab = false;
        if (ctx.pinned) {
            struct AddrSpace *as = ctx.pinned;
            spin_lock(&as->lock);
            if (!as->quiesced) {
                struct Vma *v = vma_lookup_in(as, wb->guest_va);
                if (v && v->burrow == wb->burrow && v->vaddr_start == wb->guest_va) {
                    if (weft_kind_refills((int)wb->kind) &&
                        v->vaddr_end == wb->guest_va + (u64)wb->ring_size) {
                        refill = weft_reap_refill_in(as, ctx.exempt, v, wb->guest_va,
                                                     wb->ring_size, &gone);
                        short_of_slab = refill == NULL;
                    } else {
                        (void)burrow_unmap_dead_in(as, wb->guest_va, (size_t)wb->ring_size,
                                                   &gone);
                    }
                }
            }
            spin_unlock(&as->lock);
            unpin[nunpin++] = as;
        }
        if (short_of_slab) {
            // Nothing changed: the orphan stays mapped and registered, its
            // clock past the grace, and the next sweep tries again. This one
            // goes on: what follows may need no slab, and gives memory back.
            pp = &wb->reap_next;
            continue;
        }
        paid[ndrop]   = wb->hold;
        drop[ndrop++] = wb->burrow;
        wb->burrow = refill;
        wb->hold   = NULL;
        *pp = wb->reap_next;
        wb->reap_next = NULL;
        reclaimed++;
    }
    *more = *pp != NULL;
    spin_unlock(&g_weft_reap_lock);

    vma_dead_finish(&gone);
    for (int i = 0; i < ndrop; i++) {
        if (drop[i]) burrow_unref(drop[i]);
        retain_hold_put(paid[i]);
    }
    for (int i = 0; i < nunpin; i++) addrspace_unpin(unpin[i]);
    return reclaimed;
}

// A sweep looks at every registered entry once, however many of them cannot be
// refilled for want of slab. It ends: a batch that stops early marked what it
// looked at, and no mark is ever lowered.
static int weft_reap_sweep_in(u64 now_ns, bool test_only) {
    static u64 passes;
    u64 pass = __atomic_add_fetch(&passes, 1u, __ATOMIC_RELAXED);
    int reclaimed = 0;
    bool more = true;
    while (weft_reap_leaves_ahead(now_ns, test_only, pass)) {}
    while (more) reclaimed += weft_reap_batch(now_ns, test_only, pass, &more);
    return reclaimed;
}

VISIBLE_IF_KERNEL_TESTS
int weft_reap_sweep(u64 now_ns) {
    return weft_reap_sweep_in(now_ns, false);
}

#ifdef KERNEL_TESTS
void weft_reap_register_for_test(struct weft_binding *wb, const struct p9_client *cl) {
    (void)weft_reap_link(wb, NULL, cl, true);
}

int weft_reap_sweep_for_test(u64 now_ns) {
    return weft_reap_sweep_in(now_ns, true);
}

u32 weft_test_release(void) {
    u32 n = 0;
    for (u32 i = 0; i < WEFT_MAX_SHARES; i++) {
        spin_lock(&g_weft_lock);
        struct Burrow *v = g_weft_shares[i].share_id != 0u ? g_weft_shares[i].burrow : NULL;
        struct Proc *owner = g_weft_shares[i].owner;
        g_weft_shares[i] = (struct weft_share){ 0 };
        spin_unlock(&g_weft_lock);
        if (!v) continue;
        // As at the end of the owner, whose account has a claim on it. One that its test freed is not
        // there to give the claim back: the account keeps it until the next boot.
        if (owner && owner->magic == PROC_MAGIC) share_let_go(owner, v);
        else burrow_unref(v);
        n++;
    }
    spin_lock(&g_weft_reap_lock);
    for (struct weft_binding **pp = &g_maponly_bindings; *pp;) {
        if (!(*pp)->reap_test_only) {
            pp = &(*pp)->reap_next;
            continue;
        }
        *pp = (*pp)->reap_next;
        n++;
    }
    spin_unlock(&g_weft_reap_lock);
    return n;
}

bool weft_reaper_rests_for_test(void) {
    const irq_state_t s = spin_lock_irqsave(&g_weft_reap_rendez.lock);
    const struct Thread *t = g_weft_reap_rendez.waiter;
    const bool rests = t != NULL && __atomic_load_n(&t->timer_base_cpu, __ATOMIC_RELAXED) == 0;
    spin_unlock_irqrestore(&g_weft_reap_rendez.lock, s);
    return rests;
}

bool weft_test_release_hook(void) {
    bool set = __atomic_load_n(&g_weft_reap_test_window, __ATOMIC_ACQUIRE) != NULL;
    weft_reap_test_set_window_hook(NULL);
    return set;
}
#endif

static int weft_reap_have_work(void *arg) {
    (void)arg;
    // A lockless head read: the register-then-observe pairing with
    // weft_reap_register's wakeup makes a set-in-the-window visible either
    // via this re-check (under the rendez lock) or via the wakeup itself.
    return g_maponly_bindings != NULL;
}

static int weft_reap_never(void *arg) {
    (void)arg;
    return 0;
}

// The reaper kthread: parks on an empty registry; ticks at WEFT_REAP_SWEEP_NS
// while bindings exist. kproc-owned (never dies; #811 does not apply).
void weft_reaper_main(void) {
    for (;;) {
        if (!weft_reap_have_work(NULL)) {
            sleep(&g_weft_reap_rendez, weft_reap_have_work, NULL);
            continue;
        }
        (void)tsleep(&g_weft_reap_rendez, weft_reap_never, NULL,
                     timer_now_ns() + WEFT_REAP_SWEEP_NS);
        (void)weft_reap_sweep(timer_now_ns());
    }
}

// kernel/addrspace.c -- struct AddrSpace lifecycle (LINEAGE L-1).
//
// See <thylacine/addrspace.h> for what lives in the object and why. This file
// is only alloc / ref / unref: the address space's CONTENT (the VMA list, the
// page table's leaves) is managed by vma.c, burrow.c and the fault path, which
// reach it through Proc.as exactly as they used to reach the inline fields.
//
// AS-2a distinguishes constructor/Proc ownership from kernel descriptor pins.
// The last owner drains mappings on its ordinary teardown path (FILE clunk may
// sleep). Kernel pins retain the descriptor/account and page tables only;
// I/O buffers have separate Burrow refs. A single total lifetime counter alone
// decides final destruction, after the owner has completed mapping drain.

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>    // L-4b: burrow_clone_cow + the type dispatch
#include <thylacine/extinction.h>
#include <thylacine/notes.h>     // thread_die_pending
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>      // PROC_VMA_MAX / PROC_SHARED_MAP_MAX_PAGES
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vdso.h>        // the one shared page nobody pays for
#include <thylacine/vma.h>       // L-3: the last-reference drain lives here now

#include "../arch/arm64/mmu.h"   // proc_pgtable_create / proc_pgtable_destroy
#include "../mm/slub.h"          // kzalloc / kfree

// B-1a' audit F4: address-space identities, for the records that outlive the
// space they name (Burrow.charge_as_id). Never 0, never reused.
static u64 g_addrspace_next_id;

#ifdef KERNEL_TESTS
static u64 g_share_families_live;
u64 share_family_live_for_test(void) {
    return __atomic_load_n(&g_share_families_live, __ATOMIC_ACQUIRE);
}
#endif

struct ShareFamily *share_family_new(void) {
    struct ShareFamily *f = kzalloc(sizeof(*f), 0);
    if (!f) return NULL;
    f->refs = 1;
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&g_share_families_live, 1u, __ATOMIC_RELAXED);
#endif
    return f;
}

void share_family_get(struct ShareFamily *f) {
    if (!f) extinction("share_family_get(NULL)");
    u32 pre = __atomic_fetch_add(&f->refs, 1u, __ATOMIC_RELAXED);
    if (pre == 0 || pre == 0xFFFFFFFFu) extinction("share_family_get of a dead or saturated family");
}

void share_family_put(struct ShareFamily *f) {
    if (!f) return;
    u32 pre = __atomic_fetch_sub(&f->refs, 1u, __ATOMIC_ACQ_REL);
    if (pre == 0) extinction("share_family_put of a dead family");
    if (pre > 1) return;
    kfree(f);
#ifdef KERNEL_TESTS
    __atomic_fetch_sub(&g_share_families_live, 1u, __ATOMIC_RELAXED);
#endif
}

struct AddrSpace *addrspace_alloc(u32 page_budget) {
    // I-32 (A): an address space with no cap is the DoS hole the invariant
    // exists to close, so refuse rather than silently treat 0 as unlimited.
    // Every caller has a live Proc whose page_budget is non-zero by
    // construction (proc_alloc seeds it, rfork copies it, the spawn path
    // validates into [1, proc_page_budget_hard_max()]).
    if (page_budget == 0) return NULL;

    struct AddrSpace *as = kzalloc(sizeof(*as), 0);
    if (!as) return NULL;
    as->page_budget = page_budget;
    as->id          = __atomic_add_fetch(&g_addrspace_next_id, 1, __ATOMIC_RELAXED);

    // A fresh L0 (KP_ZERO; all 512 entries invalid), installed in TTBR0_EL1 at
    // context switch so each address space's user half is independent. The ASID
    // is NOT assigned here: context_id stays 0 ("never assigned", from kzalloc)
    // and the rolling allocator stamps it at the first context switch
    // (asid_resolve, the context-switch pre-hook; ARCH section 6.2.1). There is
    // no ASID-space exhaustion to roll back from -- rollover recycles the space.
    as->pgtable_root = proc_pgtable_create();
    if (as->pgtable_root == 0) {
        kfree(as);
        return NULL;
    }

    spin_lock_init(&as->lock);
    poll_waiter_list_init(&as->copy_waiters);
    __atomic_store_n(&as->owners, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&as->ref, 1, __ATOMIC_RELEASE);
    return as;
}

static void addrspace_lifetime_get(struct AddrSpace *as) {
    if (!as) extinction("addrspace_ref(NULL)");
    int pre = __atomic_fetch_add(&as->ref, 1, __ATOMIC_ACQ_REL);
    // A ref taken on a dead object is a use-after-free in progress; catching it
    // here makes it loud instead of a silently-resurrected address space. Same
    // discipline as the Spoor/SrvConn `pre <= 0` checks.
    if (pre <= 0) extinction("addrspace_ref on a dead AddrSpace");
}

bool addrspace_try_ref(struct AddrSpace *as) {
    if (!as) extinction("addrspace_ref(NULL)");
    spin_lock(&as->lock);
    if (as->private_rings) { spin_unlock(&as->lock); return false; }
    addrspace_lifetime_get(as);
    int pre = __atomic_fetch_add(&as->owners, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0) extinction("addrspace_ref without a live owner");
    spin_unlock(&as->lock);
    return true;
}

#ifdef KERNEL_TESTS
void addrspace_ref(struct AddrSpace *as) {
    if (!addrspace_try_ref(as)) extinction("addrspace_ref bypassed private-ring refusal");
}
#endif // KERNEL_TESTS

bool addrspace_private_begin(struct AddrSpace *as) {
    if (!as) return false;
    spin_lock(&as->lock);
    if (__atomic_load_n(&as->owners, __ATOMIC_ACQUIRE) != 1 ||
        as->private_rings == ~(u32)0) {
        spin_unlock(&as->lock);
        return false;
    }
    addrspace_lifetime_get(as);
    ++as->private_rings;
    spin_unlock(&as->lock);
    return true;
}

void addrspace_pin(struct AddrSpace *as) {
    addrspace_lifetime_get(as);
}

int addrspace_owner_count(const struct AddrSpace *as) {
    return as ? __atomic_load_n(&as->owners, __ATOMIC_ACQUIRE) : 0;
}

int addrspace_ref_count(const struct AddrSpace *as) {
    if (!as) return 0;
    return __atomic_load_n(&as->ref, __ATOMIC_ACQUIRE);
}

#ifdef KERNEL_TESTS
// Devices reset by the last-owner drain, summed, and the teardown order: one
// monotonic stamp source, read by exec's handle-table walk and the drain, so a
// test can ask which ran first.
static u64 g_drain_device_resets;
static u64 g_teardown_seq;
static u64 g_drain_seq;
u64 addrspace_teardown_stamp(void) {
    return __atomic_add_fetch(&g_teardown_seq, 1, __ATOMIC_ACQ_REL);
}
u64 addrspace_drain_device_resets_for_test(void) {
    return __atomic_load_n(&g_drain_device_resets, __ATOMIC_ACQUIRE);
}
u64 addrspace_drain_seq_for_test(void) {
    return __atomic_load_n(&g_drain_seq, __ATOMIC_ACQUIRE);
}
#endif

static void addrspace_lifetime_put(struct AddrSpace *as) {
    // NULL-safe: a kernel-only Proc has no address space, and a rollback that
    // fired before addrspace_alloc ran has none either.
    if (!as) return;

    int pre = __atomic_fetch_sub(&as->ref, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0) extinction("addrspace_unref of an already-released AddrSpace");
    if (pre > 1) return;
    if (__atomic_load_n(&as->owners, __ATOMIC_ACQUIRE) != 0)
        extinction("AddrSpace final lifetime drop with live owners");

    // Final descriptor lifetime reference. Ordinary mappings were drained by
    // the final owner in addrspace_destroy; kernel pins do not extend mapping
    // ownership. Only local page-table storage remains to destroy here.
    if (as->vmas || as->keyed || as->leaving)
        extinction("AddrSpace final lifetime drop before mapping drain");
    if (as->private_rings) extinction("AddrSpace final lifetime drop with private rings");

    // B-1a': nothing returns to the pool here. The pool is physical -- every
    // page the drain just freed returned its charge at free_pages, and the
    // tables proc_pgtable_destroy frees below return theirs the same way --
    // and the per-space count dies with the space, as a holder count should.

    // No TLB flush here, and no per-address-space ASID free: the rolling-ASID
    // model simply drops context_id, and its hardware ASID value stays reserved
    // in the current generation's bitmap until the next rollover reclaims the
    // whole space at once (ARCH section 6.2.1). What makes that safe is the
    // ASID TAG -- every user PTE is non-global (PTE_NG), so a stale entry is
    // reachable only under this address space's own ASID, and the rollover's
    // per-CPU flush_pending local flush runs before that value can go live
    // again. Each caller separately owes "no CPU translates under this ASID
    // now": proc_free by having reaped + on_cpu-spun every thread,
    // proc_exec_replace by writing the new TTBR0 (a DIFFERENT ASID) and `isb`ing
    // before it gets here. See the header for the full argument -- in
    // particular, vma_drain issues NO TLBI (measured at L-2), so an earlier
    // claim that it did was fiction and is not load-bearing anywhere.
    proc_pgtable_destroy(as->pgtable_root);
    as->pgtable_root = 0;
    // Vote 122: the family outlives the descriptor's last pointer to it, never
    // the descriptor, so a pinned descriptor's family stays readable.
    share_family_put(as->family);
    as->family = NULL;
    kfree(as);
}

void addrspace_unref(struct AddrSpace *as) {
    if (addrspace_release(as)) addrspace_destroy(as);
}

bool addrspace_release(struct AddrSpace *as) {
    if (!as) return false;
    int pre = __atomic_fetch_sub(&as->owners, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0) extinction("addrspace_unref without an owner");
    if (pre == 1) return true;
    // Not the last owner: the mappings stay with the others, and this owner's
    // lifetime reference goes now.
    addrspace_lifetime_put(as);
    return false;
}

void addrspace_destroy(struct AddrSpace *as) {
    if (__atomic_load_n(&as->owners, __ATOMIC_ACQUIRE) != 0)
        extinction("addrspace_destroy of an AddrSpace still owned");

    // Last owner -- so this is the point at which the mappings genuinely stop
    // being anyone's, and therefore the point at which they are freed. A kernel
    // pin may keep the descriptor past this point, never the mappings.
    //
    // L-3 moved the drain here from the callers. It used to run in proc_free
    // (and in proc_exec_replace, on the outgoing space), which was correct only
    // while `ref` could never exceed 1: draining at A DEATH and draining at THE
    // LAST REFERENCE are the same event exactly when there is one reference.
    // Under RFMEM they separate, and the old placement would have had the first
    // sharer to die free a VMA list the survivor was still translating through.
    //
    // No new owner can be made from an ownerless descriptor: an owner is only
    // ever taken from a Proc that already holds one (rfork, from a live parent).
    //
    // RW-7 R3-F1: the devices mapped here stop before the drain frees the DMA
    // buffers they were handed. A dying holder checks too, but reads the count at
    // its exit close and drops its ownership later, so two holders leaving at once
    // can each read the other's and both skip the reset; the last owner cannot be
    // missed.
    int reset = addrspace_quiesce_mapped_devices(as);
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&g_drain_device_resets, (u64)reset, __ATOMIC_RELEASE);
    __atomic_store_n(&g_drain_seq, addrspace_teardown_stamp(), __ATOMIC_RELEASE);
#else
    (void)reset;
#endif
    // The last owner's lifetime reference is held across the drain's
    // potentially sleeping FILE clunks, so a concurrent kernel unpin cannot
    // free the descriptor under it.
    vma_drain_in(as);
    // Votes 118 + 119: after the drain, so the private images and shared
    // anonymous Burrows only this space held were freed (refunding a count
    // that dies here anyway); what is left survives in another space's
    // mapping, and its record lapses now, before a pin could let the
    // descriptor outlive every owner.
    burrow_payers_lapse(as);
    addrspace_lifetime_put(as);
}

void addrspace_unpin(struct AddrSpace *as) {
    addrspace_lifetime_put(as);
}

void addrspace_private_end(struct AddrSpace *as) {
    if (!as) extinction("addrspace_private_end(NULL)");
    spin_lock(&as->lock);
    if (!as->private_rings) extinction("addrspace_private_end without a guard");
    --as->private_rings;
    spin_unlock(&as->lock);
    addrspace_lifetime_put(as); // may free; never under as->lock
}

// =============================================================================
// The space stands still while a fork copies it (ARCH 6.5; specs/fork_copy.tla).
// =============================================================================

// The hook is listed in the hold that found the copy running, and the copy's end is a hold
// before its wake, so none is missed (fork_copy.tla, BUGGY_LATE_REGISTER). Out of line: a
// page fault comes here from the deepest frames there are. A caught note does not cut the
// wait short, as none cuts a page-in short (fault.c, userland_demand_page).
__attribute__((noinline))
bool addrspace_await_copy(struct AddrSpace *as) {
    struct Thread *t = current_thread();
    const bool intr = t->note_interruptible;
    t->note_interruptible = false;
    bool lives = true;
    while (lives && as->copying) {
        if (as->copying == t) extinction("a fork waits for its own copy");
        lives = poll_block_locked(&as->copy_waiters, &as->lock) != SLEEP_INTR;
        if (lives) spin_lock(&as->lock);
    }
    t->note_interruptible = intr;
    return lives;
}

bool addrspace_lock_change(struct AddrSpace *as) {
    spin_lock(&as->lock);
    return !as->copying || addrspace_await_copy(as);
}

// The caller holds no lock. Another CPU has what is waited for, or this one has it queued.
static void give_way(void) {
    if (!sched_yield_hint()) __asm__ __volatile__("yield" ::: "memory");
}

void addrspace_lock_to_finish(struct AddrSpace *as) {
    while (!addrspace_lock_change(as)) give_way();
}

void addrspace_hold_copies(struct AddrSpace *as) {
    addrspace_lock_to_finish(as);
    as->copy_holds++;
    spin_unlock(&as->lock);
}

void addrspace_let_copies(struct AddrSpace *as) {
    spin_lock(&as->lock);
    if (as->copy_holds == 0) extinction("addrspace_let_copies without a hold");
    as->copy_holds--;
    spin_unlock(&as->lock);
}

void addrspace_check_change(const struct AddrSpace *as) {
    if (as->copying && as->copying != current_thread())
        extinction("a space changes while a fork copies it");
}

// All that has to be so when a copy begins, seen in one hold: nobody else copies the space, nothing of
// it is leaving, nobody holds copies off, and it maps no memory that another program
// lent, which a child would have without being counted for it. False with the lock free: refused, or the
// thread is to die. True with the lock held.
static bool copy_begin(struct AddrSpace *as) {
    spin_lock(&as->lock);
    for (;;) {
        if (burrow_leaving_finish(as)) return false;
        if (as->copy_holds == 0) break;
        spin_unlock(&as->lock);
        if (thread_die_pending(current_thread())) return false;
        give_way();
        spin_lock(&as->lock);
    }
    if (as->shared_map_pages) { spin_unlock(&as->lock); return false; }
    as->copying = current_thread();
    return true;
}

// Called with the lock held, and lets it go.
static void copy_end(struct AddrSpace *as) {
    as->copying = NULL;
    spin_unlock(&as->lock);
    poll_waiter_list_wake(&as->copy_waiters);
}

// =============================================================================
// LINEAGE L-4b: the copy-on-write clone (see the header for what each VMA kind
// becomes, and why the parent is modified too).
// =============================================================================

// Does this VMA participate in COW? The two passes below must agree EXACTLY on
// this -- pass 1 clones and flags the child, pass 2 flags the parent and drops its
// writable PTEs -- so the test is written once. A guard VMA has no Burrow and is
// excluded by the first term.
static bool vma_is_cow(const struct Vma *v) {
    return !(v->flags & VMA_FLAG_PRIVATE_RING) &&
           v->burrow && v->burrow->type == BURROW_TYPE_ANON_LAZY;
}

// Build the child's counterpart of one parent VMA. Returns false on any failure;
// the caller then discards the whole partially-built child, so nothing here needs
// to unwind anything except what it allocated and has not yet handed over.
// *tail is the child's last mapping: the parent's list is walked in ascending
// order, so each counterpart goes after it, and the build is linear in the
// parent's mappings rather than an insert walk from the head for each.
static bool clone_one_vma(struct AddrSpace *dst, bool exempt,
                          struct Vma *src_vma, struct Vma **tail) {
    // Private kernel ring pages can submit operations, so a child must never
    // inherit them, even as read-only aliases or after protect/split. Ordinary
    // registered user-buffer VMAs are NOT tagged and retain their existing
    // clone semantics. This is omission, not a new user-settable map flag.
    if (src_vma->flags & VMA_FLAG_PRIVATE_RING) return true;
    // A guard VMA (no Burrow, prot 0) is pure reserved address space. It must be
    // reproduced or the child silently loses its stack guard page -- an overflow
    // would then corrupt the VMA below instead of faulting.
    if (!src_vma->burrow) {
        struct Vma *g = vma_alloc_guard(src_vma->vaddr_start, src_vma->vaddr_end);
        if (!g) return false;
        if (vma_insert_after_in(dst, exempt, g, *tail) != 0) { vma_free(g); return false; }
        *tail = g;
        return true;
    }

    // Another Proc's memory mapped in here (G-2). Its budget is charged to THIS
    // address space, and a second mapping would need a second charge against a
    // Proc that never asked for it -- refuse rather than invent a policy.
    if (src_vma->flags & VMA_FLAG_SHARED_IN) return false;

    struct Burrow *backing = src_vma->burrow;
    struct Burrow *minted  = NULL;      // a clone we own until the mapping ref lands
    u32            flags   = 0;
    u32            whole   = 0;         // pages of a shared block the child holds too

    switch (backing->type) {
    case BURROW_TYPE_ANON_LAZY:
        // B-1a: ONE clone per SOURCE BURROW, not per VMA. A protect (or a D-3b
        // window) splits a lazy mapping into pieces that all name one Burrow,
        // and a clone walks the WHOLE source, taking a share on every resident
        // page -- so a clone per piece would leave the child holding k shares
        // of every page while being one holder: the count lies from the fork
        // onwards (cow.tla::BUGGY_CLONE_PER_PIECE). The first piece mints and
        // parks its clone on the source's cursor; later pieces map that clone,
        // taking only a mapping ref and charging nothing (the resident charge
        // below rides the mint). The cursors are cleared before src->lock is
        // dropped, whatever the outcome.
        if (backing->clone_cursor) {
            backing = backing->clone_cursor;
        } else {
            minted = burrow_clone_cow(backing, exempt);
            if (!minted) return false;
            backing->clone_cursor = minted;
            backing = minted;
        }
        flags = VMA_FLAG_COW;
        break;
    case BURROW_TYPE_FILE:
        // Shared, not cloned -- see the header. A writable FILE VMA cannot exist
        // (REVENANT's dispatch gate admits only non-writable segments, and a FILE
        // ceiling never carries WRITE), so this is a fail-closed check on an
        // impossible shape rather than a live path.
        if (vma_prot_max(src_vma) & VMA_PROT_WRITE) return false;
        break;
    case BURROW_TYPE_ANON:
        // Eager anon is ONE indivisible buddy block, so there is no per-page
        // ownership for a break to take and a WRITABLE one cannot be COW-forked:
        // refuse the fork whole rather than hand the child the wrong sharing
        // semantics. But one that can NEVER be written has nothing to break, so
        // it is shared outright, exactly as read-only FILE text above is.
        //
        // "Can never be written" is the CEILING, not the current prot (B-1a):
        // a mapping minted RW and protected down to R can be raised back by
        // either side, and a share of it would then be one address space's
        // writes landing in another's -- the I-44 violation. So the test is on
        // vma_prot_max, which nothing raises.
        //
        // This is not a corner case, it is EVERY PROC (#136). The vDSO clock page
        // is a single kernel-owned eager-anon page mapped VMA_PROT_READ (ceiling
        // R) into every address space by exec_map_vdso, so without this arm
        // addrspace_clone refuses every REAL fork and succeeds only on the
        // synthetic spaces the unit tests build for themselves.
        // Nor may anything write it past the mapping, a share's guest or an I/O ring.
        if ((vma_prot_max(src_vma) & VMA_PROT_WRITE) || backing->written_past) return false;
        // The other such block is an executable segment no file page can back, which
        // its space paid for (exec_segment_whole). The child holds it as well, after
        // the parent has gone too: it pays the same, as for its COW pages below. The
        // clock page is the kernel's. A protect or an unmap may have cut the block, and it
        // is paid for once, with the first piece.
        if (backing != vdso_clock_burrow()) {
            flags = VMA_FLAG_WHOLE;
            if (vma_clone_first(src_vma)) whole = (u32)burrow_backing_pages(backing->size);
        }
        break;
    case BURROW_TYPE_ANON_SHARED:
        // Votes 117 + 119 (ARCH 28 I-44): shared, writable or not -- sharing
        // IS this Burrow's contract, so the child maps the same Burrow and a
        // write by either side is the other's. No COW routing (the flags stay
        // the ceiling alone, so the child's writes go straight to the page) and
        // a stake that does not pay (the child is not the payer: its leaves are charged to
        // it at fault, the mints to the payer). Nothing is charged here: the
        // child holds no page until it faults one, and a fault is where the
        // charge is decided and can fail clean. vma_insert_in counts the
        // mapping in dst->shared_maps, which puts the child in the share
        // family after the loop (vote 122).
        break;
    default:
        // MMIO and DMA (I-5 / I-34 hardware). Refused whatever the prot: mapping
        // a device window into a second Proc is an authority transfer, not a
        // memory copy, and read-only does not make it one.
        return false;
    }

    struct Vma *nv = vma_alloc_clone(src_vma, backing);
    if (!nv) {
        // The SOURCE's cursor, not `backing`'s: `backing` was rebound to the
        // clone above, so clearing through it wrote the clone's own (already
        // NULL) slot and left the source naming a Burrow the unref frees. The
        // sweep in addrspace_clone masked it (audit F3).
        if (minted) { src_vma->burrow->clone_cursor = NULL; burrow_unref(minted); }
        return false;
    }
    // The child's mapping inherits the parent's CEILING (vma_alloc set it to the
    // current prot, which may be lower after a protect), plus the COW routing or what the
    // child paid.
    nv->flags = flags | (src_vma->flags & VMA_FLAG_MAX_MASK);
    if (vma_insert_after_in(dst, exempt, nv, *tail) != 0) {
        vma_free(nv);                   // symmetric: releases the mapping ref
        if (minted) { src_vma->burrow->clone_cursor = NULL; burrow_unref(minted); }
        return false;
    }
    *tail = nv;

    if (whole) {
        spin_lock(&dst->lock);
        bool charged = addrspace_charge_pages(dst, whole, exempt);
        spin_unlock(&dst->lock);
        if (!charged) return false;     // the count goes with the space
    }

    if (minted) {
        // The child maps these pages too, so it counts them too (the Linux RSS
        // reading -- see the header on why over-counting here is the safe
        // direction), and it holds a MIRROR of the node pages that index them,
        // which its own takes will refund (pagemap_take uncharges the nodes it
        // empties) -- so the charge is the footprint, pages PLUS nodes, or the
        // child later refunds what it never paid and its count walks below the
        // truth. The pool is not charged here: it is physical, the mirror's
        // node pages paid it as they were allocated, and the shared data pages
        // it already counts once (audit F5: a fork costs the pool only its
        // nodes). Read BEFORE dropping the construction handle, purely so the
        // two operations cannot be reordered by a later edit into a read of a
        // Burrow whose only remaining ref is the mapping.
        u32 footprint = burrow_lazy_footprint(minted);
        burrow_unref(minted);           // handle_count -> 0; the mapping keeps it
        if (footprint > 0) {
            spin_lock(&dst->lock);
            bool charged = addrspace_charge_pages(dst, footprint, exempt);
            spin_unlock(&dst->lock);
            if (!charged) return false; // over cap -> the fork fails, not the break
        }
    }
    return true;
}

struct AddrSpace *addrspace_clone(struct AddrSpace *src, bool exempt) {
    if (!src) return NULL;

    // I-32 (A): a cloned space inherits the SOURCE space's cap. fork gives
    // the child a copy of the parent's address space, so it must give it the
    // same bound -- deriving it from the child Proc instead would let a fork
    // silently widen or narrow what the parent was actually running under.
    struct AddrSpace *dst = addrspace_alloc(src->page_budget);
    if (!dst) return NULL;

    // src->lock across all three phases: a peer thread of the forking Proc can be
    // in userland_demand_page right now, and it holds exactly this lock.
    // It is let go only before phase 1, while the long part of that goes in pieces.
    if (!copy_begin(src)) {
        addrspace_unref(dst);
        return NULL;
    }

    // PHASE 1 -- drop the parent's own installed PTEs for every COW range, BEFORE
    // anything is shared. They are WRITABLE (the VMA is), so leaving one in place
    // while the child holds a share of the page behind it would let the parent
    // write into the child's memory: the I-44 violation.
    //
    // THE ORDER IS THE WHOLE SAFETY ARGUMENT, and holding src->lock is not a
    // substitute for it (#134). The lock only reaches a peer that FAULTS. A peer
    // holding an already-installed writable PTE stores in hardware -- no fault, no
    // kernel entry, no lock -- so with the uninstall AFTER the snapshot there is a
    // window, lasting the rest of the clone, in which the child already holds a
    // share of a page the parent can still write, silently. Uninstalling first
    // closes it by construction: once the PTE is gone the peer MUST fault, and
    // faulting needs this lock. Zero window, and it is Linux's own structure (it
    // write-protects each PTE under the PTL it copies it under).
    //
    // The flag is deliberately NOT set here -- see phase 3.
    //
    // Uninstalling rather than write-protecting costs one extra fault per page and
    // needs no new MMU primitive. The clear issues the TLBI per page, so a peer
    // already running on another CPU cannot keep using a cached writable
    // translation either. It allocates nothing and cannot fail, which is what
    // lets it run ahead of the decision to commit. The KEEP-TABLES form (B-1a'
    // audit F9): the parent re-faults every leaf cleared here, so its tables stay
    // linked -- empty, still charged -- for the re-installs to find; reclaiming
    // them made every break of a forked page free and rebuild the whole path
    // (Linux keeps the parent's tables across fork as well).
    for (struct Vma *v = src->vmas; v; v = v->next) {
        if (!vma_is_cow(v)) continue;
        mmu_uninstall_user_range_keep_tables(src, v->vaddr_start, v->vaddr_end);
    }

    // PHASE 2 -- build the child. The only phase that can fail.
    bool ok = true;
    struct Vma *tail = NULL;
    for (struct Vma *v = src->vmas; v && ok; v = v->next)
        ok = clone_one_vma(dst, exempt, v, &tail);

    // B-1a: retire the per-Burrow dedupe cursors clone_one_vma parked, on every
    // outcome, while src->lock still excludes the next clone of this space. A
    // cursor that outlived the clone would name a Burrow the failed child's
    // drain may already have freed. So would the twin of a stake.
    for (struct Vma *v = src->vmas; v; v = v->next) {
        if (vma_is_cow(v)) v->burrow->clone_cursor = NULL;
        vma_clone_done(v);
    }

    // Vote 122 (I-39; DEBUG-FS-DESIGN 3.4): a child that maps shared anonymous
    // memory is in its parent's share family -- the parent's own, or a new one
    // the publication links the parent to. A concurrent publication may be
    // linking src right now (it writes src->family without this lock): read
    // NULL, this child gets a new family that its own publication moves onto
    // src's; read a family, src holds a reference to it for its life, so the
    // get below cannot meet a dead one. The child is unpublished, so its
    // pointer needs no lock; a failed fork's last unref drops the reference
    // with the space.
    if (ok && dst->shared_maps) {
        struct ShareFamily *f = __atomic_load_n(&src->family, __ATOMIC_ACQUIRE);
        if (f) share_family_get(f);
        else   f = share_family_new();
        if (f) dst->family = f;
        else   ok = false;          // OOM: the fork fails whole
    }

    // PHASE 3 -- flag the parent, on success only, so a FAILED fork leaves it
    // semantically intact: unflagged, so the faults phase 1 just cost it install
    // WRITABLE exactly as before, and it never learns a fork was attempted. (That
    // is why the flag could not join phase 1 despite both touching the parent: the
    // uninstall is recoverable by re-faulting, the flag is not -- VMA_FLAG_COW is
    // never cleared.)
    if (ok) {
        for (struct Vma *v = src->vmas; v; v = v->next)
            if (vma_is_cow(v)) v->flags |= VMA_FLAG_COW;
    }

    copy_end(src);

    if (!ok) {
        // Discard the partial child WHOLESALE: the last unref drains its VMA list,
        // which drops every mapping ref, which frees every Burrow this call
        // cloned, which puts back every COW share it took. Nothing needs a
        // bespoke unwind -- which is why every failure above simply returns false.
        addrspace_unref(dst);
        return NULL;
    }
    return dst;
}

// =============================================================================
// The I-32 counter mechanics (see the header for the policy/mechanics split).
// =============================================================================
//
// All six are CAS loops, so they are correct with NO lock held.
//
// They used to be plain load-decide-store pairs, carrying a comment that said
// "every one of these runs under as->lock, which is what makes the caps EXACT".
// That was true of every uncharge site this file inherited, and false of the
// one that arrived when the uncharge moved to where the pages actually FREE: a
// Loom's ring pages are released by loom_free, reached from
// handle_close/handle_table_free, which hold no such lock -- so a sibling
// thread's SYS_BURROW_ATTACH can interleave between the load and the store and
// lose one of the two updates. A multi-threaded Proc closing a Loom while
// another thread attaches is the ordinary Go shape, not a corner.
//
// L-1 made it worse rather than better: the counters now live on the SHARED
// AddrSpace, so under RFMEM the interleaving is between PROCS, not merely
// between threads of one.
//
// A lost update does not announce itself in either direction. A lost charge
// deflates the counter and the address space escapes its cap; a lost uncharge
// inflates it and the address space can never allocate again, permanently,
// with no error anywhere that names the cause.
//
// What the CAS does NOT buy, deliberately: the cap decision may still
// overshoot. Two concurrent charges from outside any lock can both pass the
// check and both land, bounded by the smaller charge. That is the documented
// I-32 tolerance -- a floor, not an exact accountant -- and reaching for a lock
// to make it exact is what produced the stale comment above. No update is ever
// LOST, which is the property an accounting bound cannot do without;
// exactness is not.
//
// Two properties every loop below must keep:
//   - RE-DECIDE, don't re-store. A failed CAS writes the observed value back
//     into `cur`, and the next iteration must re-run the cap decision against
//     it. A loop that retries only the store lets a raced charge land over cap.
//   - The uncharge clamp is recomputed INSIDE the loop. Hoisting it would let
//     the CAS eventually succeed writing a value derived from a stale read --
//     the same lost update wearing a CAS.
//
// The uncharges clamp at 0 rather than wrapping -- every uncharge pairs with a
// charge, so a wrap would mean the pairing is already broken, and silently
// producing a 4-billion-page counter would hide it.

bool addrspace_charge_table(struct AddrSpace *as, bool exempt) {
    if (!addrspace_charge_pages(as, 1, exempt)) return false;
    __atomic_add_fetch(&as->pgtable_pages, 1, __ATOMIC_RELAXED);
    return true;
}

static u64 g_addrspace_overrefunds;

static void addrspace_overrefund(void) {
    __atomic_fetch_add(&g_addrspace_overrefunds, 1u, __ATOMIC_RELAXED);
}

u64 addrspace_overrefunds(void) {
    return __atomic_load_n(&g_addrspace_overrefunds, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
// One exchange, so a count landing on another CPU between a read and a clear
// is not lost.
u64 addrspace_overrefunds_take_for_test(void) {
    return __atomic_exchange_n(&g_addrspace_overrefunds, 0u, __ATOMIC_RELAXED);
}

// Takes back n counts and no more -- floored, never wrapped -- so a count the
// caller did not make stays for the runner to report.
void addrspace_overrefunds_forgive_for_test(u64 n) {
    u64 cur = __atomic_load_n(&g_addrspace_overrefunds, __ATOMIC_RELAXED);
    for (;;) {
        u64 nv = (cur >= n) ? cur - n : 0;
        if (__atomic_compare_exchange_n(&g_addrspace_overrefunds, &cur, nv, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return;
    }
}
#endif

void addrspace_uncharge_table(struct AddrSpace *as) {
    if (!as) return;
    addrspace_uncharge_pages(as, 1);
    u32 cur = __atomic_load_n(&as->pgtable_pages, __ATOMIC_RELAXED);
    for (;;) {
        if (cur == 0) { addrspace_overrefund(); return; }
        if (__atomic_compare_exchange_n(&as->pgtable_pages, &cur, cur - 1, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return;
    }
}

bool addrspace_charge_file(struct AddrSpace *as, bool exempt) {
    if (!addrspace_charge_pages(as, 1, exempt)) return false;
    __atomic_add_fetch(&as->file_pages, 1, __ATOMIC_RELAXED);
    return true;
}

void addrspace_uncharge_file(struct AddrSpace *as, u32 npages) {
    if (!as || npages == 0) return;
    addrspace_uncharge_pages(as, npages);
    u32 cur = __atomic_load_n(&as->file_pages, __ATOMIC_RELAXED);
    for (;;) {
        u32 nv = (cur >= npages) ? cur - npages : 0;
        if (__atomic_compare_exchange_n(&as->file_pages, &cur, nv, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            if (cur < npages) addrspace_overrefund();
            return;
        }
    }
}

bool addrspace_charge_pages(struct AddrSpace *as, u32 npages, bool exempt) {
    if (!as) return false;
    // B-1a': the machine-wide bound is not decided here -- the user pool is
    // physical, charged where the page is allocated (mm/phys.h). This counter
    // is the HOLDER count, under the space's own cap.
    u32 cur = __atomic_load_n(&as->page_count, __ATOMIC_RELAXED);
    for (;;) {
        if (npages > 0xFFFFFFFFu - cur)               // counter overflow (refuse)
            return false;
        // I-32 (A): the cap is this ADDRESS SPACE's own budget, seeded at
        // addrspace_alloc from the creating Proc's authorization -- the pool
        // by default (B-1a'), or whatever a parent narrowed it to -- NOT a
        // caller-supplied parameter (the rejected shape). Re-read inside the
        // loop: it is immutable today, but reading it here keeps the decision
        // and the CAS looking at one consistent state.
        if (!exempt && cur + npages > __atomic_load_n(&as->page_budget,
                                                      __ATOMIC_RELAXED))
            return false;                             // over cap -> caller -ENOMEM
        if (__atomic_compare_exchange_n(&as->page_count, &cur, cur + npages,
                                        true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            // Telemetry only; monotonic non-decreasing. A racing peer may make
            // this lag by one charge, which is acceptable for a high-water mark
            // and is why it is not part of the CAS above.
            u32 want = cur + npages;
            u32 peak = __atomic_load_n(&as->page_peak, __ATOMIC_RELAXED);
            while (want > peak &&
                   !__atomic_compare_exchange_n(&as->page_peak, &peak, want,
                                                true, __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED)) { }
            return true;
        }
    }
}

void addrspace_uncharge_pages(struct AddrSpace *as, u32 npages) {
    if (!as) return;
    u32 cur = __atomic_load_n(&as->page_count, __ATOMIC_RELAXED);
    for (;;) {
        u32 nv = (cur >= npages) ? cur - npages : 0;
        if (__atomic_compare_exchange_n(&as->page_count, &cur, nv,
                                        true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            if (cur < npages) addrspace_overrefund();
            return;
        }
    }
}

bool addrspace_charge_vma(struct AddrSpace *as, bool exempt) {
    if (!as) return false;
    u32 cur = __atomic_load_n(&as->vma_count, __ATOMIC_RELAXED);
    for (;;) {
        if (cur == 0xFFFFFFFFu) return false;         // counter saturation (refuse)
        if (!exempt && cur >= PROC_VMA_MAX)
            return false;                             // over cap -> vma_insert rejects
        if (__atomic_compare_exchange_n(&as->vma_count, &cur, cur + 1,
                                        true, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return true;
    }
}

void addrspace_uncharge_vma(struct AddrSpace *as) {
    if (!as) return;
    u32 cur = __atomic_load_n(&as->vma_count, __ATOMIC_RELAXED);
    for (;;) {
        u32 nv = (cur > 0) ? cur - 1 : 0;
        if (__atomic_compare_exchange_n(&as->vma_count, &cur, nv,
                                        true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            if (cur == 0) addrspace_overrefund();
            return;
        }
    }
}

bool addrspace_charge_shared_map(struct AddrSpace *as, u32 npages, bool exempt) {
    if (!as) return false;
    u32 cur = __atomic_load_n(&as->shared_map_pages, __ATOMIC_RELAXED);
    for (;;) {
        if (npages > 0xFFFFFFFFu - cur) return false; // counter overflow (refuse)
        if (!exempt && cur + npages > PROC_SHARED_MAP_MAX_PAGES)
            return false;                             // over cap -> the share fails clean
        if (__atomic_compare_exchange_n(&as->shared_map_pages, &cur, cur + npages,
                                        true, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return true;
    }
}

bool addrspace_charge_waterhole_map(struct AddrSpace *as, u32 npages, bool exempt) {
    if (!as) return false;
    u32 budget = __atomic_load_n(&as->page_budget, __ATOMIC_ACQUIRE);
    u32 cur    = __atomic_load_n(&as->shared_map_pages, __ATOMIC_RELAXED);
    if (!exempt && (npages > budget || cur > budget - npages)) return false;
    return addrspace_charge_shared_map(as, npages, exempt);
}

void addrspace_uncharge_shared_map(struct AddrSpace *as, u32 npages) {
    if (!as || !npages) return;
    u32 cur = __atomic_load_n(&as->shared_map_pages, __ATOMIC_RELAXED);
    for (;;) {
        u32 nv = (cur >= npages) ? cur - npages : 0;
        if (__atomic_compare_exchange_n(&as->shared_map_pages, &cur, nv,
                                        true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            if (cur < npages) addrspace_overrefund();
            return;
        }
    }
}

// Per-Proc VMA list — implementation (P3-Da / P3-Db).
//
// Sorted doubly-linked list of VMAs anchored at struct Proc.vmas.
// O(N) operations at v1.0; RB-tree is a Phase 5+ optimization.
//
// BURROW refcounting: vma_alloc takes a burrow_acquire_mapping (mapping_count
// ++); vma_free takes a burrow_release_mapping (mapping_count--). The dual-
// refcount lifecycle in burrow.c (handle_count + mapping_count) ensures the
// BURROW survives until both reach zero — see specs/burrow.tla.
//
// (Pre-P3-Db, the refcount-only ops were named burrow_map / burrow_unmap.
// They were renamed when the public burrow_map(Proc*, ...) entry point
// arrived.)
//
// Per ARCHITECTURE.md §16.

#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/thread.h>       // the test step counter keys on current_thread()
#include <thylacine/visibility.h>
#include <thylacine/vma.h>
#include <thylacine/burrow.h>
#include <thylacine/errno.h>     // B-1a: vma_reprotect_* report -T_E_*

#include "../arch/arm64/mmu.h"     // B-1a': the range detach's own PTE uninstall
#include "../mm/slub.h"

// =============================================================================
// State
// =============================================================================

static struct kmem_cache *g_vma_cache;
static struct kmem_cache *g_keyed_vma_cache;
static struct kmem_cache *g_stake_vma_cache;
static struct kmem_cache *g_stake_cache;
static u64 g_vma_allocated;
static u64 g_vma_freed;

// =============================================================================
// init
// =============================================================================

void vma_init(void) {
    if (g_vma_cache) extinction("vma_init called twice");

    g_vma_cache = kmem_cache_create("vma",
                                    sizeof(struct Vma),
                                    8,
                                    0);
    if (!g_vma_cache) extinction("kmem_cache_create(vma) returned NULL");
    g_keyed_vma_cache = kmem_cache_create("vma-keyed", sizeof(struct KeyedVma), 8, 0);
    if (!g_keyed_vma_cache) extinction("kmem_cache_create(vma-keyed) returned NULL");
    g_stake_vma_cache = kmem_cache_create("vma-stake", sizeof(struct StakeVma), 8, 0);
    if (!g_stake_vma_cache) extinction("kmem_cache_create(vma-stake) returned NULL");
    g_stake_cache = kmem_cache_create("stake", sizeof(struct Stake), 8, 0);
    if (!g_stake_cache) extinction("kmem_cache_create(stake) returned NULL");
}

// The descriptor's kind follows its Burrow, whose type, record and futex_id are set before
// anything can map it and stay as long as a mapping does; and whether anybody has a claim
// on it, which can come later. So a free asks the slab what it gives back.
static bool vma_is_keyed(const struct Vma *v) { return v->burrow && v->burrow->futex_id != 0; }
static bool has_stake(const struct Burrow *b) {
    return b && (b->type == BURROW_TYPE_ANON || b->payer_record);
}
static struct kmem_cache *vma_cache_for(struct Burrow *b) {
    if (b->futex_id != 0) return g_keyed_vma_cache;
    return has_stake(b) || retain_claimed(burrow_retainee(b)) ? g_stake_vma_cache : g_vma_cache;
}

// Where v keeps its claim; NULL in the small descriptor, which has no room for one.
static struct retain_hold **vma_hold_at(struct Vma *v) {
    return kmem_cache_of(v) == g_vma_cache ? NULL : &((struct StakeVma *)v)->hold;
}
static struct retain_hold *vma_hold(struct Vma *v) {
    struct retain_hold **at = vma_hold_at(v);
    return at ? *at : NULL;
}

// ---- A space's stake in a Burrow (struct Stake). NULL for a mapping that has none.

static struct Stake *stake_of(const struct Vma *v) {
    return has_stake(v->burrow) ? ((const struct StakeVma *)v)->stake : NULL;
}

static void stake_leave(struct Vma *v) {
    struct Stake *s = stake_of(v);
    if (!s) return;
    if (s->pieces == 0) extinction("stake_leave: a stake that no mapping has");
    if (--s->pieces == 0) kmem_cache_free(g_stake_cache, s);
}

static bool vma_last_piece(const struct Vma *v) { return stake_of(v)->pieces == 1; }

bool vma_clone_first(const struct Vma *v) { return !stake_of(v)->twin; }

void vma_clone_done(struct Vma *v) {
    struct Stake *s = stake_of(v);
    if (s) s->twin = NULL;
}

bool vma_pays(const struct Vma *v) {
    const struct Stake *s = stake_of(v);
    return s && s->pays;
}

// =============================================================================
// alloc / free
// =============================================================================

bool vma_args_ok(u64 vaddr_start, u64 vaddr_end, u32 prot,
                 const struct Burrow *burrow, u64 burrow_offset) {
    if (!burrow)         return false;

    if (vaddr_start >= vaddr_end) return false;
    if (vaddr_start & (PAGE_SIZE - 1)) return false;
    if (vaddr_end   & (PAGE_SIZE - 1)) return false;

    // W^X policy: reject W+X at the VMA layer too. This mirrors the
    // PTE-construction-time invariant + the ELF loader's rejection.
    // ARCH §28 I-12.
    if ((prot & VMA_PROT_WRITE) && (prot & VMA_PROT_EXEC)) return false;

    // RW-1 C-F3: reject write-without-read. AArch64 has no write-only AP, so a
    // W-only prot would map RW (readable) -- a rights/PTE mismatch the MMIO/DMA
    // syscalls already guard. Reject it here so the VMA prot matches the PTE.
    if ((prot & VMA_PROT_WRITE) && !(prot & VMA_PROT_READ)) return false;

    // I-36: a FILE page is I-cache synced by its Burrow's exec class, so an
    // executable mapping of a Burrow outside that class would fetch pages no
    // fill synced. A protect never adds X, so the constructor is the one gate.
    if (burrow->type == BURROW_TYPE_FILE && (prot & VMA_PROT_EXEC) &&
        !burrow->file_exec)
        return false;

    // B-1a' audit F3: the mapping must lie inside the Burrow. A VMA past the
    // Burrow's end would name slots its pagemap does not have, and the range
    // release walks the mapping's own slot bound -- refused here, at the one
    // constructor, rather than defended in every walker. Written so neither
    // term can overflow.
    u64 span = (u64)burrow->page_count << PAGE_SHIFT;
    if (burrow_offset > span)                          return false;
    if (vaddr_end - vaddr_start > span - burrow_offset) return false;
    return true;
}

#ifdef KERNEL_TESTS
static bool g_vma_refuse_for_test;
void vma_refuse_alloc_for_test(bool on) { g_vma_refuse_for_test = on; }
#endif

// `stake`: the one the new mapping shares, or NULL for one of its own.
static struct Vma *vma_make(u64 vaddr_start, u64 vaddr_end, u32 prot, struct Burrow *burrow,
                            u64 burrow_offset, struct Stake *stake) {
    if (!g_vma_cache) extinction("vma_alloc before vma_init");
    if (!vma_args_ok(vaddr_start, vaddr_end, prot, burrow, burrow_offset)) return NULL;

    // B-2b: execute-only exists only over a code Burrow (a sealed region,
    // SYS_JIT_CREATE_SEALED). Any other X-without-R -- a Linux PROT_EXEC mmap
    // through Vivarium, an ELF segment flagged PF_X alone -- maps R+X, as it
    // always has and as Linux does: those callers never asked for a page their
    // own loads would fault on.
    if ((prot & VMA_PROT_EXEC) && !(prot & VMA_PROT_READ) &&
        burrow->type != BURROW_TYPE_CODE)
        prot |= VMA_PROT_READ;

#ifdef KERNEL_TESTS
    if (g_vma_refuse_for_test) return NULL;
#endif
    struct kmem_cache *cache = vma_cache_for(burrow);
    struct Vma *v = kmem_cache_alloc(cache, KP_ZERO);
    if (!v) return NULL;
    if (has_stake(burrow)) {
        if (!stake) stake = kmem_cache_alloc(g_stake_cache, KP_ZERO);
        if (!stake) { kmem_cache_free(cache, v); return NULL; }
        stake->pieces++;
        ((struct StakeVma *)v)->stake = stake;
    }

    v->magic       = VMA_MAGIC;
    v->vaddr_start = vaddr_start;
    v->vaddr_end   = vaddr_end;
    v->prot        = prot;
    v->burrow         = burrow;
    v->burrow_offset  = burrow_offset;
    vma_set_prot_max(v, prot);   // the ceiling is the mint (vma.h: why not RW)
    // next/prev left NULL via KP_ZERO; vma_insert wires them.

    // P2-Fd contract: burrow_acquire_mapping increments mapping_count. The
    // VMA's existence in a Proc's list is an active mapping; we count
    // it against the BURROW's lifecycle. burrow_release_mapping'd when
    // vma_free runs. burrow_acquire_mapping is `void` — it cannot fail at
    // v1.0 (mapping_count saturates structurally per ARCH §28 I-7; if a
    // future overflow check is added it'd extinct internally).
    burrow_acquire_mapping(burrow);

    __atomic_fetch_add(&g_vma_allocated, 1u, __ATOMIC_RELAXED);
    return v;
}

struct Vma *vma_alloc(u64 vaddr_start, u64 vaddr_end, u32 prot,
                     struct Burrow *burrow, u64 burrow_offset) {
    return vma_make(vaddr_start, vaddr_end, prot, burrow, burrow_offset, NULL);
}

struct Vma *vma_alloc_clone(const struct Vma *v, struct Burrow *b) {
    struct Stake *s = b == v->burrow ? stake_of(v) : NULL;
    struct Vma *nv = vma_make(v->vaddr_start, v->vaddr_end, v->prot, b, v->burrow_offset,
                              s ? s->twin : NULL);
    if (nv && s) s->twin = stake_of(nv);
    return nv;
}

// A mapping of [lo, hi), which lies in `v`, in no list yet: a piece about to be cut from
// it. It re-derives its offset from the same (Burrow, offset) relation, so every address
// keeps its byte, and carries the flags whole -- the ceiling and the COW routing (the
// per-page share counts are per page, so a cut is sound for a forked mapping) -- and shares
// the claim. A guard's piece is a guard. Under as->lock, as the stake is.
static struct Vma *vma_alloc_piece(struct Vma *v, u64 lo, u64 hi) {
    struct Vma *piece = v->burrow
        ? vma_make(lo, hi, v->prot, v->burrow, v->burrow_offset + (lo - v->vaddr_start), stake_of(v))
        : vma_alloc_guard(lo, hi);
    if (!piece) return NULL;
    piece->flags = v->flags;
    struct retain_hold *h = vma_hold(v);
    if (h) {
        struct retain_hold **at = vma_hold_at(piece);
        if (!at) extinction("vma_alloc_piece: claimed memory in a mapping with no room for a claim");
        *at = retain_hold_get(h);
    }
    return piece;
}

struct Vma *vma_alloc_guard(u64 vaddr_start, u64 vaddr_end) {
    if (!g_vma_cache) extinction("vma_alloc_guard before vma_init");

    if (vaddr_start >= vaddr_end)       return NULL;
    if (vaddr_start & (PAGE_SIZE - 1))  return NULL;
    if (vaddr_end   & (PAGE_SIZE - 1))  return NULL;

#ifdef KERNEL_TESTS
    if (g_vma_refuse_for_test) return NULL;
#endif
    struct Vma *v = kmem_cache_alloc(g_vma_cache, KP_ZERO);
    if (!v) return NULL;

    v->magic         = VMA_MAGIC;
    v->vaddr_start   = vaddr_start;
    v->vaddr_end     = vaddr_end;
    v->prot          = 0;       // no R/W/X — every fault into it is rejected
    v->burrow        = NULL;    // no backing object: a guard owns no pages
    v->burrow_offset = 0;
    // next/prev left NULL via KP_ZERO; vma_insert wires them.

    // No burrow_acquire_mapping: a guard VMA has no BURROW and thus does
    // not participate in the BURROW dual-refcount lifecycle (specs/
    // burrow.tla). vma_free's burrow_release_mapping is guarded by
    // v->burrow != NULL, so the alloc/free pair stays balanced.

    __atomic_fetch_add(&g_vma_allocated, 1u, __ATOMIC_RELAXED);
    return v;
}

void vma_free(struct Vma *v) {
    if (!v)                     extinction("vma_free(NULL)");
    if (v->magic != VMA_MAGIC)  extinction("vma_free of corrupted/already-freed Vma");
    if (v->next || v->prev)     extinction("vma_free of Vma still in a list");

    // The mapping reference may be the Burrow's last (specs/burrow.tla). Nothing is
    // uncharged here: a caller that paid for the mapping settles that itself, or removes it
    // by the deferred form.
    // What is freed inline is under a lock that a claim may not be settled in: a piece that
    // was not needed is one of several, and burrow_unmap is for mappings without a claim.
    struct retain_hold *owed = NULL;
    retain_hold_drop(vma_hold(v), &owed);
    if (owed) extinction("vma_free of a mapping whose claim ends with it");
    if (v->burrow) {
        stake_leave(v);
        (void)burrow_release_mapping_freed(v->burrow);
        v->burrow = NULL;
    }

    kmem_cache_free(kmem_cache_of(v), v);
    __atomic_fetch_add(&g_vma_freed, 1u, __ATOMIC_RELAXED);
}

// D-3c F1: the deferred twin of vma_free. Drops the mapping ref via
// burrow_release_mapping_settled_deferred (which does NOT free, and settles
// `payer`'s charge record in the same hold when the drop qualifies -- AS-R9),
// frees the Vma struct, and adds what is left to *dead, which the caller finishes
// AFTER dropping as->lock -- the FILE arm's spoor_clunk may sleep, and a sleeping
// free under a spinlock is the lock-across-sleep extinction. It answers whether
// this drop was the Burrow's last, for the I-32 uncharge (which stays under the lock -- only
// the physical free moves out). `payer` is the exact AddrSpace
// incarnation that paid, or NULL to settle nothing (vma_free_deferred), and
// `last` says that no other mapping of it names the Burrow;
// *out_refund is the pages to refund outside the Burrow's leaf lock (the caller
// still holds as->lock), nonzero only when this drop qualified.
static bool vma_free_settled_deferred(struct Vma *v, const struct AddrSpace *payer, bool last,
                                      struct vma_dead *dead, u32 *out_refund) {
    if (out_refund) *out_refund = 0;
    if (!v)                     extinction("vma_free(NULL)");
    if (v->magic != VMA_MAGIC)  extinction("vma_free of corrupted/already-freed Vma");
    if (v->next || v->prev)     extinction("vma_free of Vma still in a list");

    struct Burrow *to_free = NULL;
    bool freed = false;       // an image that the cache should let go is alive
    if (v->burrow) {
        stake_leave(v);
        to_free = burrow_release_mapping_settled_deferred(
            v->burrow, payer, last, (v->flags & VMA_FLAG_WHOLE) != 0, out_refund);
        freed = to_free && burrow_handle_count(to_free) == 0;
        v->burrow = NULL;
    }
    if (to_free) {
        to_free->deferred_free_next = dead->burrows;
        dead->burrows = to_free;
    }
    retain_hold_drop(vma_hold(v), &dead->owed);

    kmem_cache_free(kmem_cache_of(v), v);
    __atomic_fetch_add(&g_vma_freed, 1u, __ATOMIC_RELAXED);
    return freed;
}

bool vma_free_deferred(struct Vma *v, struct vma_dead *dead) {
    return vma_free_settled_deferred(v, NULL, false, dead, NULL);
}

void vma_dead_finish(struct vma_dead *dead) {
    struct vma_dead now = *dead;
    *dead = (struct vma_dead){ 0 };
    burrow_free_deferred(now.burrows);
    retain_settle_owed(now.owed);
}

u32 vma_shared_in_pages(const struct Vma *v) {
    if (!(v->flags & VMA_FLAG_SHARED_IN)) return 0;
    if (v->burrow && v->burrow->type == BURROW_TYPE_WATERHOLE)
        return (u32)v->burrow->page_count;
    return (u32)((v->vaddr_end - v->vaddr_start) / PAGE_SIZE);
}

// =============================================================================
// Sorted-list operations
// =============================================================================

// True iff [a, b) overlaps [c, d). Both half-open intervals.
static inline bool ranges_overlap(u64 a, u64 b, u64 c, u64 d) {
    return a < d && c < b;
}

#ifdef KERNEL_TESTS
int vma_insert(struct Proc *p, struct Vma *v) {
    if (!p) extinction("vma_insert(NULL)");
    return vma_insert_in(p->as, proc_resource_exempt(p), v);
}
#endif // KERNEL_TESTS

// A Vma is in as's list exactly when both of its links agree: its predecessor
// points at it (or, for the first mapping, the list head does), and its successor
// points back. A removed or never-inserted Vma has no links and is not the head,
// so the links alone cannot tell the SOLE mapping from an unlinked one. Exact for
// a Vma that is in as's list or in none; one linked into ANOTHER space reads
// unlinked only when it is that space's head, so a caller names the space it
// found the Vma in, not a Proc's current one (an exec can swap it between).
VISIBLE_IF_KERNEL_TESTS
bool vma_linked_in(const struct AddrSpace *as, const struct Vma *v) {
    if (v->prev ? v->prev->next != v : as->vmas != v) return false;
    return !v->next || v->next->prev == v;
}

static void vma_insert_check(const struct AddrSpace *as, const struct Vma *v) {
    if (!as || !v)               extinction("vma_insert_in(NULL)");
    if (v->magic != VMA_MAGIC)   extinction("vma_insert of corrupted Vma");
    // The head test catches the sole mapping, whose links are both NULL: the
    // overlap check would reject it as overlapping itself, and the caller would
    // free it with the head still pointing at it.
    if (v->next || v->prev || as->vmas == v)
        extinction("vma_insert of already-linked Vma");
    addrspace_check_change(as);
}

#ifdef KERNEL_TESTS
u64 g_vma_insert_steps_for_test;
u64 g_vma_lookup_steps_for_test;
struct Thread *g_vma_insert_steps_owner_for_test;
static void vma_lookup_step(void) {
    if (g_vma_insert_steps_owner_for_test == current_thread()) g_vma_lookup_steps_for_test++;
}
#else
static inline void vma_lookup_step(void) {}
#endif

// Whether taking `v` out of the list is all that taking it out of the space is: no futex list
// names it, and no record of the space is owed anything (vma_remove_in). By the type, since a
// long unmap asks it of every mapping and futex_id is in another cache line of the Burrow;
// vma_keyed_link stops at a type with a futex_id that is missing here.
static bool vma_in_list_alone(const struct Vma *v) {
    if (!v->burrow) return true;
    const enum burrow_type type = v->burrow->type;
    return type != BURROW_TYPE_ANON_SHARED && type != BURROW_TYPE_WATERHOLE;
}

// The keyed list has no order. Its head is read without the lock (torpor_key_of), so
// it is stored whole.
static void vma_keyed_link(struct AddrSpace *as, struct Vma *v) {
    if (vma_in_list_alone(v))
        extinction("vma_keyed_link: a type with futexes of its own that vma_in_list_alone does not name");
    struct KeyedVma *k = (struct KeyedVma *)v;
    k->kprev = NULL;
    k->knext = as->keyed;
    if (k->knext) k->knext->kprev = k;
    __atomic_store_n(&as->keyed, k, __ATOMIC_RELAXED);
}
static void vma_keyed_unlink(struct AddrSpace *as, struct Vma *v) {
    struct KeyedVma *k = (struct KeyedVma *)v;
    if (k->kprev ? k->kprev->knext != k : as->keyed != k)
        extinction("vma_remove_in: a keyed mapping that its space's list does not hold");
    if (k->knext) k->knext->kprev = k->kprev;
    if (k->kprev) k->kprev->knext = k->knext;
    else          __atomic_store_n(&as->keyed, k->knext, __ATOMIC_RELAXED);
    k->knext = k->kprev = NULL;
}

// The link half of an insert: prev is the last mapping below v (NULL: v becomes
// the head), cur its successor, and v overlaps neither.
static int vma_link_in(struct AddrSpace *as, bool exempt, struct Vma *v,
                       struct Vma *prev, struct Vma *cur) {
    // I-32 FOURTH axis (overcommit, ARCH §6.5): bound live VMAs — the DoS a free
    // SYS_BURROW_ATTACH_LAZY reservation (uncharged at attach) would otherwise open.
    // Checked AFTER the overlap check (so a rejected overlap doesn't consume the
    // budget) and BEFORE the list mutation (so a cap-hit installs nothing). A non-TCB
    // address space at PROC_VMA_MAX is rejected here as -T_E_NOMEM (an overlap is
    // -1: the cap is a resource refusal, reportable as one -- B-1a' audit F18; the
    // caller vma_frees the rejected Vma either way). The charge requires as->lock — every
    // vma_insert caller holds it (attach / share under as->lock; the exec load path
    // and the fork build a detached address space no other thread can reach). Paired by
    // addrspace_uncharge_vma in vma_remove_in. Charges nothing on failure, so no
    // rollback is needed on the rejected path.
    if (!addrspace_charge_vma(as, exempt)) return -(int)T_E_NOMEM;

    // Insert v between prev and cur.
    v->prev = prev;
    v->next = cur;
    if (prev) prev->next = v;
    else      as->vmas   = v;
    if (cur)  cur->prev  = v;
    // Vote 122 (DEBUG-FS-DESIGN 3.4): the count the share family's join reads,
    // paired with vma_remove_in's decrement (a linked Vma's Burrow never changes).
    // Written under as->lock; read without it, so stored whole.
    if (v->burrow && v->burrow->type == BURROW_TYPE_ANON_SHARED)
        __atomic_store_n(&as->shared_maps, as->shared_maps + 1u, __ATOMIC_RELAXED);
    if (vma_is_keyed(v)) vma_keyed_link(as, v);

    // ARCH 6.5, the merge's ONE BIAS, recorded when a mapping becomes real: a
    // VMA allocated and then refused never names its Burrow's bias.
    if (v->burrow) burrow_lazy_bind_va0(v->burrow, v->vaddr_start - v->burrow_offset);
    return 0;
}

int vma_insert_in(struct AddrSpace *as, bool exempt, struct Vma *v) {
    vma_insert_check(as, v);

    // Walk the sorted list to find:
    //   - The insertion point (last node with start < v->start).
    //   - Any overlap with existing VMAs.
    struct Vma *prev = NULL;
    struct Vma *cur  = as->vmas;
    while (cur) {
#ifdef KERNEL_TESTS
        if (g_vma_insert_steps_owner_for_test == current_thread())
            g_vma_insert_steps_for_test++;
#endif
        if (cur->magic != VMA_MAGIC) extinction("vma_insert: corrupted list entry");
        if (ranges_overlap(v->vaddr_start, v->vaddr_end,
                           cur->vaddr_start, cur->vaddr_end)) {
            return -1;            // overlap rejected
        }
        if (cur->vaddr_start >= v->vaddr_end) break;     // first node past v
        prev = cur;
        cur  = cur->next;
    }
    return vma_link_in(as, exempt, v, prev, cur);
}

// Only the cursor and its successor are compared, and that is exact: the list is
// sorted and disjoint, so every mapping before prev ends before prev starts and
// every one after prev's successor starts after it.
int vma_insert_after_in(struct AddrSpace *as, bool exempt, struct Vma *v, struct Vma *prev) {
    vma_insert_check(as, v);
    if (prev && (prev->magic != VMA_MAGIC || !vma_linked_in(as, prev)))
        extinction("vma_insert_after_in: the cursor is not in this space");
    struct Vma *cur = prev ? prev->next : as->vmas;
    if (cur && cur->magic != VMA_MAGIC) extinction("vma_insert: corrupted list entry");
    if (prev && prev->vaddr_end > v->vaddr_start) return -1;
    if (cur  && cur->vaddr_start < v->vaddr_end)  return -1;
    return vma_link_in(as, exempt, v, prev, cur);
}


void vma_retain_in(struct AddrSpace *as, u64 vaddr, const struct Burrow *b,
                   struct retain_hold *h) {
    if (!h) return;
    struct Vma *v = vma_lookup_in(as, vaddr);
    struct retain_hold **at = v ? vma_hold_at(v) : NULL;
    if (!at || *at || v->vaddr_start != vaddr || v->burrow != b)
        extinction("vma_retain_in: not the mapping the caller just made");
    *at = h;
}

void vma_remove_in(struct AddrSpace *as, struct Vma *v) {
    if (!as || !v)               extinction("vma_remove_in(NULL)");
    if (v->magic != VMA_MAGIC)   extinction("vma_remove_in of corrupted Vma");
    // A second remove of the same Vma would take the no-predecessor arm and wipe
    // the whole list head, and the clamp-safe uncharge below would hide it.
    if (!vma_linked_in(as, v))   extinction("vma_remove_in of a Vma not linked in this address space");
    addrspace_check_change(as);

    // Votes 120 + 122 (DEBUG-FS-DESIGN 3.4): shared memory debugged through
    // another member of the share family taints every member image that
    // holds it, and the taint outlives the mapping, so it goes into this
    // space's record before the count that lets the join read the family
    // drops. The join reads both without this lock, the count first with
    // acquire: the release store orders the fold before the drop, so it sees
    // the mapping or the fold, never neither. The family pointer may be
    // written by a publication right now; NULL folds nothing, and the family
    // it is about to become holds nothing yet but the parent's own.
    //
    // The fold owes a stamp only for bytes this space could have read, and
    // what orders the two is not this lock (the stamp takes another): a
    // debugger writes a target only while it holds it stopped, a stop needs
    // the debug owner, and the attach stamps the target's family before it
    // takes the slot, so the stamp happens before any write it covers. The
    // fence orders every earlier access of this CPU -- among them a user load
    // that read such a write -- before the family and taint reads below, so
    // they see the stamp (message passing; audit round 38 F4). The range's
    // uninstall, a broadcast TLBI and DSB, gives the same order today; the
    // fence makes the fold hold without relying on its caller's order.
    struct Burrow *sb = v->burrow;
    if (sb && sb->type == BURROW_TYPE_ANON_SHARED) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        struct ShareFamily *f = __atomic_load_n(&as->family, __ATOMIC_ACQUIRE);
        if (f)
            __atomic_fetch_or(&as->guards_ever,
                              __atomic_load_n(&f->guards, __ATOMIC_ACQUIRE)
                                  & PROC_FLAG_DEBUG_TAINTED,
                              __ATOMIC_RELAXED);
        if (as->shared_maps == 0) extinction("vma_remove_in: shared mapping count underflow");
        __atomic_store_n(&as->shared_maps, as->shared_maps - 1u, __ATOMIC_RELEASE);
    }
    if (vma_is_keyed(v)) vma_keyed_unlink(as, v);

    if (v->prev) v->prev->next = v->next;
    else         as->vmas      = v->next;
    if (v->next) v->next->prev = v->prev;

    v->next = NULL;
    v->prev = NULL;

    // I-32: out of the list, so out of the live-VMA count, though a long unmap may
    // free its slab slot later (burrow_unmap_ahead bounds those) (pairs
    // with the charge in vma_insert_in). Under as->lock (every vma_remove_in caller
    // holds it: detach / share teardown; vma_drain at proc_free is single-threaded).
    // Clamp-safe.
    addrspace_uncharge_vma(as);
}

struct Vma *vma_lookup(struct Proc *p, u64 vaddr) {
    if (!p) return NULL;
    return vma_lookup_in(p->as, vaddr);
}

// =============================================================================
// B-1a': the range detach, and the MAP_FIXED replace over it (vma.h has the
// contracts; specs/capacity.tla the accounting law they keep).
// =============================================================================

void vma_paid_whole_in(struct AddrSpace *as, u64 vaddr) {
    struct Vma *v = vma_lookup_in(as, vaddr);
    if (!v || !v->burrow || v->burrow->type != BURROW_TYPE_ANON)
        extinction("vma_paid_whole_in: no eager block is mapped there");
    v->flags |= VMA_FLAG_WHOLE;
}

// An eager block `v` maps that this space may have paid for.
static bool vma_eager(const struct Vma *v) {
    return v->burrow && v->burrow->type == BURROW_TYPE_ANON &&
           !(v->flags & VMA_FLAG_SHARED_IN);
}

static bool leaves_cost(const struct Vma *v);
static bool may_leave(const struct Vma *v);

// What a detach of [vaddr, vaddr+length) will do, once nothing can refuse it.
struct detach_plan {
    struct Vma *first;      // the lowest mapping in the range, NULL for none
    struct Vma *piece;      // the tail of a mapping cut in its middle, allocated
    struct Vma *last_whole; // the last mapping that goes whole, or NULL
    u32         whole;      // how many go whole; no other is between two of them
    bool        counted;    // some leaf in the range is counted by its mapping's kind
    bool        alike;      // each that goes whole may leave, and is in the list alone
};

// Decides every refusal and changes nothing.
static int detach_decide_in(struct AddrSpace *as, bool exempt, u64 vaddr, u64 length,
                            u32 extra_vmas, struct detach_plan *plan) {
    *plan = (struct detach_plan){ .alike = true };
    if (!as)                                            return -(int)T_E_INVAL;
    if (length == 0)                                    return -(int)T_E_INVAL;
    if (vaddr  & (PAGE_SIZE - 1))                       return -(int)T_E_INVAL;
    if (length & (PAGE_SIZE - 1))                       return -(int)T_E_INVAL;
    u64 end = vaddr + length;
    if (end < vaddr)                                    return -(int)T_E_INVAL;
    if (end > USER_VA_TOP)                              return -(int)T_E_INVAL;

    // One scan from the head, then successors: the list is sorted (B-1a audit F2).
    struct Vma *first = vma_next_overlap_in(as, vaddr, end);
    struct Vma *last = first;
    u32 whole_n = 0;
    for (struct Vma *v = first; v && v->vaddr_start < end; v = v->next) {
        if (v->magic != VMA_MAGIC)
            extinction("vma_detach_range: corrupted list entry");
        bool whole = v->vaddr_start >= vaddr && v->vaddr_end <= end;
        if (v->burrow) {
            if (v->burrow->magic != VMO_MAGIC)          return -(int)T_E_ACCES;
            // I-42: a CODE region is a PAIR of aliases over one charge, and
            // this path has no concept of the pair. Detaching one alias would
            // refund the charge once per alias (a bound a CAP_JIT holder can
            // drive to zero is not a bound) and orphan its peer (SYS_JIT_DESTROY
            // then refuses it). The JIT syscalls own that lifetime.
            if (v->burrow->type == BURROW_TYPE_CODE)    return -(int)T_E_ACCES;
        }
        if ((v->flags & VMA_FLAG_SHARED_IN) && !whole)  return -(int)T_E_ACCES;
        if (whole) {
            whole_n++;
            plan->last_whole = v;
            if (!may_leave(v) || !vma_in_list_alone(v)) plan->alike = false;
        }
        if (leaves_cost(v)) plan->counted = true;
        last = v;
    }
    // Only a range strictly inside ONE mapping adds a mapping (its tail); every
    // other shape trims or removes. The count is stable under as->lock, so the
    // inserts that follow cannot fail once the headroom -- for the piece AND
    // for whatever the caller inserts next -- clears against the count AFTER
    // the removals.
    bool middle = first && first == last &&
                  first->vaddr_start < vaddr && first->vaddr_end > end;
    u32 adding = (middle ? 1u : 0u) + extra_vmas;
    if (!exempt && adding) {
        u32 cnt = __atomic_load_n(&as->vma_count, __ATOMIC_RELAXED);
        if (cnt - whole_n + adding > PROC_VMA_MAX)      return -(int)T_E_NOMEM;
    }
    // Asked after the headroom: a caller with a mapping of its own to insert needs a slot for
    // it in free space most of all, where nothing goes to make room.
    if (!first)                                         return 0;
    struct Vma *piece = NULL;
    if (middle) {
        piece = vma_alloc_piece(first, end, first->vaddr_end);
        if (!piece)                                     return -(int)T_E_NOMEM;
    }
    plan->first = first;
    plan->piece = piece;
    plan->whole = whole_n;
    return 0;
}

// A mapping that is in no list goes for good. What that leaves for the unlock is added to
// *dead: its Burrow, when it is dead or an image the cache should let go, and its claim.
static void vma_go_in(struct AddrSpace *as, bool settles, struct Vma *v, struct vma_dead *dead) {
    // Lent memory is counted for as long as it is held (burrow_share_into).
    addrspace_uncharge_shared_map(as, vma_shared_in_pages(v));
    // The eager-ANON refund (#130/#131): the charge RECORD says who
    // paid, or the mapping's flag does, never the region's shape. Refunded
    // iff this drop actually freed the pages -- a Loom ring, a registered
    // buffer and a Weft share each hold a handle_count ref that can outlive
    // the mapping -- or the region survives only in ANOTHER space, which
    // this one can no longer reach and whose eventual last drop has no way
    // to name the payer. Alive on one of this Proc's OWN claims, another
    // piece of the mapping first of all, the record is left in place for
    // that claim's drop to settle.
    //
    // AS-R9: the decision is the DROP's, taken under the Burrow's lock
    // (burrow_release_mapping_settled_deferred), not this function's
    // across three separate acquisitions. The Burrow is therefore never
    // dereferenced after this mapping's ref is gone -- which is what the
    // old claim/restore pair did, and a concurrent final drop by any
    // other holder made that a use-after-free write. The record is
    // matched against `as`, the space this mapping leaves and the one
    // refunded below; `settles` only opts in.
    const struct AddrSpace *settle_as = settles && vma_eager(v) ? as : NULL;
    const bool last_of = settle_as && vma_last_piece(v);
    u32 paid = 0;
    (void)vma_free_settled_deferred(v, settle_as, last_of, dead, &paid);
    // Outside the Burrow leaf lock, as the ledger requires.
    if (paid) addrspace_uncharge_pages(as, paid);
}

// Whether v's end may come after the hold that takes it from the list. Memory and a guard
// may, lent memory too: its lender's teardown (weft.c) looks for the mapping by its address,
// and one that is in no list has no leaf left either. A device window may not, whose claim
// another call could ask for next.
static bool may_leave(const struct Vma *v) {
    if (!v->burrow) return true;
    switch (v->burrow->type) {
    case BURROW_TYPE_ANON:
    case BURROW_TYPE_ANON_LAZY:
    case BURROW_TYPE_ANON_SHARED:
    case BURROW_TYPE_FILE:
    case BURROW_TYPE_WATERHOLE:
        return true;
    case BURROW_TYPE_DMA:
    case BURROW_TYPE_HOSTMEM:
        return (v->flags & VMA_FLAG_SHARED_IN) != 0;
    default:
        return false;
    }
}

static void leave(struct vma_gone *gone, struct Vma *v) {
    v->next       = gone->leaving;
    gone->leaving = v;
}

// The same for the `n` mappings from `v` to `last`, each vma_in_list_alone, which stay
// linked to each other: vma_leaving_piece_in unlinks each. So a long unmap's hold has one
// walk over its mappings, the one that decides.
static void vma_run_leaves_in(struct AddrSpace *as, struct Vma *v, struct Vma *last, u32 n,
                              struct vma_gone *gone) {
    if (!vma_linked_in(as, v) || !vma_linked_in(as, last))
        extinction("vma_run_leaves_in: a run that is not linked in this address space");
    addrspace_check_change(as);
    if (v->prev)    v->prev->next    = last->next;
    else            as->vmas         = last->next;
    if (last->next) last->next->prev = v->prev;
    v->prev       = NULL;
    last->next    = gone->leaving;
    gone->leaving = v;
    addrspace_uncharge_vmas(as, n);
}

// The detach (vma.h has the contract). With `at_once` everything is released in this
// hold; without, SCHED_LOOP_STRIDE pages are, and the rest leaves. *gone is the caller's
// to have begun: empty, or with what earlier removals left in `dead`.
static int detach_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                     u64 vaddr, u64 length, u32 extra_vmas, bool at_once,
                     struct vma_gone *gone) {
    gone->settles = payer != NULL;

    // PHASE 1 -- decide every refusal, mutate nothing.
    struct detach_plan plan;
    int rc = detach_decide_in(as, exempt, vaddr, length, extra_vmas, &plan);
    struct Vma *first = plan.first, *piece = plan.piece;
    if (rc != 0 || !first)                              return rc;
    addrspace_check_change(as);                         // the cuts below change a mapping in place
    const u64 end = vaddr + length;

    // PHASE 2 -- the range's leaf PTEs go BEFORE any page is freed or any
    // mapping changes (the burrow_unmap discipline: a stale PTE or TLB entry
    // would alias a recycled page). Absent subtrees are skipped; the asid arg
    // is vestigial (all-ASID tlbi vaae1is). Mapping by mapping where one of them
    // counts its leaves, so that they refund this space's holder charge (audit F8);
    // else in one walk of the tables, which passes over what is not mapped.
    struct user_clear clear = { .tables = at_once ? ~0u : GONE_TABLES };
    if (!plan.counted)
        (void)mmu_clear_user_range(as, vaddr, end, &clear);
    else for (struct Vma *v = first; v && v->vaddr_start < end; v = v->next)
        (void)vma_clear_one_in(as, v, vaddr, end, &clear);
    mmu_clear_end(&clear);
    if (clear.kept) {
        gone->tables     = clear.kept;
        gone->tables_end = end;
    }

    // PHASE 3 -- release, then re-shape. The successor is read before a whole
    // mapping is freed; the piece is consumed by the one shape that needs it.
    size_t left = SCHED_LOOP_STRIDE;
    u32 passed = 0;                      // of those that go whole
    for (struct Vma *v = first, *nx = NULL; v && v->vaddr_start < end; v = nx) {
        nx = v->next;
        if (left == 0 && !at_once && plan.alike && passed < plan.whole) {
            // The rest of them leave as they are linked, in one step.
            nx = plan.last_whole->next;
            vma_run_leaves_in(as, v, plan.last_whole, plan.whole - passed, gone);
            passed = plan.whole;
            continue;
        }
        u64 lo = v->vaddr_start > vaddr ? v->vaddr_start : vaddr;
        u64 hi = v->vaddr_end   < end   ? v->vaddr_end   : end;
        struct Burrow *b = v->burrow;
        const bool shared_in = (v->flags & VMA_FLAG_SHARED_IN) != 0;
        const bool lazy  = b && !shared_in && b->type == BURROW_TYPE_ANON_LAZY;
        const bool whole = lo == v->vaddr_start && hi == v->vaddr_end;
        passed += whole;

        // What the mapping's part of the range can cost: a step, or the pages it may hold.
        size_t cost = 1;
        if (lazy && left) {
            const size_t held = burrow_lazy_resident_count(b), span = (size_t)((hi - lo) / PAGE_SIZE);
            cost = held < span ? held : span;
            if (cost == 0) cost = 1;
        }
        bool leaves = !at_once && cost > left && (whole || lazy) && may_leave(v);
        if (leaves && !whole) {
            struct Vma *part = vma_alloc_piece(v, lo, hi);
            if (part) leave(gone, part);
            else      leaves = false;
        }
        left -= cost < left ? cost : left;

        // The release FIRST (capacity.tla, Detach): the overlap's resident
        // slots are freed and uncharged while the mapping still names them.
        // burrow_free_internal cannot refund a page, so a slot unmapped while
        // resident would be charged for the address space's life (NoOrphan). What leaves
        // is named by a mapping that leaves with it.
        if (lazy && !leaves)
            (void)burrow_release_lazy_range_in(as, v, lo, hi);

        if (whole) {
            vma_remove_in(as, v);
            if (leaves) leave(gone, v);
            else        vma_go_in(as, gone->settles, v, &gone->dead);
        } else if (lo == v->vaddr_start) {
            // The range covers the mapping's head: the survivor is its tail.
            // start and offset move by the SAME delta (identity preserved);
            // still sorted, since the predecessor ends at or below the old
            // start.
            v->burrow_offset += hi - v->vaddr_start;
            v->vaddr_start    = hi;
        } else if (hi == v->vaddr_end) {
            // The range covers the mapping's tail: the survivor is its head
            // (same start, same offset).
            v->vaddr_end = lo;
        } else {
            // The range is strictly inside: the head survives in place and the
            // pre-allocated tail lands in the space the shrink just vacated.
            // Infallible by construction (no overlap; headroom checked), so a
            // refusal here means the count's bookkeeping lied -- fail loud
            // rather than leave the tail's bytes unreachable.
            v->vaddr_end = lo;
            if (vma_insert_in(as, exempt, piece) != 0)
                extinction("vma_detach_range: the tail piece was refused after the headroom check");
            piece = NULL;
        }
    }
    if (gone->leaving) {
        gone->next   = as->leaving;
        as->leaving  = gone;
        gone->linked = true;
    }
    return 0;
}

int vma_detach_range_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                        u64 vaddr, u64 length, u32 extra_vmas,
                        struct vma_dead *dead) {
    // Mandatory: a whole mapping's drop may be a FILE Burrow's last ref, whose
    // free reaches a possibly-sleeping spoor_clunk, and this runs under
    // as->lock (the D-3c F1 rule). Fail loud rather than free inline.
    if (!dead) extinction("vma_detach_range_in without dead (would free under as->lock)");
    struct vma_gone gone = { .dead = *dead };
    int rc = detach_in(as, exempt, payer, vaddr, length, extra_vmas, true, &gone);
    *dead = gone.dead;
    return rc;
}

int vma_unmap_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                 u64 vaddr, u64 length, struct vma_gone *out) {
    *out = (struct vma_gone){ 0 };
    return detach_in(as, exempt, payer, vaddr, length, 0, false, out);
}

void vma_help_begin_in(struct vma_gone *gone, struct vma_help *help) {
    *help = (struct vma_help){ .of = gone, .next = gone->helps, .at = &gone->helps };
    if (help->next) help->next->at = &help->next;
    __atomic_store_n(&gone->helps, help, __ATOMIC_RELEASE);
}

void vma_help_end_in(struct vma_help *help) {
    struct vma_gone *gone = help->of;
    if (!gone) return;
    if (*help->at != help) extinction("vma_help_end_in: a help its unmap does not know");
    if (help->next) help->next->at = help->at;
    __atomic_store_n(help->at, help->next, __ATOMIC_RELEASE);
    help->of = NULL;
    if (!gone->helps) (void)wakeup(&gone->unhelped);
}

void vma_help_forget_in(struct vma_gone *gone) {
    for (struct vma_help *h = gone->helps; h; h = h->next) h->of = NULL;
    __atomic_store_n(&gone->helps, NULL, __ATOMIC_RELEASE);
}

void vma_leaving_piece_in(struct AddrSpace *as, struct vma_gone *gone, struct vma_dead *dead) {
    size_t left = SCHED_LOOP_STRIDE;
    for (struct Vma *v; left > 0 && (v = gone->leaving) != NULL; ) {
        if (v->magic != VMA_MAGIC) extinction("vma_leaving_piece_in: corrupted mapping");
        if (v->burrow && v->burrow->type == BURROW_TYPE_ANON_LAZY) {
            u64 stop;
            size_t n = burrow_release_lazy_some_in(as, v, v->vaddr_start, v->vaddr_end, left, &stop);
            if (stop < v->vaddr_end) {
                v->burrow_offset += stop - v->vaddr_start;
                v->vaddr_start    = stop;
                return;
            }
            left -= n;
            if (n == 0) left--;
        } else {
            left--;
        }
        gone->leaving = v->next;
        v->next = v->prev = NULL;
        vma_go_in(as, gone->settles, v, dead);
    }
}

// DISTRO D-3b as rebuilt at B-1a': the range detach, then the insert. See vma.h.
static int replace_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                      u64 vaddr, u64 length,
                      struct Burrow *nb, u32 prot, u64 nb_offset, bool at_once,
                      struct vma_gone *gone) {
    if (!as || !nb)                       return -(int)T_E_INVAL;
    if (length == 0)                      return -(int)T_E_INVAL;
    if (vaddr  & (PAGE_SIZE - 1))         return -(int)T_E_INVAL;
    if (length & (PAGE_SIZE - 1))         return -(int)T_E_INVAL;
    u64 end = vaddr + length;
    if (end < vaddr)                      return -(int)T_E_INVAL;

    // The new mapping FIRST, so a slab shortfall changes nothing; it holds its
    // mapping ref on `nb` across the detach.
    struct Vma *nv = vma_alloc(vaddr, end, prot, nb, nb_offset);
    if (!nv)                              return -(int)T_E_NOMEM;
    vma_payer_mark_fresh(as, nv);

    int rc = detach_in(as, exempt, payer, vaddr, length, 1, at_once, gone);
    if (rc != 0) {
        // Refused: the detach changed nothing. The new mapping's ref drops the
        // deferred way -- the caller normally still holds `nb`'s construction
        // handle, but this layer does not assume it.
        (void)vma_free_deferred(nv, &gone->dead);
        return rc;
    }
    // Infallible: the range was just vacated (no overlap) and the detach
    // cleared the headroom for this insert (extra_vmas = 1).
    if (vma_insert_in(as, exempt, nv) != 0)
        extinction("vma_replace_range_in: insert refused into the range the detach vacated");
    return 0;
}

int vma_replace_range_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                         u64 vaddr, u64 length,
                         struct Burrow *nb, u32 prot, u64 nb_offset,
                         struct vma_dead *dead) {
    // F7 (re-audit round 3): `dead` is MANDATORY. The detach hands back dead
    // Burrows that vma_free_deferred does NOT free, so a NULL would LEAK them
    // (the slab slot, the pagemap, a FILE Burrow's pinned Spoor). Fail loud.
    if (!dead) extinction("vma_replace_range_in without dead (would leak the replaced Burrows)");
    struct vma_gone gone = { .dead = *dead };
    int rc = replace_in(as, exempt, payer, vaddr, length, nb, prot, nb_offset, true, &gone);
    *dead = gone.dead;
    return rc;
}

int vma_replace_gone_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                        u64 vaddr, u64 length,
                        struct Burrow *nb, u32 prot, u64 nb_offset,
                        struct vma_gone *out) {
    *out = (struct vma_gone){ 0 };
    return replace_in(as, exempt, payer, vaddr, length, nb, prot, nb_offset, false, out);
}

struct Vma *vma_lookup_in(struct AddrSpace *as, u64 vaddr) {
    if (!as) return NULL;

    for (struct Vma *cur = as->vmas; cur; cur = cur->next) {
        vma_lookup_step();
        if (cur->magic != VMA_MAGIC) extinction("vma_lookup: corrupted list entry");
        if (vaddr >= cur->vaddr_start && vaddr < cur->vaddr_end) return cur;
        // Sorted-list optimization: if cur->vaddr_start > vaddr, every
        // subsequent node has even larger start; lookup miss.
        if (cur->vaddr_start > vaddr) return NULL;
    }
    return NULL;
}

struct Vma *vma_keyed_at_in(struct AddrSpace *as, u64 vaddr) {
    for (struct KeyedVma *k = as->keyed; k; k = k->knext) {
        vma_lookup_step();
        struct Vma *v = &k->s.v;
        if (v->magic != VMA_MAGIC) extinction("vma_keyed_at_in: corrupted list entry");
        if (vaddr >= v->vaddr_start && vaddr < v->vaddr_end) return v;
    }
    return NULL;
}

#ifdef KERNEL_TESTS
u32 vma_keyed_count_for_test(struct AddrSpace *as) {
    u32 here = 0, mapped = 0;
    spin_lock(&as->lock);
    for (struct KeyedVma *k = as->keyed; k; k = k->knext)
        if (vma_is_keyed(&k->s.v) && vma_linked_in(as, &k->s.v)) here++;
    for (struct Vma *v = as->vmas; v; v = v->next)
        if (vma_is_keyed(v)) mapped++;
    spin_unlock(&as->lock);
    return here == mapped ? here : ~0u;
}
#endif

// #199: lowest-addressed VMA overlapping [lo, hi). Caller holds as->lock. The
// list layout stays this file's business -- range consumers iterate through
// this rather than walking as->vmas themselves.
// B-1a audit F2: nodes visited by vma_next_overlap_in. A diagnostic, read by
// the test that pins the range walks to ONE scan from the head -- a re-scan
// per mapping was O(k x N) under a non-preemptible lock, four passes deep.
static u64 g_vma_scan_steps;

struct Vma *vma_next_overlap_in(struct AddrSpace *as, u64 lo, u64 hi) {
    if (!as || lo >= hi) return NULL;

    u64 steps = 0;
    struct Vma *cur = as->vmas;
    for (; cur; cur = cur->next) {
        steps++;
        if (cur->magic != VMA_MAGIC)
            extinction("vma_next_overlap: corrupted list entry");
        if (cur->vaddr_end > lo) break;
    }
    __atomic_add_fetch(&g_vma_scan_steps, steps, __ATOMIC_RELAXED);     // once: every CPU writes it
    return cur && cur->vaddr_start < hi ? cur : NULL;                   // sorted: the first that ends past lo
}

bool vma_range_is_mapped_in(struct AddrSpace *as, u64 lo, u64 hi) {
    if (!as || lo >= hi) return false;
    u64 cur = lo;
    for (struct Vma *v = vma_next_overlap_in(as, lo, hi);
         v && v->vaddr_start < hi; v = v->next) {
        if (v->vaddr_start > cur) return false;      // a gap before this one
        cur = v->vaddr_end;
        if (cur >= hi) return true;
    }
    return false;                                     // a gap at the tail
}

// Whether the space is charged for each leaf of v's. The type first: who pays is asked of the
// stake, which a long unmap would fetch for each mapping.
static bool leaves_cost(const struct Vma *v) {
    return v->burrow &&
           (v->burrow->type == BURROW_TYPE_FILE || v->burrow->type == BURROW_TYPE_ANON_SHARED) &&
           !vma_pays(v);
}

bool vma_leaf_charge_in(struct AddrSpace *as, struct Vma *v, bool exempt) {
    if (!leaves_cost(v)) return true;
    if (!(v->burrow->type == BURROW_TYPE_FILE ? addrspace_charge_file(as, exempt)
                                              : addrspace_charge_pages(as, 1, exempt))) return false;
    struct Stake *s = stake_of(v);
    if (s) s->leaves++;
    return true;
}

void vma_leaves_refund_in(struct AddrSpace *as, const struct Vma *v, u32 n) {
    if (n == 0 || !leaves_cost(v)) return;
    struct Stake *s = stake_of(v);
    if (s) {
        if (n > s->leaves) extinction("vma_leaves_refund_in: leaves that nobody was charged for");
        s->leaves -= n;
    }
    if (v->burrow->type == BURROW_TYPE_FILE) addrspace_uncharge_file(as, n);
    else                                     addrspace_uncharge_pages(as, n);
}

long vma_clear_one_in(struct AddrSpace *as, const struct Vma *v, u64 lo, u64 hi, struct user_clear *c) {
    const u64 a = v->vaddr_start > lo ? v->vaddr_start : lo;
    const u64 b = v->vaddr_end   < hi ? v->vaddr_end   : hi;
    if (a >= b) return 0;
    const long n = mmu_clear_user_range(as, a, b, c);
    if (n <= 0) return 0;
    vma_leaves_refund_in(as, v, (u32)n);
    return n;
}

long vma_uninstall_one_in(struct AddrSpace *as, const struct Vma *v, u64 lo, u64 hi) {
    struct user_clear c = { .tables = ~0u };
    const long n = vma_clear_one_in(as, v, lo, hi, &c);
    mmu_clear_end(&c);
    return n;
}

long vma_uninstall_range_in(struct AddrSpace *as, u64 lo, u64 hi) {
    struct user_clear c = { .tables = ~0u };
    long total = 0;
    for (struct Vma *v = vma_next_overlap_in(as, lo, hi);
         v && v->vaddr_start < hi; v = v->next)
        total += vma_clear_one_in(as, v, lo, hi, &c);
    mmu_clear_end(&c);
    return total;
}

void vma_payer_mark_fresh(struct AddrSpace *as, struct Vma *v) {
    if (v && burrow_payer_is(v->burrow, as)) stake_of(v)->pays = true;
}

void vma_payer_adopt_in(struct AddrSpace *as, struct Vma *v) {
    struct Stake *s = stake_of(v);
    vma_leaves_refund_in(as, v, s->leaves);
    s->pays = true;
}

// P6-pouch-mem: first-fit free-range finder for SYS_BURROW_ATTACH. The
// VMA list is sorted by vaddr_start ascending, so a single forward pass
// — advancing a candidate base past every VMA that blocks it — finds
// the lowest free gap of `length` bytes in [window_start, window_end).
int vma_find_gap(struct Proc *p, u64 length,
                 u64 window_start, u64 window_end, u64 *out_vaddr) {
    return vma_find_gap_aligned(p, length, 0, window_start, window_end, out_vaddr);
}

// Round `va` up to `align` (a power of two). Returns 0 on wrap, which no
// caller can confuse with a real base: the window starts above 0.
static u64 round_up_align(u64 va, u64 align) {
    u64 r = (va + (align - 1)) & ~(align - 1);
    return (r < va) ? 0 : r;
}

int vma_find_gap_aligned(struct Proc *p, u64 length, u64 align,
                         u64 window_start, u64 window_end, u64 *out_vaddr) {
    if (!p || !out_vaddr)                          return -1;
    if (length == 0)                               return -1;
    if (length        & (PAGE_SIZE - 1))           return -1;
    if (window_start  & (PAGE_SIZE - 1))           return -1;
    if (window_end    & (PAGE_SIZE - 1))           return -1;
    if (window_start > window_end)                 return -1;
    if (window_end - window_start < length)        return -1;
    if (align == 0) align = PAGE_SIZE;
    if (align & (align - 1))                       return -1;   // not a power of two
    if (align < PAGE_SIZE)                         return -1;

    // `cand` is the lowest VA not yet ruled out. Every comparison uses
    // subtraction guarded by an ordering check, so no `cand + length`
    // sum is ever formed — overflow-free for any window in the 2^47
    // user-VA space. B-1a: the candidate is rounded up to `align` at the
    // start and after every jump; a VMA that begins below a rounded
    // candidate but ends above it still overlaps it and still bounds it.
    u64 cand = round_up_align(window_start, align);
    if (cand == 0)                                 return -1;
    for (struct Vma *cur = p->as->vmas; cur; cur = cur->next) {
        if (cur->magic != VMA_MAGIC)
            extinction("vma_find_gap: corrupted list entry");
        // A VMA entirely at/below `cand` does not constrain it.
        if (cur->vaddr_end <= cand)                continue;
        // A VMA starting at/after the window end cannot bound a gap
        // inside the window; the list is sorted, so neither can any
        // later VMA — stop.
        if (cur->vaddr_start >= window_end)        break;
        // Does [cand, cand + length) fit in the gap before `cur`?
        if (cur->vaddr_start >= cand &&
            cur->vaddr_start - cand >= length) {
            *out_vaddr = cand;
            return 0;
        }
        // No fit before `cur`; it overlaps or abuts `cand`. Jump the
        // candidate past it — cur->vaddr_end > cand here (the entirely-
        // below case was filtered by the first check).
        cand = round_up_align(cur->vaddr_end, align);
        if (cand == 0)                             return -1;
    }
    // Past the last constraining VMA — take the tail gap if it fits.
    if (cand < window_end && window_end - cand >= length) {
        *out_vaddr = cand;
        return 0;
    }
    return -1;
}

// =============================================================================
// B-1a: the permission ceiling -- reprotect a range (vma.h has the contract).
// =============================================================================

// The backing kinds a protect may touch. CODE is the I-42 pair (one charge, two
// aliases: neither is a plain mapping); MMIO / DMA / HOSTMEM are I-34 hardware
// windows whose permissions were conferred, not chosen. A shared anonymous
// mapping's prot is its own space's view (each sharer's VMA is separate, its
// leaves are its own), under a ceiling that never carries X.
static bool reprotect_admits(const struct Burrow *b) {
    switch (b->type) {
    case BURROW_TYPE_ANON:
    case BURROW_TYPE_ANON_LAZY:
    case BURROW_TYPE_ANON_SHARED:
    case BURROW_TYPE_FILE:
        return true;
    default:
        return false;
    }
}

int vma_reprotect_precheck_in(struct AddrSpace *as, u64 vaddr, u64 length,
                              u32 prot) {
    if (!as)                                            return -(int)T_E_INVAL;
    if (length == 0)                                    return -(int)T_E_INVAL;
    if (vaddr  & (PAGE_SIZE - 1))                       return -(int)T_E_INVAL;
    if (length & (PAGE_SIZE - 1))                       return -(int)T_E_INVAL;
    u64 end = vaddr + length;
    if (end < vaddr)                                    return -(int)T_E_INVAL;
    // X is never a target (ARCH 6.5). The syscall boundary refuses it before any
    // lookup; this is the mechanism refusing it too, so no in-kernel caller can
    // reach an RX target through a path the boundary did not see.
    if (prot & VMA_PROT_EXEC)                           return -(int)T_E_ACCES;
    if ((prot & VMA_PROT_WRITE) && !(prot & VMA_PROT_READ)) return -(int)T_E_INVAL;
    if (prot & ~(u32)(VMA_PROT_READ | VMA_PROT_WRITE))  return -(int)T_E_INVAL;

    u64 cur = vaddr;
    struct Vma *v = vma_next_overlap_in(as, vaddr, end);
    if (!v)                                             return -(int)T_E_NOMEM;
    // ONE scan from the head, then the successors: the list is sorted, so every
    // later mapping in the range is a `next`. A re-scan per mapping was
    // O(k x N), and this loop ran four times per protect (B-1a audit F2).
    for (; v && v->vaddr_start < end; v = v->next) {
        if (v->magic != VMA_MAGIC)
            extinction("vma_reprotect_precheck: corrupted list entry");
        if (v->vaddr_start > cur)                       return -(int)T_E_NOMEM; // a hole
        if (!v->burrow)                                 return -(int)T_E_NOMEM; // a guard: reserved, not mapped
        if (v->burrow->magic != VMO_MAGIC)              return -(int)T_E_ACCES;
        if (v->flags & VMA_FLAG_SHARED_IN)              return -(int)T_E_ACCES;
        if (!reprotect_admits(v->burrow))               return -(int)T_E_ACCES;
        if (prot & ~vma_prot_max(v))                    return -(int)T_E_ACCES; // above the ceiling
        cur = v->vaddr_end;
    }
    if (cur < end)                                      return -(int)T_E_NOMEM; // a hole at the tail
    return 0;
}

// The I-32 headroom for the (at most two) pieces a cut adds, decided by
// burrow_protect_in BEFORE its uninstall -- so a cap hit refuses changing
// nothing, not even a re-fault -- and AFTER the no-op short-circuit, since a
// no-op cuts nothing. Caller has run the precheck (the range is contiguous).
// vma_reprotect_range_in re-checks it under the same lock hold, where the
// count cannot have moved.
int vma_reprotect_headroom_in(struct AddrSpace *as, bool exempt, u64 vaddr,
                              u64 length) {
    if (exempt) return 0;
    u64 end = vaddr + length;
    struct Vma *first = vma_next_overlap_in(as, vaddr, end);
    if (!first)                                         return -(int)T_E_NOMEM;
    struct Vma *last = first;
    for (struct Vma *v = first; v && v->vaddr_start < end; v = v->next)
        last = v;
    u32 adding = (first->vaddr_start < vaddr ? 1u : 0u) +
                 (last->vaddr_end    > end   ? 1u : 0u);
    if (!adding) return 0;
    u32 cnt = __atomic_load_n(&as->vma_count, __ATOMIC_RELAXED);
    return (cnt > PROC_VMA_MAX - adding) ? -(int)T_E_NOMEM : 0;
}

// Two adjacent VMAs that describe one contiguous window of one Burrow at one
// prot are one mapping split by history. Shared-in mappings are never merged:
// their exact (vaddr, length) is what the sharer's detach matches. Nor two with a stake
// each: the leaves that one counts would be in the other's pieces.
static bool reprotect_mergeable(struct Vma *a, struct Vma *b) {
    if (!a->burrow || !b->burrow)                  return false;
    if (a->burrow != b->burrow)                    return false;
    if (a->vaddr_end != b->vaddr_start)            return false;
    if (a->prot != b->prot || a->flags != b->flags) return false;
    if (a->flags & VMA_FLAG_SHARED_IN)             return false;
    if (stake_of(a) != stake_of(b))                return false;
    if (vma_hold(a) != vma_hold(b))                return false;
    return a->burrow_offset + (a->vaddr_end - a->vaddr_start) == b->burrow_offset;
}

// Coalesce every pair that involves a piece inside [lo, hi): the left
// neighbour with the first piece, the pieces among themselves, the last piece
// with the right neighbour. Two mappings both outside the range are never
// considered -- nothing about them changed.
static void reprotect_merge_in(struct AddrSpace *as, u64 lo, u64 hi) {
    struct Vma *v = vma_next_overlap_in(as, lo, hi);
    if (!v) return;
    struct Vma *a = v->prev ? v->prev : v;
    while (a && a->next && a->vaddr_start < hi) {
        struct Vma *b = a->next;
        if (!reprotect_mergeable(a, b)) { a = b; continue; }
        a->vaddr_end = b->vaddr_end;
        vma_remove_in(as, b);
        // `a` still maps the same Burrow under the same claim, so nothing can be
        // left to do: a free under as->lock is what the deferred form exists to
        // prevent.
        struct vma_dead none = { 0 };
        if (vma_free_deferred(b, &none) || none.burrows || none.owed)
            extinction("vma merge dropped the last ref of a Burrow its neighbour maps");
    }
}

// A protect that would change nothing -- every mapping in the range already at
// `prot`, and (no seal, or) every ceiling already `prot` -- is answered 0
// before any uninstall or cut. A sub-range cut would otherwise still demand up
// to two slots of I-32 headroom for pieces the merge pass folds straight back,
// so at PROC_VMA_MAX - 1 a no-op answered ENOMEM where Linux succeeds (B-1a
// audit F6). Caller has run the precheck: the range is contiguous and admitted.
bool vma_reprotect_is_noop_in(struct AddrSpace *as, u64 vaddr, u64 length,
                              u32 prot, bool seal) {
    u64 end = vaddr + length;
    for (struct Vma *v = vma_next_overlap_in(as, vaddr, end);
         v && v->vaddr_start < end; v = v->next) {
        if (v->prot != prot)                        return false;
        if (seal && vma_prot_max(v) != prot)        return false;
    }
    return true;
}

int vma_reprotect_range_in(struct AddrSpace *as, bool exempt,
                           u64 vaddr, u64 length, u32 prot, bool seal) {
    int rc = vma_reprotect_precheck_in(as, vaddr, length, prot);
    if (rc != 0) return rc;
    if (vma_reprotect_is_noop_in(as, vaddr, length, prot, seal)) return 0;
    addrspace_check_change(as);
    u64 end = vaddr + length;

    struct Vma *first = vma_next_overlap_in(as, vaddr, end);
    struct Vma *last  = first;
    for (struct Vma *v = first; v && v->vaddr_start < end; v = v->next)
        last = v;                        // one scan, then successors (audit F2)

    // Only the first and the last mapping can be cut, so at most two pieces --
    // allocated BEFORE the list is touched (the D-3b shape), so a shortfall
    // costs nothing but the frees below. (A forked mapping can be cut, which is
    // why addrspace_clone dedupes its clones per Burrow.)
    bool cut_left  = first->vaddr_start < vaddr;
    bool cut_right = last->vaddr_end    > end;
    struct Vma *lpiece = NULL, *rpiece = NULL;
    if (cut_left) {
        lpiece = vma_alloc_piece(first, first->vaddr_start, vaddr);
        if (!lpiece) return -(int)T_E_NOMEM;
    }
    if (cut_right) {
        rpiece = vma_alloc_piece(last, end, last->vaddr_end);
        if (!rpiece) { if (lpiece) vma_free(lpiece); return -(int)T_E_NOMEM; }
    }

    // I-32 headroom, checked BEFORE the mutation so a cap-hit changes nothing.
    // Under as->lock the count is stable, so the charges taken by the inserts
    // below cannot then fail.
    u32 adding = (lpiece ? 1u : 0u) + (rpiece ? 1u : 0u);
    if (!exempt && adding) {
        u32 cnt = __atomic_load_n(&as->vma_count, __ATOMIC_RELAXED);
        if (cnt > PROC_VMA_MAX - adding) {
            if (lpiece) vma_free(lpiece);
            if (rpiece) vma_free(rpiece);
            return -(int)T_E_NOMEM;
        }
    }

    // The ORIGINAL structs survive as the in-range pieces (shrunk in place, so
    // an interior mapping is never reallocated and no mapping ref ever drops);
    // the new pieces are the remainders outside the range. Save what a
    // rollback puts back.
    u64 first_start = first->vaddr_start;
    u64 first_off   = first->burrow_offset;
    u64 last_end    = last->vaddr_end;
    if (cut_left) {
        // start and offset move by the SAME delta: identity preserved. Still
        // sorted: the predecessor ends at or below the old start.
        first->burrow_offset += vaddr - first->vaddr_start;
        first->vaddr_start    = vaddr;
    }
    if (cut_right)
        last->vaddr_end = end;          // same start, same offset

    if (lpiece && vma_insert_in(as, exempt, lpiece) != 0) goto rollback;
    if (rpiece && vma_insert_in(as, exempt, rpiece) != 0) {
        if (lpiece) vma_remove_in(as, lpiece);
        goto rollback;
    }

    // APPLY, in place. The range's leaf PTEs are already gone (the caller's
    // half of the contract), so the next fault sees the new prot: refused at
    // none, installed read-only at R, writable at RW -- fault.c step 2.
    for (struct Vma *v = vma_next_overlap_in(as, vaddr, end);
         v && v->vaddr_start < end; v = v->next) {
        v->prot = prot;
        if (seal) vma_set_prot_max(v, prot);
    }

    reprotect_merge_in(as, vaddr, end);
    return 0;

rollback:
    // Nothing changed: the originals go back to exactly the ranges they had.
    // Unreachable in practice (the cap was checked, the vacated ranges cannot
    // overlap), kept so an insert refusal can never leave a hole.
    if (lpiece) vma_free(lpiece);
    if (rpiece) vma_free(rpiece);
    first->vaddr_start   = first_start;
    first->burrow_offset = first_off;
    last->vaddr_end      = last_end;
    return -(int)T_E_NOMEM;
}

// =============================================================================
// ARCH 6.5: adjacent anonymous mappings merge (vma.h has the contract).
// =============================================================================

// A neighbour that may absorb a lazy reservation is one a reservation itself
// would have made: ANON_LAZY, the same prot, and a flags word that is exactly
// the RW ceiling -- no seal below it, no COW routing (a fork's mappings never
// extend), not shared-in -- lying wholly inside the reservation's window.
static bool extend_admits(const struct Vma *n, u32 prot, u64 win_lo, u64 win_hi) {
    if (!n->burrow || n->burrow->magic != VMO_MAGIC)             return false;
    if (n->burrow->type != BURROW_TYPE_ANON_LAZY)                return false;
    if (n->prot != prot)                                         return false;
    if (n->flags != ((u32)VMA_PROT_RW << VMA_FLAG_MAX_SHIFT))    return false;
    return n->vaddr_start >= win_lo && n->vaddr_end <= win_hi;
}

// The mappings of `b` in this space, which an extension holds against the
// Burrow's own mapping count: one mapped in another space is never extended.
static int mappings_here(const struct AddrSpace *as, const struct Burrow *b) {
    int n = 0;
    for (const struct Vma *v = as->vmas; v; v = v->next) {
        if (v->magic != VMA_MAGIC) extinction("vma_extend_anon: corrupted list entry");
        if (v->burrow == b) n++;
    }
    return n;
}

int vma_extend_anon_in(struct AddrSpace *as, bool exempt, u64 vaddr, u64 length,
                       u32 prot, u64 win_lo, u64 win_hi) {
    if (!as || length == 0)                                return -1;
    addrspace_check_change(as);
    if ((vaddr | length) & (PAGE_SIZE - 1))                return -1;
    u64 end = vaddr + length;
    if (end < vaddr || vaddr < win_lo || end > win_hi)     return -1;

    // The mappings either side of the range. The caller found the range free
    // under this lock; a neighbour that overlaps it says otherwise, and then
    // nothing is extended (the caller's insert refuses the overlap too).
    struct Vma *prev = NULL, *next = as->vmas;
    while (next && next->vaddr_start < vaddr) {
        if (next->magic != VMA_MAGIC) extinction("vma_extend_anon: corrupted list entry");
        prev = next;
        next = next->next;
    }
    if (prev && prev->vaddr_end > vaddr)                   return -1;
    if (next && next->vaddr_start < end)                   return -1;

    // The predecessor grows forward over the offsets that follow its own: at
    // its Burrow's one bias those are exactly the offsets of the free range.
    if (prev && prev->vaddr_end == vaddr && extend_admits(prev, prot, win_lo, win_hi)) {
        u64 off = prev->burrow_offset + (prev->vaddr_end - prev->vaddr_start);
        if (burrow_lazy_extend(as, exempt, prev->burrow, mappings_here(as, prev->burrow),
                               (size_t)(off / PAGE_SIZE), (size_t)(length / PAGE_SIZE)) == 0) {
            prev->vaddr_end = end;
            reprotect_merge_in(as, vaddr, end);    // a hole refill joins the tail
            return 0;
        }
    }
    // The successor grows backward only into offsets it has below it (left by
    // an earlier trim of its head): growing a Burrow at its front would
    // re-index every slot.
    if (next && next->vaddr_start == end && extend_admits(next, prot, win_lo, win_hi) &&
        next->burrow_offset >= length) {
        u64 off = next->burrow_offset - length;
        if (burrow_lazy_extend(as, exempt, next->burrow, mappings_here(as, next->burrow),
                               (size_t)(off / PAGE_SIZE), (size_t)(length / PAGE_SIZE)) == 0) {
            next->burrow_offset = off;
            next->vaddr_start   = vaddr;
            reprotect_merge_in(as, vaddr, end);
            return 0;
        }
    }
    return -1;
}

#ifdef KERNEL_TESTS
void vma_drain(struct Proc *p) {
    if (!p) return;
    // LINEAGE L-1: no address space means no VMA list to drain -- a kernel-only
    // Proc, or a proc_alloc rollback that failed before addrspace_alloc ran (the
    // path proc_free reaches with a partially-built Proc).
    vma_drain_in(p->as);
}
#endif // KERNEL_TESTS

// LINEAGE L-2: drain by address space, from addrspace_destroy on the last
// reference's drop. Two shapes reach it -- a dying Proc's (proc_free ->
// addrspace_unref) and proc_exec_replace's, which drops the OUTGOING address
// space of a Proc that stays alive, and the DETACHED half-built one on the
// exec-failure rollback.
// Neither needs a Proc: the drain frees Vma structs and drops Burrow mapping
// refs, and the I-32 uncharge it performs is pure arithmetic on this address
// space's own counter.
void vma_drain_in(struct AddrSpace *as) {
    if (!as) return;

    // G-3 (the reaper-audit F1 fix): vma_drain now TAKES p->as->lock --
    // retiring its lockless exemption. The weft reaper's cross-Proc
    // force-reclaim holds the target's as->lock ACROSS its per-page
    // TLBI unmap after dropping g_proc_table_lock (so the multi-ms loop
    // runs IRQs-on, off the global lock); this acquire is what makes a
    // reap racing that window serialize instead of draining under it.
    // proc_free's callers are otherwise single-threaded here (the
    // original exemption argument), so the lock is uncontended on every
    // path but the rare reclaim race.
    // D-3c F1: DEFER the sleeping Burrow frees past the unlock (the same twin
    // #193/the detach paths use). vma_free of a 9P-backed FILE Burrow reaches
    // spoor_clunk, which may sleep -- and this whole drain runs under as->lock,
    // so an inline free would be the lock-across-sleep extinction. Reachable at
    // proc-exit for an exec text Burrow paged from a 9P FS (D-4/D-5); latent
    // today only because /bin execs come from the non-sleeping devramfs. Collect
    // the dead Burrows on a deferred_free_next stack; free after the unlock.
    // There can be PROC_VMA_MAX mappings, so the lock is let go every so many and the CPU
    // offered: what is left on the list is whole, and nobody adds to a space that has no
    // owner.
    struct vma_dead dead = { 0 };
    size_t n = 0;
    spin_lock(&as->lock);
    while (as->vmas) {
        struct Vma *v = as->vmas;
        // G-2: a SHARED_IN VMA's teardown uncharges the shared-in budget (the
        // burrow_share_into pairing). Moot for a dying Proc's counters but
        // keeps the invariant (shared_map_pages == Σ flagged-VMA pages) exact
        // on every path, so the accounting is auditable at any point -- and it
        // is NOT moot for exec, where the Proc survives the drain.
        addrspace_uncharge_shared_map(as, vma_shared_in_pages(v));
        vma_remove_in(as, v);
        (void)vma_free_deferred(v, &dead);
        if (++n % SCHED_LOOP_STRIDE != 0) continue;
        spin_unlock(&as->lock);
        vma_dead_finish(&dead);
        sched_loop_offer(n - 1);
        spin_lock(&as->lock);
    }
    spin_unlock(&as->lock);
    vma_dead_finish(&dead);              // the whole chain, no lock held
}

// =============================================================================
// Diagnostics
// =============================================================================

#ifdef KERNEL_TESTS
u64 vma_total_allocated(void) {
    return __atomic_load_n(&g_vma_allocated, __ATOMIC_RELAXED);
}

u64 vma_total_freed(void) {
    return __atomic_load_n(&g_vma_freed, __ATOMIC_RELAXED);
}

u64 vma_scan_steps(void) {
    return __atomic_load_n(&g_vma_scan_steps, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

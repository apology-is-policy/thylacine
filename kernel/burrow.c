// Virtual Memory Object (BURROW) impl — dual-refcount lifecycle (P2-Fd /
// P3-Db).
//
// Per ARCHITECTURE.md §19 + specs/burrow.tla. Implements the spec's
// VmoCreate / HandleOpen / HandleClose / MapVmo / UnmapVmo actions on
// SLUB-allocated struct Burrow with eager-allocated backing pages.
//
// State invariant (TLC-checked in specs/burrow.tla::NoUseAfterFree):
//
//   pages alive iff (handle_count > 0 OR mapping_count > 0)
//
// Enforced at runtime by the dual-check in burrow_unref AND
// burrow_release_mapping:
//
//   if (handle_count == 0 && mapping_count == 0) burrow_free_internal(v);
//
// Either path can trigger the free; whichever brings the LAST count to
// zero releases the pages. The spec's three buggy variants
// (BUGGY_FREE_ON_HANDLE_CLOSE / BUGGY_FREE_ON_UNMAP / BUGGY_NEVER_FREE)
// each correspond to a way this dual-check could be wrong: free without
// checking the other count (premature) or fail to check at all (leak).
//
// #847 (SMP): the two counts AND the dual-check run under a per-Burrow
// spin_lock (struct Burrow::lock). Without it a handle-path burrow_unref and
// a vma-path burrow_release_mapping on the same Burrow raced the free
// decision (double-free / leak), and the plain ++/-- torn-updated under
// concurrent handle_dup/handle_close -- pre-existing, reachable from a
// multi-threaded Proc (stratumd) and amplified by the #844 handle_put, which
// drops the Burrow ref OUTSIDE the handle-table lock. burrow_free_internal
// runs outside v->lock (leaf-lock discipline; it takes the buddy / mmio /
// dma locks, none of which may nest under v->lock).
//
// API split (P3-Db):
//   - burrow_acquire_mapping / burrow_release_mapping: bare refcount ops
//     (formerly burrow_map / burrow_unmap pre-P3-Db). Internal to the VMA
//     layer; tests use them to exercise the refcount lifecycle.
//   - burrow_map(Proc, Burrow, vaddr, length, prot): public mapping entry —
//     calls vma_alloc + vma_insert. Returns 0/-1.
//   - burrow_unmap(Proc, vaddr, length): public unmap entry — calls
//     vma_remove_in + vma_free. Returns 0/-1.
//
// At v1.0 P3-Db:
//   - Anonymous VMOs only: one block of the buddy, zeroed.
//   - burrow_map installs a VMA only — no PTE installation. Demand paging
//     via the user-mode fault path lands at P3-Dc.
//   - Single-CPU lifecycle; Phase 5+ adds atomic ops.

#include "../arch/arm64/fault.h"      // userland_put_in
#include "../arch/arm64/mmu.h"        // R12-vaddr: USER_VA_TOP for burrow_map upper bound
#include <thylacine/addrspace.h>     // LINEAGE L-4a: addrspace_charge_pages for the populate charge
#include <thylacine/cow.h>           // LINEAGE L-4b: the per-page COW share count
#include <thylacine/dev.h>           // Dev.unheld
#include <thylacine/extinction.h>
#include <thylacine/image.h>         // image_cache_reclaim_dev, image_cache_reclaim_unnamed
#include <thylacine/memaccount.h>
#include <thylacine/mmio_handle.h>   // P4-Ic1: kobj_mmio_ref/unref for MMIO Burrows
#include <thylacine/dma_handle.h>    // P4-Ic5b1b: kobj_dma_ref/unref for DMA Burrows
#include <thylacine/pci_handle.h>    // V-2: kobj_pci_ref/unref for HOSTMEM Burrows
#include <thylacine/notes.h>         // thread_die_pending
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>         // sched_yield_hint
#include <thylacine/thread.h>        // current_thread
#include <thylacine/spoor.h>        // REVENANT: spoor_ref/clunk + SPOOR_MAGIC + qid for BURROW_TYPE_FILE
#include <thylacine/types.h>
#include <thylacine/visibility.h>
#include <thylacine/vma.h>
#include <thylacine/burrow.h>
#include <thylacine/pagemap.h>   // B-1a': the charged sparse slot table
#include <thylacine/errno.h>           // B-1a: burrow_protect reports -T_E_*

#include "../mm/phys.h"
#include "../mm/slub.h"

_Static_assert(sizeof(((struct Burrow *)0)->file_devno) == sizeof(((struct Spoor *)0)->devno),
               "a FILE Burrow's copy carries the whole devno");

// B-1a': the pagemap's per-page hooks. A FILE or ANON_SHARED slot's page is its
// Burrow's alone, never COW-shared (a plain free; a shared Burrow is shared by
// mapping it, never by cloning it); an ANON_LAZY slot's page may be COW-shared with a
// fork sibling's Burrow, so it leaves through its share count (the buddy gets
// it only from the last holder); a clone takes one share per page it mirrors.
// `ctx` counts the pages put: a dead Burrow has as many as a program gave it.
static void file_put_page(struct page *pg, void *ctx) {
    free_pages(pg, 0);
    sched_loop_offer((*(size_t *)ctx)++);
}
static void lazy_put_page(struct page *pg, void *ctx) {
    if (cow_page_put(pg)) free_pages(pg, 0);
    sched_loop_offer((*(size_t *)ctx)++);
}
static void clone_take_share(struct page *pg, void *ctx) {
    (void)ctx;
    cow_page_get(pg);
}

static struct kmem_cache *g_vmo_cache;
static u64                g_vmo_created;
static u64                g_vmo_destroyed;

// =============================================================================
// Lifecycle.
// =============================================================================

void burrow_init(void) {
    if (g_vmo_cache) extinction("burrow_init called twice");

    // R5-F F50/F51 close: NO PANIC_ON_FAIL. BURROW allocation is reachable
    // from userspace via burrow_create syscall (Phase 5+) — userspace OOM
    // shouldn't extinct the kernel. The burrow_create_anon documented
    // contract is "returns NULL on OOM"; the cache flag must match.
    g_vmo_cache = kmem_cache_create("burrow",
                                    sizeof(struct Burrow),
                                    8,
                                    0);
    if (!g_vmo_cache) {
        extinction("kmem_cache_create(burrow) returned NULL");
    }
}

// Compute the buddy order for at least `page_count` pages. Returns the
// smallest order such that 2^order >= page_count. Result is the
// argument to alloc_pages.
static unsigned order_for_pages(size_t page_count) {
    unsigned order = 0;
    size_t n = 1;
    while (n < page_count) {
        n <<= 1;
        order++;
    }
    return order;
}

// #106: the number of physical pages an EAGER Burrow of `size` bytes actually
// OCCUPIES -- the buddy's power-of-two rounding, not the page-rounded request.
// Every I-32 charge site must use this, never size / PAGE_SIZE.
//
// An allocation of `order` takes 1 << order pages out of the buddy, all of which
// burrow_create_anon zeroes, so a 2049-page request occupies 4096. Charging the
// request instead of the occupancy let a Proc hold up to ~2x its I-32 budget:
// page_count could read at most the budget while real occupancy approached
// twice that. Bounded at 2x (the next order is never more than double), which
// is why this is an understated floor rather than an unbounded hole.
//
// The waste itself is deliberate and STAYS. A Burrow's backing must be ONE
// physically contiguous run -- exec's direct-map alias, loom_create's ring_kva,
// and the weft ring view all index v->pages as a single chunk -- and a buddy
// allocator buys that contiguity with power-of-two rounding. Accounting for the
// waste is the fix available to us; eliminating it would mean giving up
// contiguity, which is load-bearing.
//
// Shares order_for_pages with burrow_create_anon / burrow_create_code, so the
// charge and the allocation cannot drift apart by construction;
// burrow.backing_pages_matches_alloc pins that agreement against a REAL
// Burrow's recorded order, so a future change to either side that breaks the
// correspondence fails a test rather than silently re-opening the undercount.
//
// Returns 0 for exactly the two inputs that cannot produce a Burrow at all
// (size 0, and a size whose page round-up would wrap) -- the same two guards
// the creators reject on, so a caller that charges before creating and a
// creator that then refuses agree on "no pages".
size_t burrow_backing_pages(size_t size) {
    if (size == 0)                          return 0;
    if (size > SIZE_MAX - (PAGE_SIZE - 1))  return 0;
    return (size_t)1u << order_for_pages((size + PAGE_SIZE - 1) / PAGE_SIZE);
}

struct Burrow *burrow_create_anon(size_t size, bool exempt) {
    if (!g_vmo_cache) extinction("burrow_create_anon before burrow_init");
    if (size == 0)    return NULL;
    // Overflow guard: `size + PAGE_SIZE - 1` wraps to a small value when
    // size is within (PAGE_SIZE - 1) of SIZE_MAX, producing a tiny
    // page_count for what was supposed to be an enormous request. Reject
    // such requests explicitly (the caller meant something pathological;
    // we won't silently truncate to a 1-page BURROW claiming size = 0).
    if (size > SIZE_MAX - (PAGE_SIZE - 1)) return NULL;

    struct Burrow *v = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!v) return NULL;

    size_t page_count = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    unsigned order = order_for_pages(page_count);

    struct page *pages = alloc_user_pages(order, KP_ZERO_LATER, exempt);
    if (!pages) {
        kmem_cache_free(g_vmo_cache, v);
        return NULL;
    }
    // Zeroed here and not by the allocator: this can be 256 MiB, and the CPU is
    // given up in between.
    const size_t whole = (size_t)1 << order;
    for (size_t at = 0; at < whole; at += SCHED_LOOP_STRIDE) {
        size_t n = whole - at < SCHED_LOOP_STRIDE ? whole - at : SCHED_LOOP_STRIDE;
        pages_zero(pages + at, n);
        if (sched_loop_pause(at + n - 1)) {
            free_pages_unwritten(pages, order);
            kmem_cache_free(g_vmo_cache, v);
            return NULL;
        }
    }

    v->magic         = VMO_MAGIC;
    v->type          = BURROW_TYPE_ANON;
    v->size          = page_count * PAGE_SIZE;
    v->page_count    = page_count;
    v->handle_count  = 1;            // caller's initial reference
    v->mapping_count = 0;
    v->pages         = pages;
    v->order         = order;
    g_vmo_created++;
    return v;
}

static struct Burrow *burrow_create_mmio_range(struct KObj_MMIO *kobj_mmio,
                                       u64 offset, size_t length);

// P4-Ic1: Wrap a KObj_MMIO in a Burrow. Holds a reference on the
// underlying KObj_MMIO so the PA claim survives the caller's eventual
// handle_close. handle_count=1 is the "construction reference" pattern
// (mirrors burrow_create_anon).
struct Burrow *burrow_create_mmio(struct KObj_MMIO *kobj_mmio) {
    if (!kobj_mmio) return NULL;
    return burrow_create_mmio_range(kobj_mmio, 0, kobj_mmio->size);
}

// Subrange retains the entire parent MMIO claim (including protected holes).
static struct Burrow *burrow_create_mmio_range(struct KObj_MMIO *kobj_mmio,
                                       u64 offset, size_t length) {
    if (!g_vmo_cache) extinction("burrow_create_mmio before burrow_init");
    if (!kobj_mmio) return NULL;
    // Magic check defends against the caller passing a freed pointer.
    // kobj_mmio_ref also defends; we duplicate here so the OOM path
    // below doesn't bump a corrupted ref.
    if (kobj_mmio->magic != KOBJ_MMIO_MAGIC)
        extinction("burrow_create_mmio: kobj_mmio has bad magic (UAF?)");
    if (!length || ((offset | length) & (PAGE_SIZE - 1u)) ||
        offset > kobj_mmio->size || length > kobj_mmio->size - offset) return NULL;

    struct Burrow *v = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!v) return NULL;

    // Hold a ref on the kobj_mmio for the Burrow's lifetime. The ref
    // is released in burrow_free_internal when both counts reach 0.
    kobj_mmio_ref(kobj_mmio);

    v->magic         = VMO_MAGIC;
    v->type          = BURROW_TYPE_MMIO;
    v->size          = length;
    v->page_count    = length / PAGE_SIZE;
    v->handle_count  = 1;            // construction reference
    v->mapping_count = 0;
    v->pages         = NULL;         // MMIO: no struct page backing
    v->order         = 0;
    v->kobj_mmio     = kobj_mmio;
    v->pa            = kobj_mmio->pa + offset;
    g_vmo_created++;
    return v;
}

// A PCI mapping retains both the function and its whole BAR claim. This
// prevents close-and-reclaim from reassigning hardware behind a live VMA.
struct Burrow *burrow_create_pci_mmio(struct KObj_PCI *pci, u32 bar,
                                     u64 offset, size_t length) {
    if (!kobj_pci_user_range(pci, bar, offset, length)) return NULL;
    struct KObj_MMIO *mmio = kobj_pci_bar_mmio(pci, bar);
    struct Burrow *b = burrow_create_mmio_range(mmio, offset, length);
    if (!b) return NULL;
    kobj_pci_ref(pci);
    b->kobj_pci = pci;
    return b;
}

struct retainee burrow_retainee(struct Burrow *v) {
    switch (v->type) {
    case BURROW_TYPE_ANON:
        return (struct retainee){ &v->retain, 1ull << v->order };
    case BURROW_TYPE_DMA:
        return kobj_dma_retainee(v->kobj_dma);
    case BURROW_TYPE_ANON_LAZY:
    case BURROW_TYPE_ANON_SHARED:
    case BURROW_TYPE_CODE:
    case BURROW_TYPE_WATERHOLE:
        return (struct retainee){ &v->retain, v->page_count };
    default:
        return (struct retainee){ 0 };
    }
}

// P4-Ic5b1b: Wrap a KObj_DMA in a Burrow. Holds a reference on the
// underlying KObj_DMA so the pinned page chunk survives the caller's
// eventual handle_close on their KObj_DMA handle. Mirrors
// burrow_create_mmio's construction-reference pattern.
struct Burrow *burrow_create_dma(struct KObj_DMA *kobj_dma) {
    if (!g_vmo_cache) extinction("burrow_create_dma before burrow_init");
    if (!kobj_dma) return NULL;
    if (kobj_dma->magic != KOBJ_DMA_MAGIC)
        extinction("burrow_create_dma: kobj_dma has bad magic (UAF?)");
    if (kobj_dma->size == 0) return NULL;     // defensive; kobj_dma_create rejects

    struct Burrow *v = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!v) return NULL;

    // Hold a ref on the kobj_dma for the Burrow's lifetime. Released in
    // burrow_free_internal when both counts reach 0.
    kobj_dma_ref(kobj_dma);

    v->magic         = VMO_MAGIC;
    v->type          = BURROW_TYPE_DMA;
    v->size          = kobj_dma->size;
    v->page_count    = kobj_dma->size / PAGE_SIZE;
    v->handle_count  = 1;            // construction reference
    v->mapping_count = 0;
    v->pages         = NULL;         // DMA: page chunk lives on the KObj_DMA
    v->order         = 0;
    v->kobj_dma      = kobj_dma;
    // WEAVE-SKEIN: a DMA Burrow has NO single base PA -- the backing is a
    // skein of contiguous runs, resolved per page through kobj_dma_pa_at (the
    // fault arm). Left 0 DELIBERATELY rather than set to blk[0].pa: a
    // plausible-looking base is exactly what would let a future reader add an
    // offset to it and address another object's pages once the weave scatters.
    v->pa            = 0;
    g_vmo_created++;
    return v;
}

// V-2 (Warp-6 Venus / GPU-DESIGN 6.2.1): wrap a subrange of a PCI hostmem BAR
// in a Burrow. Holds a reference on the owning KObj_PCI so the claim -- and
// thus the BAR PA -- survives the server's own handle_close while a client
// mapping is live (the #847 dual-lifetime, on KObj_PCI here). Mirrors
// burrow_create_mmio's construction-reference pattern.
struct Burrow *burrow_create_hostmem(struct KObj_PCI *kobj_pci, u64 pa,
                                     size_t len, u8 mair_idx) {
    if (!g_vmo_cache) extinction("burrow_create_hostmem before burrow_init");
    if (!kobj_pci) return NULL;
    if (kobj_pci->magic != KOBJ_PCI_MAGIC)
        extinction("burrow_create_hostmem: kobj_pci has bad magic (UAF?)");
    if (len == 0) return NULL;
    // Page-aligned base + length: the fault arm adds page-aligned offsets.
    if ((pa & (PAGE_SIZE - 1)) || (len & (PAGE_SIZE - 1))) return NULL;
    bool allowed = false;
    for (u32 bar = 0; bar < PCI_BAR_COUNT; bar++) {
        if (!kobj_pci->bars[bar].present || pa < kobj_pci->bars[bar].pa) continue;
        if (kobj_pci_user_range(kobj_pci, bar, pa - kobj_pci->bars[bar].pa, len)) {
            allowed = true;
            break;
        }
    }
    if (!allowed) return NULL;
    // Host-visible memory is Normal -- cacheable WB or non-cacheable NC. Device
    // and Write-Through are never correct here; reject rather than store a
    // nonsense index the fault arm would then install.
    if (mair_idx != MAIR_IDX_NORMAL_WB && mair_idx != MAIR_IDX_NORMAL_NC)
        return NULL;

    struct Burrow *v = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!v) return NULL;

    // Hold a ref on the kobj_pci for the Burrow's lifetime. Released in
    // burrow_free_internal when both counts reach 0.
    kobj_pci_ref(kobj_pci);
    // V-2 (audit F1): count this live hostmem mapping so owner-death does a
    // DMA-only quiesce (BUS_MASTER cleared, MEM_SPACE kept) while any hostmem
    // burrow over the claim lives -- the client never sees a decode-disabled BAR.
    __atomic_fetch_add(&kobj_pci->hostmem_burrows, 1u, __ATOMIC_RELAXED);

    v->magic         = VMO_MAGIC;
    v->type          = BURROW_TYPE_HOSTMEM;
    v->size          = len;
    v->page_count    = len / PAGE_SIZE;
    v->handle_count  = 1;            // construction reference
    v->mapping_count = 0;
    v->pages         = NULL;         // HOSTMEM: no struct page backing
    v->order         = 0;
    v->kobj_pci      = kobj_pci;
    v->pa            = pa;
    v->hostmem_mair  = mair_idx;
    g_vmo_created++;
    return v;
}

// REVENANT / I-36: file-backed demand-paged text Burrow (the Plan 9 Image as
// BURROW_TYPE_FILE; docs/REVENANT.md §4). ADOPTS one ref on `spoor` — the store
// is the last step, so every error path below returns NULL having taken NO ref
// (the caller retains ownership + must clunk it). Mirrors burrow_create_anon's
// page_count/size rounding, but allocates NO backing pages: the per-page
// physical pages fault in lazily (R-2) into the sparse pagemap (B-1a'), which
// allocates nothing until a slot is first installed.
struct Burrow *burrow_create_file(struct Spoor *spoor, u64 file_offset, size_t length,
                                  bool exec) {
    if (!g_vmo_cache) extinction("burrow_create_file before burrow_init");
    if (!spoor)       return NULL;
    if (spoor->magic != SPOOR_MAGIC)
        extinction("burrow_create_file: spoor has bad magic (UAF?)");
    if (length == 0)  return NULL;
    // Overflow guard (mirror burrow_create_anon): size + PAGE_SIZE - 1 must not
    // wrap. page_count * sizeof(struct page *) then cannot overflow either
    // (page_count <= SIZE_MAX/PAGE_SIZE, so * 8 stays < SIZE_MAX).
    if (length > SIZE_MAX - (PAGE_SIZE - 1)) return NULL;

    size_t page_count = (length + PAGE_SIZE - 1) / PAGE_SIZE;

    struct Burrow *v = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!v) return NULL;

    // The sparse per-page pagemap: page_count slots, none resident. The R-2
    // fault arm installs a slot on the first fault to that page (allocating
    // the map's nodes on the way: a cached image's uncharged to any space --
    // the system cache's posture, bounded by EXEC_FILE_MAX -- a private
    // image's through its payer record, vote 124); burrow_free_internal
    // destroys it. Either way the pool sponsor is the system cache's.
    if (pagemap_init(&v->pm, page_count) != 0) {
        kmem_cache_free(g_vmo_cache, v);
        return NULL;     // no ref taken: caller still owns `spoor`
    }
    v->pm.node_sponsor = account_system_cache();

    v->magic         = VMO_MAGIC;
    v->type          = BURROW_TYPE_FILE;
    v->size          = page_count * PAGE_SIZE;
    v->page_count    = page_count;
    v->handle_count  = 1;            // construction reference
    v->mapping_count = 0;
    v->pages         = NULL;         // FILE: no contiguous alloc_pages chunk
    v->order         = 0;
    // Adopt the caller's ref (loom_register_handles "adopt the caller's ref"
    // discipline) — stored directly, no spoor_ref bump. burrow_free_internal
    // drops it on the last unref (the I-30 pin held for the Burrow's life):
    // spoor_clunk, or spoor_unkeep once burrow_keep_spoor made it the cache's.
    v->spoor         = spoor;
    v->file_offset   = file_offset;
    v->file_exec     = exec;
    // KP_ZERO zeroed the struct, and 0 is a REAL size (an empty file, where
    // every page is past EOF) -- the no-bound default must be explicit (#194).
    v->file_limit    = BURROW_FILE_LIMIT_UNKNOWN;
    v->file_devno    = spoor->devno;
    v->file_qid_path = spoor->qid.path;
    g_vmo_created++;
    return v;
}

void burrow_keep_spoor(struct Burrow *v) {
    if (!v || v->magic != VMO_MAGIC || v->type != BURROW_TYPE_FILE || !v->spoor)
        extinction("burrow_keep_spoor of no live FILE BURROW");
    if (v->spoor_kept) extinction("burrow_keep_spoor twice");
    // Read by the free and by burrow_only_cached_locked. The caller's handle reference
    // keeps v from the first, and beside the cache's own it keeps the second from asking:
    // that one looks at a count of 1 only.
    v->spoor_kept = true;
    spoor_keep(v->spoor);
}

// Overcommit / I-32: the demand-ZERO anonymous Burrow (ARCH §6.5 "The overcommit
// model"; SYS_BURROW_ATTACH_LAZY). The structural twin of burrow_create_file minus
// the backing Spoor: mirrors its page_count/size rounding + the sparse pagemap
// (B-1a': nothing allocated until a slot is touched), but allocates NO backing
// pages — each page faults in zero-filled (R-2-style) on first touch. No spoor
// ref taken (anon).
struct Burrow *burrow_create_anon_lazy(size_t size) {
    if (!g_vmo_cache) extinction("burrow_create_anon_lazy before burrow_init");
    if (size == 0)    return NULL;
    // Overflow guard (mirror burrow_create_anon/file): size + PAGE_SIZE - 1 must not
    // wrap; page_count * sizeof(struct page *) then cannot overflow either.
    if (size > SIZE_MAX - (PAGE_SIZE - 1)) return NULL;

    size_t page_count = (size + PAGE_SIZE - 1) / PAGE_SIZE;

    struct Burrow *v = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!v) return NULL;

    // The sparse per-page pagemap: page_count slots, none resident, NO node
    // until a page is installed -- so a reservation costs its struct and
    // nothing per reserved page (B-1a'; the flat array this replaced was 8 B
    // per page, uncharged, and the reason every reservation had a cap). The
    // demand-zero fault arm installs a slot on first touch, charging the
    // nodes it needs to the mapping address space (a shared Burrow's to its
    // payer record, vote 121); burrow_free_internal destroys the map.
    if (pagemap_init(&v->pm, page_count) != 0) {
        kmem_cache_free(g_vmo_cache, v);
        return NULL;
    }

    v->magic         = VMO_MAGIC;
    v->type          = BURROW_TYPE_ANON_LAZY;
    v->size          = page_count * PAGE_SIZE;
    v->page_count    = page_count;
    v->handle_count  = 1;            // construction reference
    v->mapping_count = 0;
    v->pages         = NULL;         // LAZY: no contiguous alloc_pages chunk
    v->order         = 0;
    g_vmo_created++;
    return v;
}

// While the caller's reference is the only one, so no futex can have asked.
static void burrow_futex_id_set(struct Burrow *v) {
    static u64 last;
    v->futex_id = __atomic_add_fetch(&last, 1u, __ATOMIC_RELAXED);
}

// Votes 117 + 119: the anonymous Burrow a fork shares. Its backing is the lazy
// one above; the type and the record are set while this is the only reference,
// so no mapping, fault or free can see the Burrow without both.
struct Burrow *burrow_create_anon_shared(size_t size, struct AddrSpace *payer,
                                         bool exempt) {
    struct Burrow *v = burrow_create_anon_lazy(size);
    if (!v) return NULL;
    v->type = BURROW_TYPE_ANON_SHARED;
    burrow_futex_id_set(v);
    burrow_payer_set(v, payer, exempt);
    return v;
}

struct Burrow *burrow_create_waterhole(size_t size, bool exempt) {
    if (size == 0 || size > (size_t)WATERHOLE_PAGES_MAX * PAGE_SIZE) return NULL;
    struct Burrow *v = burrow_create_anon_lazy(size);
    if (!v) return NULL;
    v->type = BURROW_TYPE_WATERHOLE;
    burrow_futex_id_set(v);
    for (size_t slot = 0; slot < v->page_count; slot++) {
        if (sched_loop_pause(slot)) {
            burrow_unref(v);
            return NULL;
        }
        struct page *pg = alloc_user_pages(0, KP_ZERO, exempt);
        // No payer for the nodes: the pool alone counts them.
        if (!pg || pagemap_install_paid(&v->pm, &v->lock, slot, pg, NULL, exempt, NULL) != 0) {
            if (pg) free_pages(pg, 0);
            burrow_unref(v);
            return NULL;
        }
    }
    return v;
}

// I-42 / CL-7k, B-2a: the dual-mappable CODE Burrow (docs/JIT-ON-WX-DESIGN.md).
// Backing is byte-identical to burrow_create_anon_lazy -- the sparse pagemap,
// every page demand-zeroed on first touch -- and deliberately so: the type is an
// ADMISSIBILITY token, not a different allocator. Keeping the backing identical
// means the CODE arm of every downstream switch (free, acquire-liveness,
// demand-page) is the ANON_LAZY arm, so the type adds a gate without adding a
// lifetime. The one thing the demand-page arm adds for CODE is the I-cache
// invalidation of each page it commits, before any PTE can name it.
//
// Lazy rather than one contiguous chunk because a JIT's region is a RESERVATION
// (JavaScriptCore reserves its whole executable pool up front and fills it as it
// compiles): an eager region charged and zeroed the whole pool at startup, and
// needed a physically contiguous buddy block to do it.
struct Burrow *burrow_create_code(size_t size) {
    if (!g_vmo_cache) extinction("burrow_create_code before burrow_init");
    if (size == 0)    return NULL;
    // Same overflow guard as burrow_create_anon_lazy: size + PAGE_SIZE - 1 must
    // not wrap, or an enormous request would silently become a tiny page_count.
    if (size > SIZE_MAX - (PAGE_SIZE - 1)) return NULL;

    size_t page_count = (size + PAGE_SIZE - 1) / PAGE_SIZE;

    struct Burrow *v = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!v) return NULL;
    if (pagemap_init(&v->pm, page_count) != 0) {
        kmem_cache_free(g_vmo_cache, v);
        return NULL;
    }

    v->magic         = VMO_MAGIC;
    v->type          = BURROW_TYPE_CODE;
    v->size          = page_count * PAGE_SIZE;
    v->page_count    = page_count;
    v->handle_count  = 1;            // construction reference
    v->mapping_count = 0;
    v->pages         = NULL;         // LAZY: no contiguous alloc_pages chunk
    v->order         = 0;
    g_vmo_created++;
    return v;
}

// LINEAGE L-4a: pre-populate a run of ANON_LAZY slots (see burrow.h for the
// contract). Structurally the demand-zero fault arm's body, hoisted to exec time
// and run over a range instead of one slot -- same charge, same alloc, same
// install-once, same "buddy is never entered under v->lock" discipline.
int burrow_lazy_populate(struct AddrSpace *as, bool exempt, struct Burrow *v,
                         size_t first, size_t n) {
    if (!as || !v)                            return -1;
    if (v->magic != VMO_MAGIC)                return -1;
    if (v->type != BURROW_TYPE_ANON_LAZY)     return -1;
    if (!pagemap_live(&v->pm))                return -1;
    if (n == 0)                               return 0;
    // Range within the Burrow, written so neither term can overflow.
    if (first >= v->page_count)               return -1;
    if (n > v->page_count - first)            return -1;
    if (n > 0xFFFFFFFFull)                    return -1;   // the u32 charge argument

    // Charge the WHOLE run before allocating anything: the cap decision has to see
    // the entire request, or a run straddling the budget would populate its
    // first half and only then discover it cannot finish. as->lock is the stated
    // precondition of addrspace_charge_pages -- it is what makes the cap exact
    // against a sibling charge on the same address space.
    spin_lock(&as->lock);
    bool charged = addrspace_charge_pages(as, (u32)n, exempt);
    spin_unlock(&as->lock);
    if (!charged)                             return -1;   // over cap -> caller -ENOMEM

    size_t done = 0;
    for (; done < n; done++) {
        if (done > 0 && sched_loop_pause(done - 1)) break;   // dying -> unwind below
        // alloc OUTSIDE v->lock: alloc_pages takes the buddy lock, and burrow.c's
        // leaf-lock discipline keeps the buddy strictly below v->lock (the same
        // reason burrow_decommit frees after unlocking).
        struct page *pg = alloc_user_pages(0, KP_ZERO, exempt);
        if (!pg) break;                       // OOM / pool refusal -> unwind below

        // LINEAGE L-4b: entry site 1 of 3. ESTABLISH the COW share before the
        // page becomes reachable through the slot -- a page just out of the
        // buddy carries its previous owner's count, and inheriting that would
        // free a page some other address space still maps. Done here, while pg
        // is still private to this call, so it needs no nesting under v->lock.
        cow_page_set_sole(pg);

        // The install charges the nodes it allocates to `as` on top of the
        // run's own charge, and refuses (nothing installed) on a cap hit or
        // a node OOM -- the unwind below then returns the run's charge.
        struct page *winner = NULL;
        int irc = pagemap_install(&v->pm, &v->lock, first + done, pg, as, exempt, &winner);
        if (irc < 0) { free_pages(pg, 0); break; }
        bool installed = (irc == 0);

        if (!installed) {
            // The slot was ALREADY resident. exec populates each run exactly once
            // and the Burrow is private to it, so this is a caller bug rather than a
            // race -- fail closed instead of silently leaving the run's charge
            // describing more pages than this call actually installed.
            free_pages(pg, 0);                // outside v->lock (leaf order)
            break;
        }
    }

    if (done != n) {
        // All-or-nothing: undo exactly what this call did, so the Burrow is left as
        // it was found and a caller that gives up can simply burrow_unref.
        for (size_t i = 0; i < done; i++) {
            (void)sched_loop_pause(i);
            struct page *pg = NULL;
            struct page *freed[PAGEMAP_MAX_DEPTH];
            u32 nfreed = 0;
            pagemap_take(&v->pm, &v->lock, first + i, as, &pg, freed, &nfreed);
            for (u32 k = 0; k < nfreed; k++) free_pages(freed[k], 0);   // outside v->lock
            // These pages WERE in slots, so they leave through the share count
            // rather than by a direct free: the rule this file keeps is that a
            // page in a slot is released with cow_page_put and freed only when
            // that put reports the last holder. Nothing can have taken a share
            // of these (the Burrow is private to a caller that is still inside
            // this call), so the put always reports last -- but routing it here
            // anyway is what keeps the rule checkable by inspection.
            if (pg && cow_page_put(pg))
                free_pages(pg, 0);            // outside v->lock (leaf order)
        }
        spin_lock(&as->lock);
        addrspace_uncharge_pages(as, (u32)n); // the whole charge, matching the grant
        spin_unlock(&as->lock);
        return -1;
    }
    return 0;
}

// LINEAGE L-4b: dupseg. See burrow.h for why a fork clones the Burrow instead of
// sharing a reference to it, and cow.h for why that forces the share count onto
// the page.
struct Burrow *burrow_clone_empty(const struct Burrow *src) {
    if (!g_vmo_cache)                       extinction("burrow_clone_empty before burrow_init");
    if (!src)                               return NULL;
    if (src->magic != VMO_MAGIC)            return NULL;
    if (src->type != BURROW_TYPE_ANON_LAZY) return NULL;
    if (!pagemap_live(&src->pm))            return NULL;
    if (src->page_count == 0)               return NULL;

    struct Burrow *dst = kmem_cache_alloc(g_vmo_cache, KP_ZERO);
    if (!dst) return NULL;
    if (pagemap_init(&dst->pm, src->page_count) != 0) {
        kmem_cache_free(g_vmo_cache, dst);
        return NULL;
    }
    dst->magic         = VMO_MAGIC;
    dst->type          = BURROW_TYPE_ANON_LAZY;
    dst->size          = src->size;
    dst->page_count    = src->page_count;
    dst->handle_count  = 1;              // construction reference, as at create
    dst->mapping_count = 0;
    dst->pages         = NULL;
    dst->order         = 0;

    g_vmo_created++;
    return dst;
}

int burrow_clone_some(struct AddrSpace *as, const struct Vma *v, struct Burrow *clone,
                      u64 at, u32 most, bool exempt, struct user_clear *c, u64 *stop) {
    struct Burrow *b = v->burrow;
    const size_t slot = (size_t)((v->burrow_offset + (at - v->vaddr_start)) / PAGE_SIZE);
    const size_t end  = slot + (size_t)((v->vaddr_end - at) / PAGE_SIZE);
    const size_t from = pagemap_next_resident(&b->pm, &b->lock, slot, end);
    *stop = v->vaddr_end;
    if (from >= end) return 0;
    size_t hi = pagemap_leaf_end(from);
    if (hi > end)         hi = end;
    if (hi - from > most) hi = from + most;
    *stop = at + (u64)(hi - slot) * PAGE_SIZE;
    (void)mmu_clear_user_range(as, at + (u64)(from - slot) * PAGE_SIZE, *stop, c);
    return pagemap_share_leaf(&clone->pm, &b->pm, &b->lock, from, hi, exempt, clone_take_share, NULL);
}

// LINEAGE L-4b: the COW break's commit. Kept here so the pagemap and v->lock stay
// burrow.c's alone; the share-count ordering around it is the caller's, and is
// spelled out in burrow.h.
bool burrow_lazy_swap_slot(struct Burrow *v, size_t slot,
                           struct page *expect, struct page *replacement) {
    if (!v)                               return false;
    if (v->magic != VMO_MAGIC)            return false;
    if (v->type != BURROW_TYPE_ANON_LAZY) return false;
    if (!expect || !replacement)          return false;
    if (!pagemap_live(&v->pm))            return false;
    return pagemap_swap(&v->pm, &v->lock, slot, expect, replacement);
}

// LINEAGE L-4a: the direct-map address of one resident ANON_LAZY slot. The
// caller-privacy precondition is stated in burrow.h and is what makes returning a
// raw page pointer sound here; no lock is taken because there is, by that
// precondition, nobody to race with.
void *burrow_lazy_slot_kva(struct Burrow *v, size_t slot) {
    if (!v)                                     return NULL;
    if (v->magic != VMO_MAGIC)                  return NULL;
    if (v->type != BURROW_TYPE_ANON_LAZY)       return NULL;
    if (!pagemap_live(&v->pm))                  return NULL;
    struct page *pg = pagemap_get(&v->pm, slot);
    return pg ? (void *)pa_to_kva(page_to_pa(pg)) : NULL;
}

// ARCH 6.5, adjacent anonymous mappings merge: see burrow.h for both
// contracts.
void burrow_lazy_bind_va0(struct Burrow *v, u64 va0) {
    if (!v || v->magic != VMO_MAGIC)
        extinction("burrow_lazy_bind_va0 of a corrupted BURROW");
    if (v->type != BURROW_TYPE_ANON_LAZY) return;
    spin_lock(&v->lock);
    if (!v->lazy_va0_set) {
        v->lazy_va0     = va0;
        v->lazy_va0_set = true;
    } else if (v->lazy_va0 != va0) {
        v->lazy_multi_bias = true;
    }
    spin_unlock(&v->lock);
}

int burrow_lazy_extend(struct AddrSpace *as, bool exempt, struct Burrow *v,
                       int maps_here, size_t first, size_t n) {
    if (!as || !v || n == 0)                     return -1;
    if (v->magic != VMO_MAGIC)                   return -1;
    if (v->type != BURROW_TYPE_ANON_LAZY)        return -1;
    if (!pagemap_live(&v->pm))                   return -1;
    // The new size in bytes must fit: end * PAGE_SIZE below.
    if (n > SIZE_MAX / PAGE_SIZE || first > SIZE_MAX / PAGE_SIZE - n) return -1;
    size_t end = first + n;

    spin_lock(&v->lock);
    int    handles = v->handle_count;
    int    maps    = v->mapping_count;
    bool   multi   = v->lazy_multi_bias;
    size_t pages   = v->page_count;
    spin_unlock(&v->lock);
    if (handles != 0)                            return -1;
    if (maps != maps_here)                       return -1;
    if (multi)                                   return -1;
    // Who claimed it pays for the size it had (retain.h).
    if (__atomic_load_n(&v->retain, __ATOMIC_ACQUIRE)) return -1;

    // ZERO READ over the slots that exist; the ones a growth adds are new.
    size_t have = end < pages ? end : pages;
    if (first < have && pagemap_next_resident(&v->pm, &v->lock, first, have) != have)
        extinction("burrow_lazy_extend: a slot no mapping covers still holds a page (NoOrphan broken)");

    if (end > pages) {
        if (pagemap_grow(&v->pm, &v->lock, end, as, exempt) != 0) return -1;
        spin_lock(&v->lock);
        v->page_count = end;
        v->size       = end * PAGE_SIZE;
        spin_unlock(&v->lock);
    }
    return 0;
}

// =============================================================================
// Votes 118 + 119: the payer record of a PRIVATE FILE Burrow or an ANON_SHARED
// one (burrow.h; ARCH 25.4, the REVENANT row's private-page charge addendum and
// the LINEAGE row's shared anonymous memory addendum; specs/payer.tla).
//
// One global leaf lock rather than v->lock: the record names an ADDRESS SPACE,
// and the space's teardown must reach every record that names it (its
// paid_burrows list) without holding the Burrows' own locks in some order. Taken
// with nothing acquired inside it -- the charge and refund are lock-free CAS
// loops on the space's counter -- so it nests under as->lock or v->lock and
// never the other way round. A FILE mint is a 9P read away and a shared
// anonymous one a page allocation away, and the hold is a few loads and a CAS,
// so one lock for the machine costs nothing that shows.
//
// The record's invariant: payer_charge_pages is the Burrow's resident page
// count, plus its linked pagemap nodes (votes 121 + 124), plus what each
// fill has charged and not yet installed -- at most one page per address space,
// and with it the nodes its slot's path lacks: the cluster charges slot by slot
// at its install, the single fill and the shared demand-zero fill their one
// page, each under the faulting space's as->lock with no sleep between the
// charge and the install, and a shared Burrow's sharers each fault under their
// own -- and a non-NULL payer has paid exactly payer_charge_pages. Every
// transition below keeps both halves.
// =============================================================================

static spin_lock_t g_payer_lock = SPIN_LOCK_INIT;

static void paid_link_locked(struct Burrow *v, struct AddrSpace *as, bool exempt) {
    v->payer        = as;
    v->payer_exempt = exempt;
    v->paid_prev    = NULL;
    v->paid_next    = as->paid_burrows;
    if (as->paid_burrows) as->paid_burrows->paid_prev = v;
    as->paid_burrows = v;
}

static void paid_unlink_locked(struct Burrow *v) {
    struct AddrSpace *as = v->payer;
    if (v->paid_prev) v->paid_prev->paid_next = v->paid_next;
    else              as->paid_burrows = v->paid_next;
    if (v->paid_next) v->paid_next->paid_prev = v->paid_prev;
    v->paid_next    = NULL;
    v->paid_prev    = NULL;
    v->payer        = NULL;
    v->payer_exempt = false;
}

void burrow_payer_set(struct Burrow *v, struct AddrSpace *as, bool exempt) {
    if (!v || (v->type != BURROW_TYPE_FILE && v->type != BURROW_TYPE_ANON_SHARED))
        extinction("burrow_payer_set on a Burrow that is neither FILE nor ANON_SHARED");
    spin_lock(&g_payer_lock);
    if (v->payer_record || v->payer)
        extinction("burrow_payer_set twice on one Burrow");
    v->payer_record = true;
    if (as) paid_link_locked(v, as, exempt);
    spin_unlock(&g_payer_lock);
}

// Who would pay a mint into `v` now, what that payer still owes before it can
// take one (a hand-over's residency), and whether the cap binds. The cap is
// waived only when both the payer and the faulter are exempt: the faulter's
// verdict decides every other charge a fault takes, and a payer's recorded
// exemption must not carry a non-exempt holder past it.
static struct AddrSpace *mint_payer_locked(struct Burrow *v, struct AddrSpace *faulter,
                                           bool exempt, u32 *owed, bool *pexempt,
                                           bool *capfree) {
    struct AddrSpace *payer = v->payer;
    *pexempt = v->payer_exempt;
    *owed    = 0;
    // A lapsed record: the faulter becomes the payer, and a payer pays the
    // whole residency -- the pages its dead predecessor paid for are still
    // resident, and the invariant says the payer has paid every one of them.
    if (!payer) {
        payer    = faulter;
        *pexempt = exempt;
        *owed    = v->payer_charge_pages;
    }
    *capfree = *pexempt && exempt;
    return payer;
}

// How many of `want` the payer could take now, after what it owes (0..want).
static u32 mint_take_locked(struct AddrSpace *payer, u32 owed, bool capfree, u32 want) {
    u32 take = want;
    if (!capfree) {
        u32 budget = __atomic_load_n(&payer->page_budget, __ATOMIC_RELAXED);
        u32 used   = __atomic_load_n(&payer->page_count,  __ATOMIC_RELAXED);
        u32 head   = budget > used ? budget - used : 0;
        if (head <= owed) return 0;                     // not even one page
        if (take > head - owed) take = head - owed;
    }
    if (take > 0xFFFFFFFFu - owed) return 0;            // the sum would wrap: refuse
    return take;
}

u32 burrow_mint_headroom(struct Burrow *v, struct AddrSpace *faulter, bool exempt,
                              u32 want) {
    if (!v || !v->payer_record || !faulter || want == 0) return 0;
    spin_lock(&g_payer_lock);
    u32 owed; bool pexempt, capfree;
    struct AddrSpace *payer = mint_payer_locked(v, faulter, exempt, &owed, &pexempt, &capfree);
    u32 take = mint_take_locked(payer, owed, capfree, want);
    spin_unlock(&g_payer_lock);
    return take;
}

// `all`: the whole of `want` or nothing (a path's nodes are no use in part).
static u32 mint_charge(struct Burrow *v, struct AddrSpace *faulter, bool exempt,
                       u32 want, bool all) {
    if (!v || !v->payer_record || !faulter || want == 0) return 0;
    spin_lock(&g_payer_lock);
    u32 owed; bool pexempt, capfree;
    struct AddrSpace *payer = mint_payer_locked(v, faulter, exempt, &owed, &pexempt, &capfree);
    u32 n = 0;
    for (;;) {
        u32 take = mint_take_locked(payer, owed, capfree, want);
        if (!take || (all && take < want)) break;
        // The CAS loop re-decides against the cap; a refusal here means the
        // count grew past this snapshot's headroom, so look again. Each lap
        // follows a charge that landed, so the loop ends.
        if (addrspace_charge_pages(payer, owed + take, capfree)) { n = take; break; }
        if (capfree) break;                             // only a wrapping counter refuses it
    }
    if (n) {
        if (payer != v->payer) paid_link_locked(v, payer, pexempt);
        v->payer_charge_pages += n;
    }
    spin_unlock(&g_payer_lock);
    return n;
}

u32 burrow_mint_charge(struct Burrow *v, struct AddrSpace *faulter, bool exempt,
                            u32 want) {
    return mint_charge(v, faulter, exempt, want, false);
}

// The node half of a mint (operator vote 121): the pagemap's nodes are charged
// through the record like the pages they index, so the payer pays them, a
// hand-over owes them, and the free refunds them with the rest. A node is
// freed only by pagemap_destroy (no path takes a slot out of a Burrow that
// carries a record), so nothing refunds one before the free does.
struct record_node_payer {
    struct Burrow    *v;
    struct AddrSpace *faulter;
};

static bool record_node_charge(void *ctx, u32 n, bool exempt) {
    struct record_node_payer *rp = ctx;
    return mint_charge(rp->v, rp->faulter, exempt, n, true) == n;
}

static void record_node_uncharge(void *ctx, u32 n) {
    struct record_node_payer *rp = ctx;
    burrow_mint_refund(rp->v, n);
}

int burrow_record_install(struct Burrow *v, struct AddrSpace *faulter, size_t slot,
                          struct page *pg, bool exempt, struct page **out_winner) {
    if (!v || !v->payer_record || !faulter)
        extinction("burrow_record_install without a payer record");
    struct record_node_payer rp = { v, faulter };
    struct pagemap_payer pp = { record_node_charge, record_node_uncharge, &rp, NULL };
    return pagemap_install_paid(&v->pm, &v->lock, slot, pg, &pp, exempt, out_winner);
}

void burrow_mint_refund(struct Burrow *v, u32 pages) {
    if (!v || pages == 0) return;
    spin_lock(&g_payer_lock);
    if (!v->payer_record || pages > v->payer_charge_pages) {
        spin_unlock(&g_payer_lock);
        extinction("burrow_mint_refund of pages the record does not hold");
    }
    v->payer_charge_pages -= pages;
    if (v->payer) addrspace_uncharge_pages(v->payer, pages);
    spin_unlock(&g_payer_lock);
}

bool burrow_payer_is(struct Burrow *v, const struct AddrSpace *as) {
    if (!v || !as || !v->payer_record) return false;
    spin_lock(&g_payer_lock);
    bool is = (v->payer == as);
    spin_unlock(&g_payer_lock);
    return is;
}

void burrow_payers_lapse(struct AddrSpace *as) {
    if (!as) return;
    // In pieces, for every mint of the machine takes this lock. Nobody adds a record to a
    // space whose last owner is gone; others may take theirs off meanwhile.
    for (;;) {
        spin_lock(&g_payer_lock);
        for (u32 i = 0; i < SCHED_LOOP_STRIDE && as->paid_burrows; i++)
            paid_unlink_locked(as->paid_burrows);   // the record keeps its count
        const bool more = as->paid_burrows != NULL;
        spin_unlock(&g_payer_lock);
        if (!more) return;
        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
    }
}

// The record's end, at the drop that ends the Burrow: in the hold of its last mapping's
// (burrow_release_mapping_settled_deferred), or else in the free arms. {h:0,m:0}, so no
// mint is in flight (a FILE faulter holds a handle pin across its fill; a shared one
// faults through a mapping, which holds the Burrow).
static void burrow_payer_release(struct Burrow *v) {
    spin_lock(&g_payer_lock);
    if (v->payer) {
        addrspace_uncharge_pages(v->payer, v->payer_charge_pages);
        paid_unlink_locked(v);
    }
    v->payer_charge_pages = 0;
    spin_unlock(&g_payer_lock);
}

#ifdef KERNEL_TESTS
u32 burrow_payer_charge_pages_for_test(struct Burrow *v) {
    spin_lock(&g_payer_lock);
    u32 n = v ? v->payer_charge_pages : 0;
    spin_unlock(&g_payer_lock);
    return n;
}
struct AddrSpace *burrow_payer_for_test(struct Burrow *v) {
    spin_lock(&g_payer_lock);
    struct AddrSpace *as = v ? v->payer : NULL;
    spin_unlock(&g_payer_lock);
    return as;
}
#endif

// Internal: release pages + struct when both counts have reached 0.
// The caller has already verified the precondition.
//
// P4-Ic1: type-dispatches between ANON (free_pages on the alloc_pages
// chunk) and MMIO (release the held KObj_MMIO ref; pages was NULL by
// construction). P4-Ic5b1b adds DMA (release the held KObj_DMA ref;
// pages was NULL on the Burrow — the page chunk lives on the KObj_DMA).
// The double-free guard differs per type:
//   - ANON: pages==NULL indicates already-freed → extinct.
//   - MMIO: kobj_mmio==NULL indicates already-freed → extinct.
//   - DMA:  kobj_dma==NULL indicates already-freed → extinct.
static void burrow_free_counted(struct Burrow *v, size_t *put) {
    if (v->magic != VMO_MAGIC)
        extinction("burrow_free_internal of corrupted BURROW");
    if (v->handle_count != 0)
        extinction("burrow_free_internal with handle_count > 0 (premature free; "
                   "specs/burrow.tla NoUseAfterFree violation)");
    if (v->mapping_count != 0)
        extinction("burrow_free_internal with mapping_count > 0 (premature free; "
                   "specs/burrow.tla NoUseAfterFree violation)");
    if (v->cached)
        extinction("burrow_free_internal of an image the cache still names (a drop too many)");

    switch (v->type) {
    case BURROW_TYPE_ANON:
        if (!v->pages)
            extinction("burrow_free_internal(ANON) with pages already NULL (double-free)");
        free_pages_in_turns(v->pages, v->order);
        v->pages = NULL;
        break;
    case BURROW_TYPE_MMIO:
        if (!v->kobj_mmio)
            extinction("burrow_free_internal(MMIO) with kobj_mmio already NULL (double-free)");
        // Drop the Burrow's reference to the KObj_MMIO. If the userspace
        // handle has already been closed (its own ref dropped), this
        // unref is the last one and triggers kobj_mmio_free_internal +
        // claim release. Otherwise the handle's ref keeps the kobj
        // alive and only the Burrow goes away.
        kobj_mmio_unref(v->kobj_mmio);
        v->kobj_mmio = NULL;
        if (v->kobj_pci) {
            kobj_pci_unref(v->kobj_pci);
            v->kobj_pci = NULL;
        }
        break;
    case BURROW_TYPE_DMA:
        if (!v->kobj_dma)
            extinction("burrow_free_internal(DMA) with kobj_dma already NULL (double-free)");
        // Drop the Burrow's reference to the KObj_DMA. Mirror of the
        // MMIO path: the user-handle's ref and the Burrow's ref are
        // independent; whichever drops last triggers
        // kobj_dma_free_internal + free_pages on the underlying chunk.
        kobj_dma_unref(v->kobj_dma);
        v->kobj_dma = NULL;
        break;
    case BURROW_TYPE_HOSTMEM:
        if (!v->kobj_pci)
            extinction("burrow_free_internal(HOSTMEM) with kobj_pci already NULL (double-free)");
        // Drop this hostmem mapping from the claim's live count FIRST (F1). The
        // server's KObj_PCI handle ref and this Burrow's ref are independent;
        // whichever drops last quiesces the claim (the last kobj_pci_unref ->
        // pci_release_bars_and_claim clears MEM_SPACE + releases each BAR's
        // KObj_MMIO). A live client mapping holds this ref, so the claim stays
        // alive across the server's handle_close.
        // F1 (FIXED): owner-DEATH quiesces DMA-only while hostmem_burrows > 0
        // (BUS_MASTER cleared, MEM_SPACE kept), so a client's live mapping never
        // observes a MEM-decode-disabled BAR. MEM_SPACE clears HERE, at the last
        // unref -- i.e. AFTER the mapping is gone. Decrement before the unref so
        // a concurrent owner-death sees the true count.
        __atomic_fetch_sub(&v->kobj_pci->hostmem_burrows, 1u, __ATOMIC_RELAXED);
        kobj_pci_unref(v->kobj_pci);
        v->kobj_pci = NULL;
        break;
    case BURROW_TYPE_FILE:
        // REVENANT / I-36: free every resident demand-paged page (order 0
        // each), then the sparse array, then let the backing Spoor go.
        // Runs at {handle_count==0 && mapping_count==0}, so no VMA maps this
        // Burrow and no concurrent fault touches the pagemap -- the walk needs no
        // lock. The Spoor's last drop runs dev->close, which may sleep;
        // burrow_free_internal runs OUTSIDE v->lock (leaf discipline), so the
        // sleep is safe. The spoor==NULL double-free guard mirrors MMIO/DMA.
        if (!v->spoor)
            extinction("burrow_free_internal(FILE) with spoor already NULL (double-free)");
        // Vote 118: a private image's record is refunded whole, to whoever
        // pays it now -- the last mapping to go may be any holder's. Its
        // nodes are in the record (vote 124), so destroying them owes nothing
        // more; no path strips a private image's slots (it is never cached).
        if (v->payer_record)
            burrow_payer_release(v);
        // An image that the cache let go of has none left: spare pages go in steps (image.c).
        if (v->spare)
            extinction("burrow_free_internal(FILE) with pages that count as spare");
        if (pagemap_live(&v->pm))
            pagemap_destroy(&v->pm, file_put_page, put);
        if (v->spoor_kept) spoor_unkeep(v->spoor);
        else               spoor_clunk(v->spoor);
        v->spoor = NULL;
        break;
    case BURROW_TYPE_ANON_LAZY:
    case BURROW_TYPE_CODE:
        // I-42 (B-2a): a CODE Burrow's backing IS an ANON_LAZY Burrow's, so it
        // frees identically; the type differs only in what it AUTHORIZES (an RX
        // alias). Both of its aliases are gone before this runs -- the #847 dual
        // count reaches {0,0} only after each alias's vma_free -- and
        // SYS_JIT_DESTROY uncharged the region's footprint as it unmapped them.
        //
        // Overcommit / I-32: free every resident demand-zeroed page (order 0 each),
        // then the pagemap's nodes. Runs at {handle_count==0 && mapping_count==0},
        // so no VMA maps this Burrow and no concurrent faulter touches the pagemap
        // -- the walk needs no lock (mirrors the FILE arm, minus the spoor_clunk;
        // no kobj). The not-live double-free guard mirrors ANON's pages==NULL.
        // NOTE: the page_count for any STILL-resident page (and node) is settled
        // by the caller BEFORE this runs -- the range detach and the decommit
        // release their overlap first (specs/capacity.tla, NoOrphan), and a dying
        // address space returns whatever it still holds to the pool
        // (addrspace_unref); burrow_free_internal is Proc-agnostic so it cannot
        // uncharge.
        if (!pagemap_live(&v->pm))
            extinction("burrow_free_internal(ANON_LAZY/CODE) with the pagemap already destroyed (double-free)");
        // LINEAGE L-4b: a page here may be COW-shared with a Burrow this
        // fork's sibling holds, so the free is CONDITIONAL (lazy_put_page) --
        // the page returns to the buddy only when this was its last holder.
        // The walk itself needs no lock (this runs at handle_count == 0 &&
        // mapping_count == 0, so nothing maps this Burrow), but cow_page_put
        // does take the global COW lock, because the OTHER holder is reachable
        // from a live address space and may be putting the same page
        // concurrently. B-1a': the map's nodes go with it -- UNCHARGED, which
        // is why every unmapping path releases its slots before the Burrow can
        // reach here (specs/capacity.tla, NoOrphan): a Burrow freed through a
        // detach arrives empty.
        pagemap_destroy(&v->pm, lazy_put_page, put);
        break;
    case BURROW_TYPE_ANON_SHARED:
        // Votes 117 + 119: the last mapping in any space is gone, so the
        // pages go now and not before (I-7) -- no unmap released one, since a
        // sharer's unmap cannot know whether another space still maps the
        // page. The record is refunded whole, to whoever pays it now (the
        // last mapping may be any sharer's). The pages are this Burrow's
        // alone (a fork shares the Burrow, never clones it), so the free is
        // plain; the map's nodes are in the record too (vote 121), so the
        // refund covers them and destroying them owes nothing more.
        if (!pagemap_live(&v->pm))
            extinction("burrow_free_internal(ANON_SHARED) with the pagemap already destroyed (double-free)");
        if (v->payer_record)
            burrow_payer_release(v);
        pagemap_destroy(&v->pm, file_put_page, put);
        break;
    case BURROW_TYPE_WATERHOLE:
        // The last handle and the last mapping are gone, in every process (I-7).
        // Whoever was counted for it was counted by its handles and its mappings.
        if (!pagemap_live(&v->pm))
            extinction("burrow_free_internal(WATERHOLE) with the pagemap already destroyed (double-free)");
        pagemap_destroy(&v->pm, file_put_page, put);
        break;
    case BURROW_TYPE_INVALID:
    default:
        extinction("burrow_free_internal: invalid burrow type");
    }

    // P4-N R13 F213 close: clobber magic before returning the slot to
    // SLUB. Sibling kobjs (kobj_mmio, kobj_dma) clobber per R9 F148. The
    // free wipes the slot as well, but only after this: a stale pointer that
    // burrow_ref or burrow_acquire_mapping meets from here on has no valid
    // VMO_MAGIC, and the use after free extincts loudly.
    v->magic = 0;

    retain_object_gone(&v->retain);
    kmem_cache_free(g_vmo_cache, v);
    g_vmo_destroyed++;
}
static void burrow_free_internal(struct Burrow *v) {
    size_t put = 0;
    burrow_free_counted(v, &put);
}

// =============================================================================
// Refcount ops.
// =============================================================================

// Under v->lock, after a change of who holds `v`. A page that is taken off while the cache alone does
// takes its count along (burrow_image_strip).
// The pool can have an idle image's pages for the asking (image_cache_reclaim), so they are not in
// anybody's way there.
// With the nodes over them, which go with the last page below each: no node stands without one.
static u32 image_pages_locked(const struct Burrow *v) {
    return pagemap_live(&v->pm) ? (u32)pagemap_resident(&v->pm) + pagemap_node_count(&v->pm) : 0u;
}
static void spare_settle_locked(struct Burrow *v) {
    const bool idle = v->cached && v->handle_count == 1 && v->mapping_count == 0;
    const u32  now  = idle ? image_pages_locked(v) : 0u;
    if (now == v->spare) return;
    capacity_spare_moved(v->spare, now);
    v->spare = now;
}
#ifdef KERNEL_TESTS
u32 burrow_image_pages_for_test(struct Burrow *v) {
    spin_lock(&v->lock);
    const u32 n = image_pages_locked(v);
    spin_unlock(&v->lock);
    return n;
}
void burrow_uncached_for_test(struct Burrow *v) {
    spin_lock(&v->lock);
    v->cached = false;
    spare_settle_locked(v);
    spin_unlock(&v->lock);
}
#endif

void burrow_ref(struct Burrow *v) {
    if (!v)                       extinction("burrow_ref(NULL)");
    if (v->magic != VMO_MAGIC)    extinction("burrow_ref of corrupted BURROW");

    // #847: the both-counts-zero check + the increment run under v->lock so a
    // sibling thread's concurrent unref / release_mapping can neither
    // torn-update the count nor race the free decision.
    spin_lock(&v->lock);
    // Defensive: both counts 0 means already-freed; ref-ing resurrects a dead
    // identity (UAF-class). Coherent under the lock.
    if (v->handle_count == 0 && v->mapping_count == 0) {
        spin_unlock(&v->lock);
        extinction("burrow_ref on BURROW with both counts=0 (already freed?)");
    }
    v->handle_count++;
    spare_settle_locked(v);
    spin_unlock(&v->lock);
}

void burrow_note_written_past(struct Burrow *v) {
    spin_lock(&v->lock);
    v->written_past = true;
    spin_unlock(&v->lock);
}

// #847: decrement + the dual-counter free decision under v->lock, free OUTSIDE
// it (leaf discipline -- see file header). Dual-check: free only when BOTH
// counts reach 0, which maps to the spec's NoUseAfterFree iff invariant --
// premature free violates (counts > 0 and pages dead), delayed free violates
// (counts = 0 and pages alive), and exactly one racing unref/release_mapping
// sees the 0,0 edge.
//
// AS-R9 self-audit: that decision now lives in ONE place --
// burrow_unref_settled_in -- and this is it with no payer, so the {0,0} rule
// cannot drift between the settled and unsettled spellings. A charge-settling
// caller wants the settled form directly; this one exists for the callers that
// hold no charge record.
VISIBLE_IF_KERNEL_TESTS
bool burrow_unref_freed(struct Burrow *v) {
    return burrow_unref_settled_in(v, NULL, NULL);
}

void burrow_unref(struct Burrow *v) { (void)burrow_unref_freed(v); }

void burrow_acquire_mapping(struct Burrow *v) {
    if (!v)                       extinction("burrow_acquire_mapping(NULL)");
    if (v->magic != VMO_MAGIC)    extinction("burrow_acquire_mapping of corrupted BURROW");

    // #847 / RW-1 C-F4: the both-counts-zero resurrection guard + the per-type
    // liveness read + the count mutation ALL run under v->lock, mirroring
    // burrow_ref. (Previously the liveness switch read create-immutable fields
    // outside the lock -- safe at v1.0 because the sole caller holds a handle,
    // but a latent race once a sibling can free the backing resource. Moving it
    // inside the lock + adding the zero-zero guard closes it.)
    spin_lock(&v->lock);
    // Defensive: both counts 0 means already-freed; acquiring resurrects a dead
    // identity (UAF-class). Coherent under the lock (mirror burrow_ref).
    if (v->handle_count == 0 && v->mapping_count == 0) {
        spin_unlock(&v->lock);
        extinction("burrow_acquire_mapping on BURROW with both counts=0 (already freed?)");
    }
    // P4-Ic1: per-type liveness. ANON: pages alive; MMIO/DMA: the kobj held.
    switch (v->type) {
    case BURROW_TYPE_ANON:
        if (!v->pages) {
            spin_unlock(&v->lock);
            extinction("burrow_acquire_mapping of ANON BURROW with NULL pages (UAF)");
        }
        break;
    case BURROW_TYPE_MMIO:
        if (!v->kobj_mmio) {
            spin_unlock(&v->lock);
            extinction("burrow_acquire_mapping of MMIO BURROW with NULL kobj_mmio (UAF)");
        }
        break;
    case BURROW_TYPE_DMA:
        if (!v->kobj_dma) {
            spin_unlock(&v->lock);
            extinction("burrow_acquire_mapping of DMA BURROW with NULL kobj_dma (UAF)");
        }
        break;
    case BURROW_TYPE_HOSTMEM:
        if (!v->kobj_pci) {
            spin_unlock(&v->lock);
            extinction("burrow_acquire_mapping of HOSTMEM BURROW with NULL kobj_pci (UAF)");
        }
        break;
    case BURROW_TYPE_FILE:
        // REVENANT / I-36: liveness is the pinned backing Spoor. The pagemap MAY
        // be empty (no page faulted in yet) -- the normal fresh-mapping
        // state, not a UAF. spoor==NULL only post-free (the {0,0} resurrection
        // guard above already covers the freed case).
        if (!v->spoor) {
            spin_unlock(&v->lock);
            extinction("burrow_acquire_mapping of FILE BURROW with NULL spoor (UAF)");
        }
        break;
    case BURROW_TYPE_ANON_LAZY:
    case BURROW_TYPE_CODE:
    case BURROW_TYPE_ANON_SHARED:
    case BURROW_TYPE_WATERHOLE:
        // Overcommit: liveness is the pagemap. It MAY be empty (no page faulted
        // in yet, or fully decommitted) -- the normal state, not a UAF (mirror
        // FILE). Not live only post-free (the {0,0} resurrection guard above
        // already covers the freed case). I-42: CODE has the same backing, and
        // so does ANON_SHARED (votes 117 + 119), whose second mapping is a fork's.
        if (!pagemap_live(&v->pm)) {
            spin_unlock(&v->lock);
            extinction("burrow_acquire_mapping of ANON_LAZY/CODE/ANON_SHARED/WATERHOLE BURROW with a dead pagemap (UAF)");
        }
        break;
    case BURROW_TYPE_INVALID:
    default:
        spin_unlock(&v->lock);
        extinction("burrow_acquire_mapping: invalid burrow type");
    }
    v->mapping_count++;
    spin_unlock(&v->lock);
}

// #847: symmetric with burrow_unref -- decrement + dual-check under v->lock,
// free outside. AS-R9 self-audit: the decision lives once, in
// burrow_release_mapping_settled_deferred; this is it with no payer, plus the
// inline free its non-deferred contract promises.
bool burrow_release_mapping_freed(struct Burrow *v) {
    struct Burrow *owed = burrow_release_mapping_settled_deferred(v, NULL, false, false, NULL);
    bool freed = owed && burrow_handle_count(owed) == 0;
    burrow_free_deferred(owed);
    return freed;
}

#ifdef KERNEL_TESTS
void burrow_release_mapping(struct Burrow *v) { (void)burrow_release_mapping_freed(v); }
#endif // KERNEL_TESTS

// D-3c F1: free a Burrow the caller took off a deferred-free stack. Runs the
// same burrow_free_internal every unref/release-mapping funnels into -- but at
// a point where NO lock is held, so a sleeping teardown is legal. The {0,0}
// state was established under v->lock by burrow_release_mapping_settled_deferred
// and nothing else can reach the Burrow, so no re-check is needed. One that came with a
// handle reference is alive: that reference's drop asks the image cache to let it go.
// One count for the chain, a Burrow counting for a page: many small ones are as long.
void burrow_free_deferred(struct Burrow *v) {
    size_t put = 0;
    while (v) {
        if (v->magic != VMO_MAGIC)
            extinction("burrow_free_deferred of corrupted BURROW (double free?)");
        struct Burrow *n = v->deferred_free_next;
        v->deferred_free_next = NULL;
        if (burrow_handle_count(v) > 0) {
            burrow_unref(v);
            if (n) put |= SCHED_LOOP_STRIDE - 1u;       // its pages are in no count: an offer
        } else {
            burrow_free_counted(v, &put);
        }
        sched_loop_offer(put++);
        v = n;
    }
}

// =============================================================================
// #131/#132: the I-32 charge record. See burrow.h for the contract + the
// rationale (a Burrow's TYPE tells you the region's shape, never who paid).
//
// Everything below runs under v->lock -- a leaf, and the same lock the dual
// refcount uses. AS-R9: the claim runs INSIDE the drop's own hold of it, so the
// charge decision and the free decision are one atomic step.
// =============================================================================

void burrow_charge_record(struct Burrow *v, const struct Proc *p, u32 pages) {
    if (!v || !p || !p->as || pages == 0) return;
    if (v->magic != VMO_MAGIC)
        extinction("burrow_charge_record on corrupted BURROW (use-after-free?)");
    spin_lock(&v->lock);
    v->charge_as_id = p->as->id;
    v->charge_pages = pages;
    spin_unlock(&v->lock);
}

// The claim itself, with v->lock ALREADY held: the settled drops below take it
// inside the critical section that decides finality, which is the whole point
// of AS-R9.
static u32 burrow_charge_claim_locked(struct Burrow *v, const struct AddrSpace *as) {
    if (!as) return 0;
    // charge_pages -- not charge_as_id -- is the "held" sentinel: a charge of
    // zero pages is meaningless, so zero pages IS "nothing held". The key is
    // the ADDRESS SPACE that paid (B-1a' audit F4): a pid survives exec, and a
    // handle that outlives the outgoing space (a non-CLOEXEC Loom) would
    // otherwise refund against the successor's space, which never paid.
    // A kernel pin can retain the exact payer after its final Proc exits, so
    // the settled drops pass this AddrSpace, never a dead Proc pointer. A
    // record whose space has died is never claimed -- that space's count died
    // with it and the region's pages return to the pool when they are freed
    // -- so there is nothing left to settle and the record simply stays.
    if (v->charge_pages != 0 && v->charge_as_id == as->id) {
        u32 pages       = v->charge_pages;
        v->charge_as_id = 0;
        v->charge_pages = 0;
        return pages;
    }
    return 0;
}

#ifdef KERNEL_TESTS
static const struct Burrow *hold_hook_of;
static void (*hold_hook)(const struct Burrow *, enum burrow_hold);
void burrow_hold_hook_for_test(const struct Burrow *v, void (*hook)(const struct Burrow *, enum burrow_hold)) {
    __atomic_store_n(&hold_hook_of, v, __ATOMIC_RELAXED);
    __atomic_store_n(&hold_hook, hook, __ATOMIC_RELEASE);
}
static void hold_gap(const struct Burrow *v, enum burrow_hold at) {
    void (*hook)(const struct Burrow *, enum burrow_hold) = __atomic_load_n(&hold_hook, __ATOMIC_ACQUIRE);
    const struct Burrow *of = __atomic_load_n(&hold_hook_of, __ATOMIC_RELAXED);
    if (hook && (!of || of == v)) hook(v, at);
}
#else
static inline void hold_gap(const struct Burrow *v, enum burrow_hold at) { (void)v; (void)at; }
#endif

// The mark and the look at the counts are one hold of v->lock, and so is a drop with its
// look at the mark: whichever of the two comes second sees the other.
bool burrow_lose_name(struct Burrow *v) {
    if (!v || v->magic != VMO_MAGIC || v->type != BURROW_TYPE_FILE)
        extinction("burrow_lose_name of no live FILE BURROW");
    hold_gap(v, BURROW_BEFORE_MARK);
    spin_lock(&v->lock);
    v->unnamed = true;
    bool idle = v->handle_count == 1 && v->mapping_count == 0;
    spin_unlock(&v->lock);
    hold_gap(v, BURROW_AFTER_MARK);
    return idle;
}

bool burrow_idle(struct Burrow *v) {
    if (!v || v->magic != VMO_MAGIC) extinction("burrow_idle of no live BURROW");
    spin_lock(&v->lock);
    const bool idle = v->handle_count == 1 && v->mapping_count == 0;
    spin_unlock(&v->lock);
    return idle;
}

// Under v->lock, after a drop: is the cache's own hold on this image all that is left, on
// a file that lost a name (burrow_lose_name), or of a session nobody can open again
// (Dev.unheld)? Then the cache is asked to let it go. The session's last holder reads these
// counts once it is gone (attached_let_go): the fences make one of the two see the other.
static bool burrow_only_cached_locked(const struct Burrow *v) {
    if (v->type != BURROW_TYPE_FILE || v->handle_count != 1 || v->mapping_count != 0 ||
        !v->spoor_kept)
        return false;
    if (v->unnamed) return true;
    const struct Dev *d = v->spoor->dev;
    if (!d || !d->unheld) return false;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return d->unheld(v->spoor);
}

// AS-R9: the settled handle drop. The decrement, the dual-counter free decision
// and the charge claim all run in ONE hold of v->lock, so no other holder can
// interleave between "this drop was not the last" and the settlement of the
// record -- the window that made the old claim-drop-restore sequence a
// use-after-free write (see the contract in burrow.h). The free runs outside
// the lock, leaf discipline as everywhere else, and `v` is not touched after it.
bool burrow_unref_charged(struct Burrow *v, struct burrow_charge *out) {
    *out = (struct burrow_charge){ 0, 0 };
    if (!v) return false;                      // NULL-safe, mirroring burrow_unref_freed
    if (v->magic != VMO_MAGIC)
        extinction("burrow_unref of corrupted BURROW (use-after-free?)");
    spin_lock(&v->lock);
    if (v->handle_count <= 0) {
        spin_unlock(&v->lock);
        extinction("burrow_unref of zero-ref BURROW");
    }
    v->handle_count--;
    bool should_free = (v->handle_count == 0 && v->mapping_count == 0);
    // Take the record ONLY on the drop that ends the payer's occupancy. Another drop
    // leaves it in place for whoever does end it -- the old code cleared it here
    // and put it back afterwards, which is exactly how a racing final holder
    // came to read an empty record and refund nothing.
    if (should_free || (v->handle_count == 0 && v->payer_unmapped)) {
        *out = (struct burrow_charge){ v->charge_as_id, v->charge_pages };
        v->charge_as_id = 0;
        v->charge_pages = 0;
    }
    if (!should_free) spare_settle_locked(v);   // an idle image's pages are spare until each is freed
    bool let_go = !should_free && burrow_only_cached_locked(v);
    int  dc     = let_go ? v->spoor->dc    : 0;
    u64  devno  = let_go ? v->spoor->devno : 0;
    bool unnamed = v->unnamed;
    spin_unlock(&v->lock);
    hold_gap(v, BURROW_AFTER_DROP);

    if (should_free)
        burrow_free_internal(v);
    else if (let_go && unnamed)
        image_cache_reclaim_unnamed(dc, devno);
    else if (let_go)
        (void)image_cache_reclaim_dev(dc, devno);
    return should_free;
}

void burrow_shared_charged(struct Burrow *v, struct burrow_charge *out) {
    *out = (struct burrow_charge){ 0, 0 };
    if (v->magic != VMO_MAGIC) extinction("burrow_shared_charged of corrupted BURROW (use-after-free?)");
    spin_lock(&v->lock);
    if (v->shared_out && v->payer_unmapped) {
        *out = (struct burrow_charge){ v->charge_as_id, v->charge_pages };
        v->charge_as_id = 0;
        v->charge_pages = 0;
    }
    spin_unlock(&v->lock);
}

bool burrow_unref_settled_in(struct Burrow *v, const struct AddrSpace *payer,
                             u32 *out_refund) {
    struct burrow_charge paid;
    bool freed = burrow_unref_charged(v, &paid);
    if (out_refund) *out_refund = payer && paid.as_id == payer->id ? paid.pages : 0;
    return freed;
}

bool burrow_unref_settled(struct Burrow *v, const struct Proc *payer, u32 *out_refund) {
    return burrow_unref_settled_in(v, payer ? payer->as : NULL, out_refund);
}

// D-3c F1: the deferred mapping drop. Drops the mapping ref under v->lock and,
// if that was the last ref, returns the now-dead Burrow WITHOUT freeing it --
// the caller (holding as->lock) pushes it onto a local stack and calls
// burrow_free_deferred after the unlock, so the FILE arm's possibly-sleeping
// spoor_clunk never runs under a spinlock. Returns NULL when the Burrow
// survives, but for an image that the cache should let go: that one comes back alive,
// with a handle reference for burrow_free_deferred to drop. AS-R9: the charge decision is folded into the same critical
// section; a NULL payer settles nothing.
struct Burrow *burrow_release_mapping_settled_deferred(struct Burrow *v,
                                                       const struct AddrSpace *payer,
                                                       bool last, bool whole,
                                                       u32 *out_refund) {
    if (out_refund) *out_refund = 0;
    if (!v)                       extinction("burrow_release_mapping(NULL)");
    if (v->magic != VMO_MAGIC)
        extinction("burrow_release_mapping of corrupted BURROW (use-after-free?)");
    spin_lock(&v->lock);
    if (v->mapping_count <= 0) {
        spin_unlock(&v->lock);
        extinction("burrow_release_mapping of zero-mapping BURROW");
    }
    v->mapping_count--;
    bool should_free = (v->handle_count == 0 && v->mapping_count == 0);
    // The payer's last mapping settles even when the drop does not free the region:
    // the mapping that survives is in a space that cannot name the payer, so there is
    // no later settler. A handle may be the payer's own, whose drop settles if it frees
    // the region; one that shared the region out does not wait for it. shared_out is
    // monotonic false -> true, so observing it here rather than before the drop can only
    // ADD a reason to settle.
    bool settles = should_free || (last && (v->handle_count == 0 || v->shared_out));
    u32  refund  = settles ? burrow_charge_claim_locked(v, payer) : 0;
    if (last && !settles && payer && v->charge_pages != 0 && v->charge_as_id == payer->id) v->payer_unmapped = true;
    if (whole && last) refund += (u32)burrow_backing_pages(v->size);
    // The cache cannot be asked from here: its lock comes before this one, and the file's
    // close may sleep. A handle reference carries the question to burrow_free_deferred.
    bool let_go = !should_free && burrow_only_cached_locked(v);
    if (let_go) v->handle_count++;
    spare_settle_locked(v);
    spin_unlock(&v->lock);
    // A payer's record goes back here too, like every other charge, and not with the free:
    // that comes after the hold, and a sibling that takes the lock in between finds the
    // budget as the unmap left it.
    if (should_free && v->payer_record) burrow_payer_release(v);

    if (out_refund) *out_refund = refund;
    return should_free || let_go ? v : NULL;
}

// =============================================================================
// P3-Db: high-level map / unmap into a Proc's address space.
// =============================================================================

int burrow_map(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length, u32 prot) {
    if (!p) return -1;
    return burrow_map_in(p->as, proc_resource_exempt(p), v, vaddr, length, prot);
}

// LINEAGE L-2: map into an explicit address space. burrow_map's ONLY use of the
// Proc was vma_insert's, so this is the whole of it -- the map installs no PTEs
// (a touch does, or burrow_fill) and touches no per-Proc state, which is what
// makes the exec load path address-space-agnostic once the target is threaded
// through. See vma.h for why exec needs a detached target.
int burrow_map_in(struct AddrSpace *as, bool exempt, struct Burrow *v,
                  u64 vaddr, size_t length, u32 prot) {
    if (!as || !v) return -1;
    if (length == 0) return -1;
    if (vaddr & (PAGE_SIZE - 1)) return -1;
    if (length & (PAGE_SIZE - 1)) return -1;
    // Overflow guard: vaddr + length must not wrap. The page-aligned
    // checks above bound `vaddr` and `length` to non-pathological values
    // but a sufficiently large `vaddr` near the top of the user-VA space
    // could still wrap.
    if (vaddr + length < vaddr) return -1;
    // R12-vaddr close of F180 (R12-DMA deferred): SYS_DMA_MAP accepted
    // vaddr ≥ 2^47, deferring rejection to mmu_install_user_pte (R10 F158
    // MMU-layer reject) — too late, because by then vma_alloc + vma_insert
    // had already populated the per-Proc tree. Reject at the VMA layer so
    // MMIO + DMA + anon callers fail uniformly before any state changes.
    _Static_assert(USER_VA_TOP == (1ull << 47),
        "USER_VA_TOP must equal mmu_install_user_pte's (vaddr >> 47) bound");
    if (vaddr + length > USER_VA_TOP) return -1;

    // The constraints (W+X reject, prot value) are the caller's doing. A NULL past
    // them is the slab's, a resource refusal the caller may report as one, and exec
    // must: its -1 says the image is at fault, and a shell runs that as a script.
    // vma_alloc takes burrow_acquire_mapping internally on success.
    if (!vma_args_ok(vaddr, vaddr + length, prot, v, /*offset=*/0)) return -1;
    struct Vma *vma = vma_alloc(vaddr, vaddr + length, prot, v, /*offset=*/0);
    if (!vma) return -(int)T_E_NOMEM;
    vma_payer_mark_fresh(as, vma);

    // vma_insert refuses an overlap (-1) or the VMA cap (-T_E_NOMEM: a resource
    // refusal the caller may report as one, B-1a' audit F18). Either way the
    // Vma is still owned by us -- vma_free releases the BURROW mapping ref
    // symmetrically.
    int irc = vma_insert_in(as, exempt, vma);
    if (irc != 0) {
        vma_free(vma);
        return irc == -(int)T_E_NOMEM ? irc : -1;
    }
    spin_lock(&v->lock);
    if (v->charge_as_id == as->id) v->payer_unmapped = false;
    spin_unlock(&v->lock);
    return 0;
}

// DISTRO D-3b: burrow_map_fixed -- install `v` over [vaddr, vaddr+length),
// replacing whatever is there. The surgery is vma_replace_gone_in (the range
// detach, then the insert); this wrapper owns only the address arithmetic (the
// same bounds burrow_map_in enforces). The last leaves go in the detach, after its
// refusals and before its first release: a PTE resolves without as->lock, so it
// must be gone before the page or mapping it justified. Those of a long window have
// gone ahead (burrow_unmap_ahead), so a call refused here may cost it re-faults.
int burrow_map_fixed(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length,
                     u32 prot, u64 burrow_offset, struct vma_gone *gone) {
    // F7 (re-audit round 3): mandatory -- a NULL would leak the replaced Burrows. Fail loud.
    if (!gone) extinction("burrow_map_fixed without gone (would leak the replaced Burrow)");
    *gone = (struct vma_gone){ 0 };
    if (!p || !p->as || !v)             return -(int)T_E_INVAL;
    if (vaddr + length < vaddr)         return -(int)T_E_INVAL;
    if (vaddr + length > USER_VA_TOP)   return -(int)T_E_INVAL;
    return vma_replace_gone_in(p->as, proc_resource_exempt(p), p, vaddr, (u64)length,
                               v, prot, burrow_offset, gone);
}

// Decides a protect and changes nothing: a refusal, 0 to go on, 1 for nothing to do.
static int protect_decide_in(struct AddrSpace *as, bool exempt,
                             u64 vaddr, size_t length, u32 prot, bool seal) {
    if (!as)                            return -(int)T_E_INVAL;
    if (length == 0)                    return -(int)T_E_INVAL;
    if (vaddr  & (PAGE_SIZE - 1))       return -(int)T_E_INVAL;
    if (length & (PAGE_SIZE - 1))       return -(int)T_E_INVAL;
    if (vaddr + length < vaddr)         return -(int)T_E_INVAL;
    if (vaddr + length > USER_VA_TOP)   return -(int)T_E_NOMEM;   // never mapped

    // Every refusal BEFORE the uninstall, so a refused call costs the range's
    // resident pages nothing -- not even a re-fault.
    int rc = vma_reprotect_precheck_in(as, vaddr, (u64)length, prot);
    if (rc != 0) return rc;
    // A no-op (every mapping already at `prot`, every ceiling too if sealing)
    // costs the range nothing: no uninstall, no cut, no headroom (audit F6).
    if (vma_reprotect_is_noop_in(as, vaddr, (u64)length, prot, seal)) return 1;
    // The I-32 headroom for the cut's pieces, BEFORE the uninstall: a cap hit
    // refuses changing nothing, not even a re-fault.
    return vma_reprotect_headroom_in(as, exempt, vaddr, (u64)length);
}

// B-1a: the permission ceiling's mutation. See burrow.h for the contract and
// vma.h for the all-or-nothing argument.
VISIBLE_IF_KERNEL_TESTS
int burrow_protect_in(struct AddrSpace *as, bool exempt,
                      u64 vaddr, size_t length, u32 prot, bool seal) {
    int rc = protect_decide_in(as, exempt, vaddr, length, prot, seal);
    if (rc != 0) return rc < 0 ? rc : 0;

    // Uninstall FIRST (the D-3b rule; addrspace_clone's argument): a
    // peer thread holding an installed writable PTE stores in hardware with no
    // fault and no lock, so the PTE must be gone before the prot that
    // justified it is. vma_uninstall_range_in allocates nothing and cannot
    // fail; idempotent on never-faulted pages; a FILE mapping's leaves refund
    // the holder's charge, re-taken by the re-fault (audit F8). asid arg
    // vestigial (all-ASID tlbi vaae1is).
    (void)vma_uninstall_range_in(as, vaddr, vaddr + length);

    return vma_reprotect_range_in(as, exempt, vaddr, (u64)length, prot, seal);
}

// burrow_unmap against a named address space, with what the removal leaves added to
// `*dead` for the caller to finish after the unlock (vma_dead_finish). A NULL `dead`
// frees inline, for the kinds whose free never sleeps and whose mappings have no claim.
// Caller holds as->lock.
int burrow_unmap_dead_in(struct AddrSpace *as, u64 vaddr, size_t length,
                         struct vma_dead *dead) {
    if (!as) return -1;
    if (length == 0) return -1;
    if (vaddr & (PAGE_SIZE - 1)) return -1;
    if (length & (PAGE_SIZE - 1)) return -1;

    // Find the VMA whose range matches [vaddr, vaddr + length) exactly.
    // vma_lookup with vaddr would find any VMA covering vaddr, but at
    // v1.0 we require exact-match (no partial unmap), so we walk + check.
    u64 want_end = vaddr + length;
    if (want_end < vaddr) return -1;     // overflow

    struct Vma *vma = vma_lookup_in(as, vaddr);
    if (!vma) return -1;
    if (vma->vaddr_start != vaddr) return -1;
    if (vma->vaddr_end   != want_end) return -1;

    // P6 hardening #2 / audit F1 (P1): clear the leaf PTEs in the
    // per-Proc TTBR0 tree AND invalidate the TLB for the unmapped
    // range BEFORE returning the pages to the buddy. Without this
    // step, the PTEs stay valid pointing at PAs that the buddy is
    // about to recycle to a different mapping -- a later access to
    // the same VA (dangling pointer, sibling-buffer overflow,
    // mallocng's slot-canary read on a re-attached VA that happens
    // to get a different PA) silently routes through the stale PTE
    // / TLB entry to the now-recycled page. This is content-
    // sensitive (the trigger depends on buddy LIFO returning the
    // same PA vs a different one) and is the suspected root cause
    // of the 16b-gamma-mount-bind AEGIS-256 / mallocng heap
    // corruption.
    //
    // mmu_uninstall_user_range clears the leaf PTEs table by table, and
    // for each table issues a tlbi vaae1is per leaf and one dsb ish +
    // isb. Returns 0 even if some pages were never faulted
    // in (PTE absent at L3, or any of L1/L2/L3 sub-tables absent
    // -- the dual-refcount lifecycle is still safe because
    // burrow_release_mapping in vma_free runs regardless of how
    // many pages were demand-paged).
    //
    // Note: pgtable_root may be 0 in pathological cases (early-
    // boot helper paths that synthesize a Proc without an MMU
    // arm). mmu_uninstall_user_range rejects pgtable_root == 0;
    // we ignore the rc (vma_free still runs).
    // RW-1 B-F1: the asid arg is vestigial (mmu_uninstall_user_range does an
    // all-ASID `tlbi vaae1is`); pass 0 now that the Proc has no permanent ASID.
    // B-1a' audit F8: per mapping, so a FILE mapping's leaves refund the holder.
    (void)vma_uninstall_range_in(as, vaddr, want_end);

    // NoOrphan (specs/capacity.tla), as the range detach keeps it: a plain
    // ANON_LAZY mapping's resident slots are freed and uncharged while the
    // mapping still names them (a no-op for every other kind). Every caller
    // means a mapping the kernel placed, but some re-take as->lock before the
    // unmap, and a sibling thread can have put its own lazy mapping at that VA
    // meanwhile -- one piece of a Burrow that outlives it, whose unreleased
    // slots an extension would later find (ARCH 6.5, the merge).
    (void)burrow_release_lazy_range_in(as, vma, vma->vaddr_start, vma->vaddr_end);

    // G-2: a SHARED_IN VMA's teardown uncharges the client's shared-in budget
    // (paired with burrow_share_into's charge; same p->as->lock hold, so the
    // pairing is exact). Covers both the explicit SYS_BURROW_DETACH of a
    // shared VA and the weave-fid clunk unmap.
    addrspace_uncharge_shared_map(as, vma_shared_in_pages(vma));

    vma_remove_in(as, vma);
    // D-3c F1: DEFER the Burrow free when the caller asked for it -- the caller
    // holds as->lock, and a FILE Burrow's free reaches a possibly-sleeping
    // spoor_clunk. The wrappers below keep the inline free (JIT, a waterhole's
    // half-built mapping: a free that never sleeps, a mapping without a claim).
    if (dead) (void)vma_free_deferred(vma, dead);
    else      vma_free(vma);
    return 0;
}

int burrow_unmap(struct Proc *p, u64 vaddr, size_t length) {
    return p ? burrow_unmap_dead_in(p->as, vaddr, length, NULL) : -1;
}

int burrow_unmap_in(struct AddrSpace *as, u64 vaddr, size_t length) {
    return burrow_unmap_dead_in(as, vaddr, length, NULL);
}

// =============================================================================
// Overcommit / I-32: lazy-anon decommit + resident-page accounting (ARCH §6.5).
// =============================================================================

// A plain ANON_LAZY mapping: the only kind a decommit or a range detach releases
// page by page. A shared-in mapping is another Proc's memory (its pages are the
// sharer's commit, never this address space's charge); a guard has no Burrow.
// CODE shares the pagemap but never this: a release through one alias leaves the
// other alias's leaf naming the freed page.
static bool lazy_release_admits(const struct Vma *v) {
    if (!v || !v->burrow || v->burrow->magic != VMO_MAGIC) return false;
    if (v->flags & VMA_FLAG_SHARED_IN)                     return false;
    return v->burrow->type == BURROW_TYPE_ANON_LAZY;
}

// The per-mapping release. Caller holds as->lock, has admitted `v` and has
// already uninstalled the range's PTEs. The take runs under v->lock; every
// free -- the page (a COW put, so the buddy gets it only from the last
// holder) and the nodes the take emptied -- runs OUTSIDE it (leaf order). The
// I-32 uncharge: the nodes settle inside the take; the pages settle here, once,
// for the whole overlap. `freed` counts SLOTS, not pages returned to the buddy:
// this address space stops mapping the page either way, so its RSS drops
// whether or not a co-sharer keeps the page alive (LINEAGE L-4b).
//
// The walk is by RESIDENT slot (pagemap_take_next), never by slot: a
// reservation costs nothing and may be the whole window, so a release must
// cost what was touched, not what was reserved -- the same bound
// mmu_uninstall_user_range keeps for the PTEs (the B-1a audit's F2 shape).
u32 burrow_release_lazy_some_in(struct AddrSpace *as, const struct Vma *v,
                                u64 lo, u64 hi, size_t most, u64 *stop) {
    *stop = hi;
    if (!as || !lazy_release_admits(v))              return 0;
    if (lo < v->vaddr_start || hi > v->vaddr_end)     return 0;
    addrspace_check_change(as);
    struct Burrow *b = v->burrow;
    u32 freed = 0;
    const size_t lo_slot = (size_t)((v->burrow_offset + (lo - v->vaddr_start)) / PAGE_SIZE);
    size_t slot    = lo_slot;
    size_t hi_slot = slot + (size_t)((hi - lo) / PAGE_SIZE);
    while (slot < hi_slot) {
        if (freed == most) {
            *stop = lo + (u64)(slot - lo_slot) * PAGE_SIZE;
            break;
        }
        struct page *pg = NULL;
        struct page *nodes[PAGEMAP_MAX_DEPTH];
        u32 nnodes = 0;
        size_t took = pagemap_take_next(&b->pm, &b->lock, slot, hi_slot, as,
                                        &pg, nodes, &nnodes);
        for (u32 k = 0; k < nnodes; k++) free_pages(nodes[k], 0);
        // Nothing taken means nothing left in the range: `took` is then the
        // take's CLAMPED bound, which sits below hi_slot for a mapping past
        // its Burrow's end (refused at construction, vma_alloc; audit F3), so
        // the loop ends on the take's answer, never on its own arithmetic.
        if (!pg) break;
        if (cow_page_put(pg))
            free_pages(pg, 0);
        freed++;
        slot = took + 1;
    }
    if (freed) addrspace_uncharge_pages(as, freed);
    return freed;
}

u32 burrow_release_lazy_range_in(struct AddrSpace *as, const struct Vma *v, u64 lo, u64 hi) {
    u64 stop;
    return burrow_release_lazy_some_in(as, v, lo, hi, SIZE_MAX, &stop);
}

// Whether madvise releases what `v` holds: its pages if it is plain lazy memory, and with
// `shared` (MADV_DONTNEED; votes 117 + 119) the leaves of shared anonymous memory, whose
// pages stay in the Burrow, so the next touch reads what is there, as Linux's zap over
// shmem does.
static bool advise_admits(const struct Vma *v, bool shared) {
    if (lazy_release_admits(v)) return true;
    return shared && v && v->burrow && v->burrow->magic == VMO_MAGIC &&
           !(v->flags & VMA_FLAG_SHARED_IN) && v->burrow->type == BURROW_TYPE_ANON_SHARED;
}

// Whether an advice applies to all of [vaddr, end): contiguous cover by mappings it
// admits, nothing else. The two refusals carry Linux's madvise errnos (B-1b): a hole
// is ENOMEM, a mapping the release cannot apply to is EINVAL. One scan from the head,
// then successors (the B-1a audit's F2 shape).
static int advise_admits_in(struct AddrSpace *as, u64 vaddr, u64 end, bool shared) {
    u64 cur = vaddr;
    for (struct Vma *v = vma_next_overlap_in(as, vaddr, end);
         v && v->vaddr_start < end; v = v->next) {
        if (v->vaddr_start > cur)          return -(int)T_E_NOMEM;   // a hole
        if (!advise_admits(v, shared))     return -(int)T_E_INVAL;   // not ours to release
        cur = v->vaddr_end;
    }
    return cur < end ? -(int)T_E_NOMEM : 0;                          // a hole at the tail
}

// Whether a leaf of `v` that is taken out may come back by itself: the next touch faults and
// finds the page where it was, a device's too, though its mapping is taken in one hold
// (may_leave, vma.c). Code is given back by calls that have pieces of their own.
static bool leaves_return(const struct Vma *v) {
    return v->burrow && v->burrow->magic == VMO_MAGIC && v->burrow->type != BURROW_TYPE_CODE;
}

// Where a piece of the work on [at, end) ends: SCHED_LOOP_STRIDE resident pages on, a
// mapping with none, or one that `goes` does not name, counting for one, and memory
// without a pagemap, such as an eager block, all resident. *first is the lowest mapping
// there, so that a piece costs one walk from the head. Caller holds as->lock.
static u64 piece_end_in(struct AddrSpace *as, u64 at, u64 end,
                        bool (*goes)(const struct Vma *), struct Vma **first) {
    struct Vma *v = *first = vma_next_overlap_in(as, at, end);
    if (at < end && end - at <= (u64)SCHED_LOOP_STRIDE * PAGE_SIZE) return end;
    size_t left = SCHED_LOOP_STRIDE;
    for (; v && v->vaddr_start < end; v = v->next) {
        if (left == 0) return at;
        const u64 lo = v->vaddr_start > at  ? v->vaddr_start : at;
        const u64 hi = v->vaddr_end   < end ? v->vaddr_end   : end;
        size_t n = 0;
        if (goes(v)) {
            struct Burrow *b = v->burrow;
            const size_t slot = (size_t)((v->burrow_offset + (lo - v->vaddr_start)) / PAGE_SIZE);
            const size_t stop = slot + (size_t)((hi - lo) / PAGE_SIZE);
            n = stop - slot;
            if (n > left) {
                size_t past = slot;
                for (n = 0; n < left; n++) {
                    if (pagemap_live(&b->pm))
                        past = pagemap_next_resident(&b->pm, &b->lock, past, stop);
                    if (past >= stop) break;
                    past++;
                }
                if (past < stop) return lo + (u64)(past - slot) * PAGE_SIZE;
            }
        }
        at = hi;
        left -= n ? n : 1u;
    }
    return end;
}

#ifdef KERNEL_TESTS
// Between two pieces, where the lock is free: a sibling's turn.
static void (*piece_pause_hook)(struct AddrSpace *, u64);
void burrow_piece_pause_hook_for_test(void (*hook)(struct AddrSpace *, u64)) {
    __atomic_store_n(&piece_pause_hook, hook, __ATOMIC_RELEASE);
}
static void piece_gap(struct AddrSpace *as, u64 at) {
    void (*hook)(struct AddrSpace *, u64) = __atomic_load_n(&piece_pause_hook, __ATOMIC_ACQUIRE);
    if (hook) hook(as, at);
}
#else
static inline void piece_gap(struct AddrSpace *as, u64 at) { (void)as; (void)at; }
#endif

bool burrow_piece_pause(struct AddrSpace *as, u64 at) {
    spin_unlock(&as->lock);
    piece_gap(as, at);
    return sched_loop_pause(SCHED_LOOP_STRIDE - 1u) || !addrspace_lock_change(as);
}

// Where a piece of the leaves in [at, end) ends: SCHED_LOOP_STRIDE of those that a touch
// puts back, or the steps that finding them may take. A mapping passed costs as many of those
// as an empty table, so SCHED_LOOP_STRIDE of either end a piece too. By what is installed
// and not by what is resident: a call that looks again passes over the pages whose leaves
// have gone.
#define PIECE_STEPS (SCHED_LOOP_STRIDE * MMU_EMPTY_TABLE_STEPS)
static u64 leaves_end_in(struct AddrSpace *as, u64 at, u64 end, struct Vma **first) {
    struct leaf_budget left = { SCHED_LOOP_STRIDE, PIECE_STEPS };
    *first = vma_next_overlap_in(as, at, end);
    for (struct Vma *v = *first; v && v->vaddr_start < end; v = v->next) {
        const u64 lo = v->vaddr_start > at  ? v->vaddr_start : at;
        const u64 hi = v->vaddr_end   < end ? v->vaddr_end   : end;
        if (left.steps < MMU_EMPTY_TABLE_STEPS) return lo;
        left.steps -= MMU_EMPTY_TABLE_STEPS;
        if (!leaves_return(v)) continue;
        const u64 to = mmu_leaves_end(as, lo, hi, &left);
        if (to < hi) return to;
    }
    return end;
}

// The leaves of `v` in [at, upto) go. A waterhole keeps one in each page table that serves it,
// that of its last page there: a touch of a waterhole never needs memory, not even after an
// unmap that was refused, and a table with a leaf in it is given back by nobody, whoever
// else's memory it serves.
#define TABLE_SPAN ((u64)PAGE_SIZE << 9)
static void leaves_go_in(struct AddrSpace *as, const struct Vma *v, u64 at, u64 upto,
                         struct user_clear *clear) {
    if (v->burrow->type != BURROW_TYPE_WATERHOLE) {
        (void)vma_clear_one_in(as, v, at, upto, clear);
        return;
    }
    if (at   < v->vaddr_start) at   = v->vaddr_start;
    if (upto > v->vaddr_end)   upto = v->vaddr_end;
    while (at < upto) {
        u64 next = (at | (TABLE_SPAN - 1)) + 1;
        if (next > v->vaddr_end) next = v->vaddr_end;
        const u64 kept = next - PAGE_SIZE;
        (void)vma_clear_one_in(as, v, at, upto < kept ? upto : kept, clear);
        at = next;
    }
}

// Takes the leaves of all but the last piece of [at, end) out, ahead of a call that needs
// them gone in one hold. That hold takes what it finds: the last piece, what waterholes keep,
// and what was touched meanwhile, for a touch puts a leaf back and nobody sees any of this.
// Called with as->lock held. True for a thread that is to die, and then the
// lock is free.
static bool leaves_ahead(struct AddrSpace *as, u64 at, u64 end) {
    for (;;) {
        struct Vma *first;
        const u64 upto = leaves_end_in(as, at, end, &first);
        if (upto >= end) return false;
        struct user_clear clear = { .tables = ~0u };
        for (struct Vma *v = first; v && v->vaddr_start < upto; v = v->next)
            if (leaves_return(v)) leaves_go_in(as, v, at, upto, &clear);
        mmu_clear_end(&clear);
        if (burrow_piece_pause(as, upto)) return true;
        at = upto;
    }
}

// After a piece of what leaves: lets the lock go for a sibling and for the CPU.
static void leaving_gap(struct AddrSpace *as) {
    spin_unlock(&as->lock);
    piece_gap(as, 0);
    sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
    spin_lock(&as->lock);
}

static struct vma_gone *leaving_left_in(const struct AddrSpace *as) {
    struct vma_gone *g = as->leaving;
    while (g && !g->leaving) g = g->next;
    return g;
}

// Gives back what other calls' unmaps have taken and still hold, and frees what dies of it.
// Others may go on unmapping for as long as they like, so a thread that is to die does not
// wait for that: true, and then the lock is free.
//
// The caller goes on to change the space or to copy it, so no other thread's copy runs
// either when this returns: the lock was free, and one may have begun.
bool burrow_leaving_finish(struct AddrSpace *as) {
    for (;;) {
        struct vma_gone *g = leaving_left_in(as);
        if (!g) {
            if (!as->copying) return false;
            if (!addrspace_await_copy(as)) return true;
            continue;
        }
        struct vma_dead dead = { 0 };
        struct vma_help help;
        vma_leaving_piece_in(as, g, &dead);
        vma_help_begin_in(g, &help);
        spin_unlock(&as->lock);
        vma_dead_finish(&dead);
        spin_lock(&as->lock);
        vma_help_end_in(&help);          // before the CPU goes: its call may be waiting
        leaving_gap(as);
        if (thread_die_pending(current_thread())) {
            spin_unlock(&as->lock);
            return true;
        }
    }
}

// Both, for an unmap whose one hold is next: nothing of another's is leaving, and at most a
// piece of leaves is left in [at, end), but for what was touched since they went and for one
// of each waterhole mapping in each page table (leaves_go_in). So the
// wait, which is as long as others' unmaps are, comes before the leaves go, and again if
// something else was taken meanwhile. A sibling that takes something each time makes the
// call look READY_LOOKS times and no more: then only the wait is left, and what was
// touched during that goes in the hold. The lock and the answer are as leaves_ahead's.
#define READY_LOOKS 4u
static bool ready_in(struct AddrSpace *as, u64 at, u64 end) {
    for (u32 look = 0; look < READY_LOOKS; look++) {
        if (burrow_leaving_finish(as) || leaves_ahead(as, at, end)) return true;
        if (!leaving_left_in(as)) return false;
    }
    return burrow_leaving_finish(as);
}

int burrow_unmap_ahead(struct Proc *p, u64 vaddr, u64 length) {
    if (!p || !p->as) return -(int)T_E_INVAL;
    struct AddrSpace *as = p->as;
    const u64 end = vaddr + length;
    struct Vma *first;
    if (!addrspace_lock_change(as)) return -(int)T_E_IO;
    if (piece_end_in(as, vaddr, end, leaves_return, &first) >= end) return 0;
    // What leaves is in no count of the space's. So a long unmap waits, by helping, until
    // nothing of another's is left, and takes its own in the same hold.
    return ready_in(as, vaddr, end) ? -(int)T_E_IO : 0;
}

int burrow_protect(struct Proc *p, u64 vaddr, size_t length, u32 prot, bool seal) {
    if (!p || !p->as) return -(int)T_E_INVAL;
    struct AddrSpace *as = p->as;
    const bool exempt = proc_resource_exempt(p);
    if (!addrspace_lock_change(as)) return -(int)T_E_IO;
    int rc = protect_decide_in(as, exempt, vaddr, length, prot, seal);
    if (rc == 0) {
        if (leaves_ahead(as, vaddr, vaddr + length)) return -(int)T_E_IO;
        rc = burrow_protect_in(as, exempt, vaddr, length, prot, seal);
    }
    spin_unlock(&as->lock);
    return rc < 0 ? rc : 0;
}

static int gone_unhelped(void *arg) {
    return __atomic_load_n(&((struct vma_gone *)arg)->helps, __ATOMIC_ACQUIRE) == NULL;
}

void burrow_gone_end(struct AddrSpace *as, struct vma_gone *gone) {
    // The tables first: they are paid for, no other call finds them, and the last drop of a
    // file may sleep. Others may have mapped the range again, and touched it: such a table
    // has a leaf.
    while (gone->tables < gone->tables_end) {
        piece_gap(as, 0);
        spin_lock(&as->lock);
        gone->tables = mmu_reclaim_tables(as, gone->tables, gone->tables_end, PIECE_STEPS);
        spin_unlock(&as->lock);
        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
    }
    vma_dead_finish(&gone->dead);
    if (!gone->linked) return;           // nobody else has seen it
    spin_lock(&as->lock);
    while (gone->leaving) {
        struct vma_dead dead = { 0 };
        vma_leaving_piece_in(as, gone, &dead);
        spin_unlock(&as->lock);
        vma_dead_finish(&dead);
        spin_lock(&as->lock);
        leaving_gap(as);
    }
    // Nothing is left to take, so nobody begins to help any more. Who is at it still holds a
    // piece, and frees that whatever becomes of its Proc. That takes a CPU and no server.
    while (gone->helps) {
        spin_unlock(&as->lock);
        const int woken = sleep_brief(&gone->unhelped, gone_unhelped, gone);
        spin_lock(&as->lock);
        if (woken != SLEEP_OK) vma_help_forget_in(gone);
    }
    struct vma_gone **at = &as->leaving;
    while (*at && *at != gone) at = &(*at)->next;
    if (!*at) extinction("burrow_gone_end: an unmap its space does not know");
    *at = gone->next;
    gone->linked = false;
    spin_unlock(&as->lock);
}

int burrow_detach_range(struct Proc *p, u64 vaddr, u64 length) {
    int rc = burrow_unmap_ahead(p, vaddr, length);
    if (rc != 0) return rc;
    struct AddrSpace *as = p->as;
    struct vma_gone gone;
    rc = vma_unmap_in(as, proc_resource_exempt(p), p, vaddr, length, &gone);
    spin_unlock(&as->lock);
    burrow_gone_end(as, &gone);
    return rc;
}

// The release of [vaddr, end), the mappings staying. The lock was free since the range was
// admitted, so each mapping is asked again: one that is not admitted any more is passed
// over, and a hole is nothing to release. Called with as->lock held. 0, or -T_E_IO for a
// thread that is to die; the lock is free after either.
//
// In each mapping the leaf PTEs go first (+ broadcast TLBI), then the pages: no stale
// entry aliases a recycled page. A shared anonymous mapping has no page to give (another
// space may map it, I-7): the uninstall is all, and refunds the leaves that were counted.
static int release_in_pieces(struct AddrSpace *as, u64 vaddr, u64 end, bool shared) {
    for (u64 at = vaddr; ; ) {
        struct Vma *first;
        const u64 upto = piece_end_in(as, at, end, leaves_return, &first);
        for (struct Vma *v = first; v && v->vaddr_start < upto; v = v->next) {
            if (!advise_admits(v, shared)) continue;
            const u64 lo = v->vaddr_start > at   ? v->vaddr_start : at;
            const u64 hi = v->vaddr_end   < upto ? v->vaddr_end   : upto;
            (void)vma_uninstall_one_in(as, v, lo, hi);
            (void)burrow_release_lazy_range_in(as, v, lo, hi);
        }
        if (upto >= end) break;
        if (burrow_piece_pause(as, upto)) return -(int)T_E_IO;
        at = upto;
    }
    spin_unlock(&as->lock);
    return 0;
}

// The madvise(MADV_DONTNEED) analog (SYS_BURROW_DECOMMIT). See burrow_decommit and
// burrow_dontneed in burrow.h for the contracts. Every refusal is decided before the
// first PTE goes, so a refused call changes nothing.
static int advise_release(struct Proc *p, u64 vaddr, size_t length, bool shared) {
    if (!p || !p->as)                return -(int)T_E_INVAL;
    if (length == 0)                 return -(int)T_E_INVAL;
    if (vaddr & (PAGE_SIZE - 1))     return -(int)T_E_INVAL;
    if (length & (PAGE_SIZE - 1))    return -(int)T_E_INVAL;
    const u64 end = vaddr + length;
    if (end < vaddr)                 return -(int)T_E_INVAL;     // overflow
    if (end > USER_VA_TOP)           return -(int)T_E_INVAL;

    if (!addrspace_lock_change(p->as)) return -(int)T_E_IO;
    int rc = advise_admits_in(p->as, vaddr, end, shared);
    if (rc == 0) return release_in_pieces(p->as, vaddr, end, shared);
    spin_unlock(&p->as->lock);
    return rc;
}

int burrow_decommit(struct Proc *p, u64 vaddr, size_t length) {
    return advise_release(p, vaddr, length, false);
}

int burrow_dontneed(struct Proc *p, u64 vaddr, size_t length) {
    return advise_release(p, vaddr, length, true);
}

// SYS_BURROW_COMMIT: see burrow_commit in burrow.h for the contract.
static bool commit_admits(const struct Vma *v) {
    return lazy_release_admits(v) && (v->prot & VMA_PROT_WRITE);
}

static bool commit_admits_in(struct AddrSpace *as, u64 vaddr, u64 end) {
    u64 cur = vaddr;
    for (struct Vma *v = vma_next_overlap_in(as, vaddr, end);
         v && v->vaddr_start < end; v = v->next) {
        if (v->vaddr_start > cur || !commit_admits(v)) return false;
        cur = v->vaddr_end;
    }
    return cur >= end;
}

// What a run of pages lacks, and the last one looked at. A node or a table is counted with
// the first page under it, so the sum is exact and not a bound. Each Burrow has its own last
// slot (count_slot), good for the count whose number it bears.
struct lack {
    u32 pages;          // of the pool
    u32 charged;        // of these, what the space pays for: all but copies
    u64 last;           // the address, ~0 for none
    u64 run;            // never 0
};
static u64 g_lack_runs;
static struct lack lack_none(void) {
    return (struct lack){ .last = ~0ull, .run = __atomic_add_fetch(&g_lack_runs, 1, __ATOMIC_RELAXED) };
}

// Adds what [at, upto) lacks, of `of` alone when that is given. What is not admitted any more is
// passed over. Caller holds as->lock.
static void lack_in(struct AddrSpace *as, const struct Burrow *of, u64 at, u64 upto, struct lack *l) {
    for (struct Vma *v = vma_next_overlap_in(as, at, upto);
         v && v->vaddr_start < upto; v = v->next) {
        if (!commit_admits(v) || (of && v->burrow != of)) continue;
        struct Burrow *b = v->burrow;
        const u64 lo = v->vaddr_start > at   ? v->vaddr_start : at;
        const u64 hi = v->vaddr_end   < upto ? v->vaddr_end   : upto;
        for (u64 va = lo; va < hi; va += PAGE_SIZE) {
            if (mmu_user_pte_admits(as, va, true, false)) continue;
            const size_t slot = (size_t)((v->burrow_offset + (va - v->vaddr_start)) / PAGE_SIZE);
            spin_lock(&b->lock);
            struct page *pg = pagemap_get(&b->pm, slot);
            const u32 nodes = pg ? 0 : pagemap_lacks(&b->pm, slot, b->count_run == l->run ? b->count_slot : SIZE_MAX);
            spin_unlock(&b->lock);
            const u32 own = (pg ? 0u : 1u) + nodes + mmu_tables_lacking(as, va, l->last);
            const bool copy = pg && (v->flags & VMA_FLAG_COW) && !cow_page_break_is_sole(pg);
            l->pages += own + copy;
            l->charged += own;
            l->last = va;
            b->count_run = l->run;
            b->count_slot = slot;
        }
    }
}

// Pays for `pages` and `charged` more and fetches the pages. Called with as->lock held, which
// it lets go: held again when it returns 0, and then the space may be another than it was,
// copied by a fork too; free after a refusal. What was had by then stays in the stock. Each is asked
// for room before any is charged: what one of them refuses would else have been, for that
// moment, the page that a sibling or another program of the account was about to touch.
static int stock_more(struct AddrSpace *as, struct user_stock *stock, u32 pages, u32 charged,
                      struct MemoryAccount *payer, bool exempt) {
    // Nobody is short of what the machine never had; and an exempt program, which nothing
    // refuses, does not empty the machine to learn that it cannot have it.
    const bool absurd = pages > (exempt ? phys_free_pages() : capacity_pool_pages());
    // Nothing is asked for nothing: the space or the account may be past a limit that came later.
    const bool room = !absurd && (charged == 0 || addrspace_has_room(as, charged, exempt));
    spin_unlock(&as->lock);
    const int rc = !room ? -(int)T_E_NOMEM : pages != 0 ? user_pages_pay(payer, pages, exempt) : 0;
    if (rc != 0) return rc;
    if (charged != 0) {
        spin_lock(&as->lock);
        const bool paid = addrspace_charge_pages(as, charged, exempt);
        spin_unlock(&as->lock);
        if (!paid) {
            user_pages_unpay(payer, pages);
            return -(int)T_E_NOMEM;
        }
        stock->charged += charged;
    }
    for (u32 got = 0; got < pages; got++) {
        const bool dies = got > 0 && sched_loop_pause(got - 1u);
        struct page *pg = dies ? NULL : alloc_user_page_paid(payer, KP_ZERO);
        if (!pg) {
            user_pages_unpay(payer, pages - got);
            if (!dies) account_refused(payer);      // the machine has none, whatever the pool says
            return dies ? -(int)T_E_IO : -(int)T_E_NOMEM;
        }
        user_stock_put(stock, pg, false);
    }
    return addrspace_lock_change(as) ? 0 : -(int)T_E_IO;
}

static void stock_back(struct AddrSpace *as, struct user_stock *stock) {
    for (size_t i = 0; stock->head; i++) {
        free_pages(user_stock_take(stock, false), 0);
        sched_loop_offer(i);
    }
    addrspace_uncharge_pages(as, stock->charged);
    stock->charged = 0;
}

static u64 commit_piece_end(u64 at, u64 end) {
    const u64 most = (u64)SCHED_LOOP_STRIDE * PAGE_SIZE;
    return end - at > most ? at + most : end;
}

// Everything [vaddr, end) lacks, into the stock. as->lock as in stock_more.
static int stock_whole(struct AddrSpace *as, struct user_stock *stock, const struct Burrow *of,
                       u64 vaddr, u64 end, struct MemoryAccount *payer, bool exempt) {
    struct lack all = lack_none();
    for (u64 at = vaddr; ; ) {
        const u64 upto = commit_piece_end(at, end);
        lack_in(as, of, at, upto, &all);
        if (upto >= end) break;
        if (burrow_piece_pause(as, upto)) return -(int)T_E_IO;
        at = upto;
    }
    return stock_more(as, stock, all.pages, all.charged, payer, exempt);
}

// The pages of [at, upto), each as the program's write would. The caller holds as->lock and
// has counted in this hold that the stock has what they take.
static bool put_piece_in(struct Proc *p, const struct Burrow *of, u64 at, u64 upto,
                         struct user_stock *stock) {
    for (struct Vma *v = vma_next_overlap_in(p->as, at, upto);
         v && v->vaddr_start < upto; v = v->next) {
        if (!commit_admits(v) || (of && v->burrow != of)) continue;
        const u64 lo = v->vaddr_start > at   ? v->vaddr_start : at;
        const u64 hi = v->vaddr_end   < upto ? v->vaddr_end   : upto;
        for (u64 va = lo; va < hi; va += PAGE_SIZE)
            if (!userland_put_in(p, v, va, stock)) return false;
    }
    return true;
}

// Of all that is there, which must be plain lazy memory; or, for a mapping that the kernel has
// just made, of what is left of `of` in the range.
static int commit(struct Proc *p, const struct Burrow *of, u64 vaddr, size_t length) {
    if (!p || !p->as)                return -(int)T_E_INVAL;
    if (length == 0)                 return -(int)T_E_INVAL;
    if (vaddr & (PAGE_SIZE - 1))     return -(int)T_E_INVAL;
    if (length & (PAGE_SIZE - 1))    return -(int)T_E_INVAL;
    const u64 end = vaddr + length;
    if (end < vaddr)                 return -(int)T_E_INVAL;     // overflow
    if (end > USER_VA_TOP)           return -(int)T_E_INVAL;

    struct AddrSpace *as = p->as;
    const bool exempt = proc_resource_exempt(p);
    struct MemoryAccount *payer = account_current();    // the caller's own, which outlives the call
    struct user_stock stock = { NULL, 0, 0 };

    if (!addrspace_lock_change(as)) return -(int)T_E_IO;
    // All of the range is in the space's count in the end, so this bounds the looks too.
    const u32 had = __atomic_load_n(&as->page_count, __ATOMIC_ACQUIRE);
    const u64 most = exempt ? phys_total_pages() : had > as->page_budget ? had : as->page_budget;
    int rc = !of && !commit_admits_in(as, vaddr, end) ? -(int)T_E_INVAL
           : !of && length / PAGE_SIZE > most         ? -(int)T_E_NOMEM : 0;
    if (rc != 0) {
        spin_unlock(&as->lock);
        return rc;
    }
    rc = stock_whole(as, &stock, of, vaddr, end, payer, exempt);
    for (u64 at = vaddr; rc == 0; ) {
        const u64 upto = commit_piece_end(at, end);
        // The lock was free since the whole was counted.
        struct lack l = lack_none();
        lack_in(as, of, at, upto, &l);
        if (l.pages > stock.pages || l.charged > stock.charged) {
            rc = stock_more(as, &stock, l.pages > stock.pages ? l.pages - stock.pages : 0u,
                            l.charged > stock.charged ? l.charged - stock.charged : 0u,
                            payer, exempt);
            continue;
        }
        // A miscount would be ours, and is a refusal like another; the tests hold it exact.
        if (!put_piece_in(p, of, at, upto, &stock)) rc = -(int)T_E_NOMEM;
        if (rc != 0 || upto >= end) {
            spin_unlock(&as->lock);
            break;
        }
        if (burrow_piece_pause(as, upto)) rc = -(int)T_E_IO;
        at = upto;
    }
    stock_back(as, &stock);
    return rc;
}

int burrow_commit(struct Proc *p, u64 vaddr, size_t length) {
    return commit(p, NULL, vaddr, length);
}

// burrow_lazy_resident_count: O(1) since B-1a' -- the pagemap keeps the count.
// Read under v->lock (caller holds as->lock; order as->lock -> v->lock). NOT
// const-qualified: it TAKES v->lock (a logically-const observation that
// nonetheless mutates the lock word -- audit F3, dropping the const-cast).
u32 burrow_lazy_resident_count(struct Burrow *v) {
    if (!v || v->magic != VMO_MAGIC)        return 0;
    if (v->type != BURROW_TYPE_ANON_LAZY &&
        v->type != BURROW_TYPE_CODE &&
        v->type != BURROW_TYPE_ANON_SHARED) return 0;
    spin_lock(&v->lock);
    u32 n = pagemap_live(&v->pm) ? (u32)pagemap_resident(&v->pm) : 0;
    spin_unlock(&v->lock);
    return n;
}

u32 burrow_lazy_footprint(struct Burrow *v) {
    if (!v || v->magic != VMO_MAGIC)        return 0;
    if (v->type != BURROW_TYPE_ANON_LAZY &&
        v->type != BURROW_TYPE_CODE)        return 0;
    spin_lock(&v->lock);
    u32 n = pagemap_live(&v->pm)
          ? (u32)pagemap_resident(&v->pm) + pagemap_node_count(&v->pm) : 0;
    spin_unlock(&v->lock);
    return n;
}

u32 burrow_image_resident_count(struct Burrow *v) {
    if (!v || v->magic != VMO_MAGIC)        return 0;
    if (v->type != BURROW_TYPE_FILE)        return 0;
    spin_lock(&v->lock);
    u32 n = pagemap_live(&v->pm) ? (u32)pagemap_resident(&v->pm) : 0;
    spin_unlock(&v->lock);
    return n;
}

// The strip walks by RESIDENT slot (pagemap_take_next), so an image mostly
// unread costs what was read, and stops at `want` pages, the nodes among them, or
// with the nodes over the last one: each is wiped -- the lowest slots
// go first and a later strip of the same image continues from what is left --
// so a refused allocation costs the cache its own size, never a whole image
// (B-1a' audit F14). The take runs under v->lock, and nothing is freed here: the
// caller holds the cache's lock (burrow.h). No address space is refunded:
// a FILE page's holders were refunded when their leaves went, and an idle
// image has none; a cached image's nodes were never charged to a space (only
// a private image's are, vote 124, and a private image is never cached).
static void leaves(struct page **leaving, struct page *pg) {
    pg->next = *leaving;
    *leaving = pg;
}
u32 burrow_image_strip(struct Burrow *v, u32 want, struct page **leaving) {
    if (!v || v->magic != VMO_MAGIC)        return 0;
    if (v->type != BURROW_TYPE_FILE)        return 0;
    u32 taken = 0;
    size_t slot = 0;
    const size_t hi = v->page_count;
    while (slot < hi && taken < want) {
        struct page *pg = NULL;
        struct page *nodes[PAGEMAP_MAX_DEPTH];
        u32 nnodes = 0;
        size_t took = pagemap_take_next(&v->pm, &v->lock, slot, hi, NULL,
                                        &pg, nodes, &nnodes);
        if (!pg) break;
        // Spare until each is free: the image gives its count to the page, and to the nodes that go with it.
        spin_lock(&v->lock);
        const u32 spare = v->spare ? PG_SPARE : 0u;
        if (spare) {
            capacity_spare_taken();
            v->spare -= nnodes + 1u;
        }
        spin_unlock(&v->lock);
        for (u32 k = 0; k < nnodes; k++) {
            nodes[k]->flags |= spare;
            leaves(leaving, nodes[k]);
        }
        pg->flags |= spare;
        leaves(leaving, pg);
        taken += nnodes + 1u;
        slot = took + 1;
    }
    return taken;
}

// =============================================================================
// Weft-2 / I-37: cross-Proc Burrow share (the per-flow dataplane ring).
// =============================================================================

// burrow_share_into: map an EXISTING Burrow into a SECOND Proc's address
// space, establishing the cross-Proc share. The tree's FIRST path that makes
// one Burrow reachable from two Procs concurrently -- the substrate the Weft
// capability dataplane (docs/NET-THROUGHPUT.md §6; ARCH §28 I-37) builds the
// per-flow guest<->netd shared ring on (Weft-6 wires the EL0 delivery).
//
// A share maps the WHOLE Burrow (the entire per-flow ring / weave): the caller
// passes NO length (unlike burrow_map, whose sub-range callers drive an
// explicit length) because a share is always whole-Burrow. length comes from
// v->size via burrow_get_size (magic-checked: 0 on a NULL/corrupted v ->
// reject).
//
// Admission (G-2 -- the owed I-5 analysis, TAPESTRY.md §18.1 + §18.12 R2-F1;
// widened at Warp-2 per GPU-DESIGN.md §6.1): ANON (a dataplane ring), or a
// KERNEL-MINTED share-admissible DMA subtype -- the device-passive WEAVE (the
// create-immutable `weave` bit, set only by SYS_DMA_CREATE_WEAVE) or the GPU
// BO (the `gpu_bo` bit, set only by SYS_DMA_CREATE_GPU_BO). A plain DMA
// region -- virtqueue, descriptor table, bounce buffer: the device-COMMAND
// class -- and MMIO stay structurally unshareable: no creator-asserted flag
// admits them, only the allocation-time kernel mint, so sharing a region the
// device INTERPRETS is impossible by construction (MMIO parity). Neither bit
// conveys hardware authority of its own, but their safety arguments DIFFER
// and each lives on its KObj_DMA field: a weave is pinned Normal-WB RAM the
// device only DMA-READS (pixels); a GPU BO is device-WRITTEN (render target /
// readback), and its argument is that what the GPU may reach is bounded by
// the GPU-side translation only the trusted device owner programs. Either
// way the client's PTEs are the same cacheable attrs an ANON share installs
// (the fault arm's BURROW_TYPE_DMA case -- never Device-nGnRnE), and W^X
// holds (the share prot is RW; vma_alloc rejects X).
// The #847 dual-refcount proof below is TYPE-INDEPENDENT with one addition for
// DMA: the freed Burrow's kobj_dma_unref is the SECOND refcount domain -- the
// weave's page chunk lives on the KObj_DMA, which the Burrow's own ref keeps
// alive while EITHER Proc maps, so the client's mapping transitively pins the
// pixels across the sharer's own teardown (the R2-F1 second-domain fold).
//
// Composes burrow_map, which is ALREADY Proc-agnostic (it takes any `p`) and
// #847-SMP-safe (vma_alloc -> burrow_acquire_mapping bumps mapping_count under
// the per-Burrow v->lock). The ONLY new property Weft-2 establishes is that
// the two refcount holders now sit in DIFFERENT Procs:
//
//   #847 cross-Proc proof. The dual-refcount lock (struct Burrow::lock) is
//   per-BURROW, not per-Proc, so it serializes ref/unref/{acquire,release}_
//   mapping identically whether the callers are two Threads of one Proc (the
//   #847 case) or two different Procs (Weft-2). Proc A's burrow_release_mapping
//   and Proc B's burrow_unref race the `handle_count==0 && mapping_count==0`
//   free decision under v->lock; exactly one sees the 0,0 edge and frees. The
//   Burrow lives while EITHER Proc holds a mapping OR any handle is open, and
//   frees only when ALL drop, in ANY interleaving (the spec's
//   weft.tla::ShareBoundedByFlow: free iff both share refs gone).
//
//   Lock order (acyclic across Procs). burrow_map requires the CALLER's
//   dst->as->lock, then vma_alloc takes v->lock: dst->as->lock -> v->lock.
//   Proc A holds A->as->lock -> v->lock; Proc B holds B->as->lock -> v->lock.
//   Space locks are leaf-ward (two sharers of one space take the same one); v->lock
//   is the single inner lock all reach -- no cycle, no cross-Proc deadlock.
//
// PRECONDITIONS:
//   - The caller MUST hold dst->as->lock (this installs a VMA in dst -- the
//     #713 / RW-1 C-F2 vmas-mutator discipline, like burrow_map).
//   - The caller MUST guarantee `v` stays alive across the call (a held
//     handle/mapping ref, OR a higher-level lock excluding a concurrent
//     teardown to {h:0,m:0}). burrow_share_into takes the mapping ref that
//     keeps v alive THEREAFTER, but cannot manufacture liveness for the
//     instant before vma_alloc bumps the count -- if both counts were already
//     0, burrow_acquire_mapping extincts (the resurrection guard). In the
//     grant-is-the-share flow the kernel resolves v from a live flow and the
//     data-fid open is serialized against flow teardown (the Weft-6 caller's
//     obligation).
//
// Returns 0 on success; -T_E_NOMEM where there is no room: an over-budget client
// (proc_shared_map_charge -- R2-F3), one at its cap of VMAs, or SLUB OOM; -1 on
// NULL inputs, a corrupted/inadmissible-type/zero-size v, W+X prot (rejected by
// vma_alloc) or VMA overlap. On failure no mapping is installed, no budget is
// charged, and v's refcount is unchanged.
int burrow_share_into(struct Proc *dst, struct Burrow *v, u64 vaddr, u32 prot) {
    if (!dst || !v) return -1;

    // burrow_get_size magic-checks v (returns 0 on NULL/corrupted) -- a freed
    // or wild v is rejected here, before any mapping ref is taken. A non-zero
    // return proves v->magic == VMO_MAGIC, so the immutable v->type read below
    // is on a valid Burrow.
    size_t length = burrow_get_size(v);
    if (length == 0) return -1;

    // The G-2 (+Warp-2) admission gate (see the header comment): ANON, or a
    // kernel-minted share-admissible DMA subtype -- the device-passive weave,
    // or the GPU BO (whose distinct device-WRITTEN argument lives on
    // KObj_DMA.gpu_bo: what the GPU may write is bounded by translation the
    // trusted owner programs, so the client's RW mapping still conveys zero
    // hardware authority). Types + the subtype bits are create-immutable;
    // lock-free reads are coherent. Plain DMA (device-COMMAND class) and MMIO
    // remain structurally unshareable.
    bool admissible_dma = (v->type == BURROW_TYPE_DMA && v->kobj_dma != NULL &&
                           (v->kobj_dma->weave || v->kobj_dma->gpu_bo));
    // V-2 (GPU-DESIGN 6.2.1): BURROW_TYPE_HOSTMEM is share-admissible, on the
    // SAME I-45 argument the weave/gpu_bo bits carry -- but for a distinct
    // class. A hostmem BAR subrange is device-PASSIVE shared memory
    // (VIRTIO_PCI_CAP_SHARED_MEMORY_CFG, cfg_type 8), NOT the command/register
    // surface that keeps MMIO structurally unshareable: the device never
    // INTERPRETS what the client writes here (commands ride virtqueues the
    // client cannot reach). So the client's cacheable/NC RW mapping conveys
    // zero hardware authority. The type is create-immutable and settable ONLY
    // by SYS_BURROW_FROM_HOSTMEM, which proves the caller owns the PCI claim and
    // resolves a real cfg_type=8 window -- a client cannot forge a hostmem
    // Burrow over a device-register MMIO. And the client receives only this
    // mapping, never the KObj_PCI handle (I-5, non-transferable).
    bool admissible_hostmem = (v->type == BURROW_TYPE_HOSTMEM &&
                               v->kobj_pci != NULL);
    if (v->type != BURROW_TYPE_ANON && !admissible_dma && !admissible_hostmem)
        return -1;

    // R2-F3: charge the CLIENT's shared-in budget (the I-32 fifth axis) BEFORE
    // mapping. The pages are the SHARER's commit (netd's page_count /
    // tapestryd's DMA pool) -- dst->page_count is deliberately NOT charged;
    // this axis is what bounds a client's cross-Proc pin, including across a
    // sharer crash (the orphaned-weave leg). Exact under dst->as->lock (the
    // precondition). v->size is always a page multiple, and bounded well
    // under u32 pages by BURROW_ATTACH_MAX / KOBJ_DMA_WEAVE_MAX_SIZE.
    u32 npages = (u32)(length / PAGE_SIZE);
    if (!proc_shared_map_charge(dst, npages)) return -(int)T_E_NOMEM;

    // burrow_map takes the mapping_count ref (vma_alloc -> burrow_acquire_
    // mapping) that keeps v alive for dst from here on -- the cross-Proc #847
    // ref. W^X (prot) + VA bounds + overlap are validated inside.
    // A payer that maps its own share again is counted for it as any guest is: its own
    // mapping has gone all the same, though burrow_map_in takes this one for it.
    spin_lock(&v->lock);
    const bool went = v->payer_unmapped && v->charge_as_id == dst->as->id;
    spin_unlock(&v->lock);
    const int mapped = burrow_map(dst, v, vaddr, length, prot);
    if (mapped != 0) {
        proc_shared_map_uncharge(dst, npages);
        return mapped;
    }

    // Flag the freshly-installed VMA so its teardown (burrow_unmap /
    // vma_drain) uncharges exactly once -- the charge/uncharge pairing rides
    // the VMA, covering every removal path (explicit detach, the weave-fid
    // clunk unmap, exit drain). We still hold dst->as->lock, and burrow_map
    // just inserted the VMA at exactly vaddr, so the lookup cannot miss; a
    // miss here is structural corruption of the vmas list under the held lock.
    struct Vma *vma = vma_lookup(dst, vaddr);
    if (!vma) extinction("burrow_share_into: installed VMA vanished under as->lock");
    vma->flags |= VMA_FLAG_SHARED_IN;

    // #131: mark the region shared-out. This is what lets the SHARER's own
    // detach tell "the survivor is somebody else, so I can no longer reach
    // these pages -- release my charge" from "my own other claim survives
    // (a Loom registered buffer), so keep it until that claim drops". Set
    // AFTER the map succeeds: a share refused here leaves no reason to
    // release. Monotonic -- never cleared: the consumer's unmap does not
    // clear it, nor does a share whose page tables are refused next
    // (burrow_fill), which is one that ended at once.
    spin_lock(&v->lock);
    v->shared_out = true;
    if (went) v->payer_unmapped = true;
    spin_unlock(&v->lock);
    return 0;
}

// =============================================================================
// The waterhole's mapping (docs/BROWSER-IPC-DESIGN.md section 5).
// =============================================================================

void *burrow_waterhole_kva(struct Burrow *v, size_t slot) {
    if (!v || v->magic != VMO_MAGIC || v->type != BURROW_TYPE_WATERHOLE) return NULL;
    spin_lock(&v->lock);
    struct page *pg = pagemap_get(&v->pm, slot);
    spin_unlock(&v->lock);
    return pg ? pa_to_kva(page_to_pa(pg)) : NULL;
}

int burrow_map_waterhole(struct Proc *p, struct Burrow *v, u64 vaddr,
                         size_t length, u32 prot, u64 offset) {
    if (!p || !p->as || !v || v->magic != VMO_MAGIC || v->type != BURROW_TYPE_WATERHOLE)
        return -(int)T_E_INVAL;
    if (prot & VMA_PROT_EXEC)                               return -(int)T_E_ACCES;
    if (length == 0 || ((vaddr | length | offset) & (PAGE_SIZE - 1)))
        return -(int)T_E_INVAL;
    if (offset > v->size || length > v->size - offset)      return -(int)T_E_INVAL;
    if (length > USER_VA_TOP || vaddr > USER_VA_TOP - length) return -(int)T_E_INVAL;
    if (!vma_args_ok(vaddr, vaddr + length, prot, v, offset)) return -(int)T_E_INVAL;

    struct AddrSpace *as = p->as;
    bool exempt = proc_resource_exempt(p);
    struct Vma *vma = vma_alloc(vaddr, vaddr + length, prot, v, offset);
    if (!vma)                                               return -(int)T_E_NOMEM;
    if (vma_insert_in(as, exempt, vma) != 0) {
        vma_free(vma);
        return -(int)T_E_NOMEM;
    }
    if (!addrspace_charge_shared_map(as, (u32)v->page_count, exempt)) {
        vma_remove_in(as, vma);
        vma_free(vma);
        return -(int)T_E_NOMEM;
    }
    vma->flags |= VMA_FLAG_SHARED_IN;
    return 0;
}

// =============================================================================
// Memory that is there from its birth, and its leaves.
// =============================================================================

bool burrow_pages_there(struct Burrow *v, u64 off, paddr_t *pa, u32 n, u32 *mair) {
    *mair = MAIR_IDX_NORMAL_WB;
    switch (v->type) {
    case BURROW_TYPE_ANON:          // one contiguous block
        if (!v->pages) return false;
        for (u32 i = 0; i < n; i++) pa[i] = page_to_pa(v->pages) + off + (u64)i * PAGE_SIZE;
        return true;
    case BURROW_TYPE_MMIO:
        if (!v->kobj_mmio) return false;
        *mair = MAIR_IDX_DEVICE;
        for (u32 i = 0; i < n; i++) pa[i] = v->pa + off + (u64)i * PAGE_SIZE;
        return true;
    case BURROW_TYPE_HOSTMEM:       // the host said at the create whether it is cached
        if (!v->kobj_pci) return false;
        *mair = v->hostmem_mair;
        for (u32 i = 0; i < n; i++) pa[i] = v->pa + off + (u64)i * PAGE_SIZE;
        return true;
    case BURROW_TYPE_DMA:
        // Through the skein, which may be many blocks: v->pa is 0, so that nothing takes it for
        // a base. Cacheable: the VirtIO transports of QEMU's virt snoop. From the memory that a
        // board keeps for its devices (mm/devmem.h) not, as in the direct map: those devices do
        // not see the caches.
        if (!v->kobj_dma) return false;
        if (v->kobj_dma->uncached) *mair = MAIR_IDX_NORMAL_NC;
        for (u32 i = 0; i < n; i++)
            if (!(pa[i] = kobj_dma_pa_at(v->kobj_dma, off + (u64)i * PAGE_SIZE))) return false;
        return true;
    case BURROW_TYPE_WATERHOLE:
    case BURROW_TYPE_CODE: {        // a sealed region has all of its pages, another fills at the touch
        u32 i = 0;
        spin_lock(&v->lock);
        for (; i < n; i++) {
            struct page *pg = pagemap_get(&v->pm, (size_t)(off / PAGE_SIZE) + i);
            if (!pg) break;
            pa[i] = page_to_pa(pg);
        }
        spin_unlock(&v->lock);
        return i == n;
    }
    default:
        return false;
    }
}

// Leaves installed between two waits for the other CPUs (mmu_install_user_run).
#define FILL_RUN 128u

// The leaves of [at, end), which lies in the mapping `m`. False when a page table is refused.
static bool leaves_in(struct AddrSpace *as, bool exempt, const struct Vma *m, u64 at, u64 end) {
    paddr_t pa[FILL_RUN];
    while (at < end) {
        const u32 n = end - at < (u64)FILL_RUN * PAGE_SIZE ? (u32)((end - at) / PAGE_SIZE) : FILL_RUN;
        u32 mair;
        if (!burrow_pages_there(m->burrow, m->burrow_offset + (at - m->vaddr_start), pa, n, &mair))
            extinction("burrow_fill: a page is missing");
        if (mmu_install_user_run(as, exempt, at, pa, n, m->prot, mair) != 0) return false;
        at += (u64)n * PAGE_SIZE;
    }
    return true;
}

// The mapping of `v` that was made at `vaddr`, or one like it: a sibling that guesses the
// address may have unmapped the first, and put anything in its place.
static struct Vma *made_at_in(struct AddrSpace *as, const struct Burrow *v, u64 vaddr, u64 length) {
    struct Vma *m = vma_lookup_in(as, vaddr);
    return m && m->burrow == v && m->vaddr_start == vaddr && m->vaddr_end - vaddr == length ? m : NULL;
}

// Takes [vaddr, vaddr + length) out, which mappings of `v` and nothing else lie in, each of them
// whole. Called with as->lock held, in a hold that knows of a piece of leaves in it at most; the
// lock is free after.
static void range_goes(struct Proc *p, const struct Burrow *v, u64 vaddr, u64 length) {
    struct AddrSpace *as = p->as;
    struct vma_gone gone = { 0 };
    // The JIT's memory is not a range detach's to end.
    if ((v->type == BURROW_TYPE_CODE
             ? burrow_unmap(p, vaddr, length)
             : vma_unmap_in(as, proc_resource_exempt(p), p, vaddr, length, &gone)) != 0)
        extinction("burrow_fill: a half-built mapping would not go");
    spin_unlock(&as->lock);
    burrow_gone_end(as, &gone);
}

// The same for the mapping that was made of `v` at `vaddr`, if it is there still.
static void made_goes(struct Proc *p, struct Burrow *v, u64 vaddr, u64 length) {
    if (made_at_in(p->as, v, vaddr, length)) range_goes(p, v, vaddr, length);
    else                                     spin_unlock(&p->as->lock);
}

// A death path walks the list of the space it has quiesced without the lock.
static bool list_is_anothers(const struct AddrSpace *as) {
    const struct Thread *t = current_thread();
    return as->quiesced && !(t->proc && t->proc->as == as);
}

void burrow_made_leaves_ahead(struct AddrSpace *as, const struct Burrow *v, u64 vaddr, size_t length) {
    const u64 end = vaddr + length;
    spin_lock(&as->lock);
    for (u64 at = vaddr; v && !list_is_anothers(as) && made_at_in(as, v, vaddr, length); ) {
        struct Vma *m;
        const u64 upto = leaves_end_in(as, at, end, &m);
        if (upto >= end) break;
        struct user_clear clear = { .tables = ~0u };
        leaves_go_in(as, m, at, upto, &clear);
        mmu_clear_end(&clear);
        at = upto;
        leaving_gap(as);
    }
    spin_unlock(&as->lock);
}

bool burrow_unmap_made(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length) {
    if (!v) return false;                // a guard has no Burrow either
    burrow_made_leaves_ahead(p->as, v, vaddr, length);
    spin_lock(&p->as->lock);
    const bool there = made_at_in(p->as, v, vaddr, length) != NULL;
    made_goes(p, v, vaddr, length);
    return there;
}

// Is `m` what a call has made of `v` at [vaddr, end), or what is left of that? Lent memory and a
// waterhole are mapped whole or not at all, for no unmap and no protect cuts such a mapping: one
// that is longer or shorter is a sibling's own.
static bool made_piece(const struct Vma *m, const struct Burrow *v, u64 vaddr, u64 end) {
    return m->burrow == v &&
           (!(m->flags & VMA_FLAG_SHARED_IN) || (m->vaddr_start == vaddr && m->vaddr_end == end));
}

// Takes out what is left of the mapping that a call has made of `v` at `vaddr`, before the call is
// refused. Between two holds a sibling may have cut it with protects, into as many mappings as it
// has pages, and have put memory of its own between them. So a hold looks at SCHED_LOOP_STRIDE
// mappings side by side, all of the call's or none, and takes a piece of their leaves, or them.
// One long unmap at a time gives back (ready_in), and this may be one: with something left to take
// it waits for the others. Called with no lock held; the answer is the call's: -T_E_NOMEM, nothing
// is left, or -T_E_IO, the thread is to die and something is.
static int made_rest_goes(struct Proc *p, struct Burrow *v, u64 vaddr, u64 length) {
    struct AddrSpace *as = p->as;
    const u64 end = vaddr + length;
    u64 at = vaddr, ahead = vaddr;       // nothing of `v` before the one, no leaf of it before the other
    int rc = -(int)T_E_NOMEM;
    bool dying = false;
    addrspace_hold_copies(as);
    while (at < end) {
        spin_lock(&as->lock);
        const struct Vma *m = vma_next_overlap_in(as, at, end);
        if (m && made_piece(m, v, vaddr, end)) {
            if (dying) {
                spin_unlock(&as->lock);
                rc = -(int)T_E_IO;
                break;
            }
            if (burrow_leaving_finish(as)) {     // the lock is free, and was: look again
                dying = true;
                continue;
            }
            m = vma_next_overlap_in(as, at, end);
        }
        if (!m) {
            spin_unlock(&as->lock);
            break;
        }
        const bool ours = made_piece(m, v, vaddr, end);
        const u64 lo = m->vaddr_start;
        u64 hi = m->vaddr_end;
        for (u32 looked = 1; looked < SCHED_LOOP_STRIDE; looked++) {
            m = m->next;
            if (!m || m->vaddr_start >= end || made_piece(m, v, vaddr, end) != ours) break;
            hi = m->vaddr_end;
        }
        if (!ours) {
            spin_unlock(&as->lock);
            at = hi;
        } else {
            struct Vma *first;
            ahead = ahead < lo ? lo : ahead < hi ? ahead : hi;
            const u64 upto = leaves_end_in(as, ahead, hi, &first);
            if (upto < hi) {
                struct user_clear clear = { .tables = ~0u };
                for (const struct Vma *o = first; o && o->vaddr_start < upto; o = o->next)
                    leaves_go_in(as, o, ahead, upto, &clear);
                mmu_clear_end(&clear);
                spin_unlock(&as->lock);
                ahead = upto;
            } else {
                range_goes(p, v, lo, hi - lo);
                at = hi;
            }
        }
        piece_gap(as, 0);
        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
    }
    addrspace_let_copies(as);
    piece_gap(as, 0);
    return rc;
}

int burrow_fill(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length) {
    struct AddrSpace *as = p->as;
    const bool exempt = proc_resource_exempt(p);
    const u64 end = vaddr + length, piece = (u64)SCHED_LOOP_STRIDE * PAGE_SIZE;
    for (u64 at = vaddr; ; at += piece) {
        // Asked again in each hold, for the lock was free: a sibling knows an address that the
        // program chose, and may guess one that the kernel did.
        // The leaves carry the rights and the pages of what is there now: a sibling's protect may
        // have cut the mapping, and what it left without rights has none.
        const u64 upto = end - at > piece ? at + piece : end;
        bool had = true;
        for (const struct Vma *m = vma_next_overlap_in(as, at, upto);
             had && m && m->vaddr_start < upto; m = m->next)
            if (m->burrow == v && m->prot)
                had = leaves_in(as, exempt, m, m->vaddr_start > at ? m->vaddr_start : at,
                                m->vaddr_end < upto ? m->vaddr_end : upto);
        if (!had && at == vaddr) {      // a piece of leaves at most, and nobody else has seen it
            made_goes(p, v, vaddr, length);
            return -(int)T_E_NOMEM;
        }
        if (!had) {
            spin_unlock(&as->lock);
            return made_rest_goes(p, v, vaddr, length);
        }
        if (end - at <= piece) break;
        if (burrow_piece_pause(as, at + piece)) return -(int)T_E_IO;
    }
    spin_unlock(&as->lock);
    return 0;
}

int burrow_fill_private(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length) {
    const int rc = commit(p, v, vaddr, length);
    return rc == -(int)T_E_NOMEM ? made_rest_goes(p, v, vaddr, length) : rc;
}

// The key of the futex word at `va`: the memory and the offset in it when spaces
// share that memory for good, else false, and the space and the address are the key.
// Only a type fixed at birth decides: a mark set later, as shared_out is, would
// change the key of a word somebody already sleeps on. Caller holds as->lock.
bool burrow_futex_key(const struct Vma *vma, u64 va, u64 *id, u64 *offset) {
    if (!vma || !vma->burrow || vma->burrow->futex_id == 0) return false;
    *id     = vma->burrow->futex_id;
    *offset = vma->burrow_offset + (va - vma->vaddr_start);
    return true;
}

// =============================================================================
// Diagnostics.
// =============================================================================

// R5-F F52 close: magic check on the read-only accessors. The asymmetric
// "queries are safe to call on freed VMOs" gap from the original impl
// could let a stale pointer return plausible-looking stale values. The
// magic check rejects with 0 — a defined sentinel — for any UAF. The
// cost is one load + compare per call.
size_t burrow_get_size(const struct Burrow *v) {
    if (!v) return 0;
    if (v->magic != VMO_MAGIC) return 0;
    return v->size;
}

// #130-R2 F3/F4: these read counts that EVERY mutator writes under v->lock
// (burrow_ref / _unref / _acquire_mapping / _release_mapping), and they do NOT
// take that lock. I asserted in the #130 R2 prompt that they did; they never
// have. The reviewer corrected the premise it was handed, which is the reason
// to write the truth down here rather than leave it in a round's transcript.
//
// Not taking the lock is deliberate: a caller may already hold it (v->lock is a
// leaf and these are diagnostics), so acquiring here would be a self-deadlock
// waiting for a caller to appear. The load is ACQUIRE instead, so the value is
// at least a coherent snapshot ordered against the releasing spin_unlock rather
// than a plain read the compiler may cache or sink.
//
// What that buys, on its own, is exactly one thing: the returned number was
// true at some instant. By itself it is NOT a basis for a lifecycle decision --
// by the time a caller branches, a peer may have dropped the last ref. "Did
// this drop free the pages?" is answered by burrow_unref_freed /
// burrow_release_mapping_freed, which decides it under
// the lock and REPORT it (#130); asking these counts "may I act?" without more
// is the predicted-event bug that #130 and #131 both were.
//
// "Without more" is the load-bearing part, and the first draft of this comment
// got it wrong by stating a flat prohibition. A caller MAY branch on these when
// it holds an EXTERNAL lock that makes the value stable, plus a ref-discipline
// argument for why no untracked party can bump it. Who asks about both counts
// asks in one hold of v->lock: burrow_idle for the image cache, whose header has
// the argument, burrow_total_refs for a caller outside the kernel.
int burrow_handle_count(const struct Burrow *v) {
    if (!v) return 0;
    if (v->magic != VMO_MAGIC) return 0;
    return __atomic_load_n(&v->handle_count, __ATOMIC_ACQUIRE);
}

int burrow_mapping_count(const struct Burrow *v) {
    if (!v) return 0;
    if (v->magic != VMO_MAGIC) return 0;
    return __atomic_load_n(&v->mapping_count, __ATOMIC_ACQUIRE);
}

// V-3b-1c-2b round-2 F1: the ATOMIC sum of both #847 counts, read under v->lock
// so the pair is a COHERENT SNAPSHOT -- not two separately-ACQUIRE'd loads whose
// relative order (unspecified for the operands of `+`) would otherwise decide
// soundness against a peer CPU mutating either count between them: a mapping-first
// read could see mapping==1 in the claim window, then handle==0 after the claimant
// (on another CPU) maps + releases the pin, summing to 1 and reclaiming under a
// live client map. The hazard is SMP cross-CPU, not local IRQ preemption -- the
// production caller (SYS_HOSTMEM_REFCOUNT) runs IRQ-masked end-to-end, and masking
// cannot serialize two CPUs; only v->lock can. Under v->lock every count mutation
// is excluded, so both reads reflect one instant. The sole caller holds the target
// Proc's as->lock, and as->lock -> v->lock is the established nesting
// (burrow_map -> vma_alloc -> burrow_acquire_mapping), so this cannot deadlock.
// Takes v (non-const): it locks. Returns 0 for a NULL/dead Burrow (never a
// reclaim-safe 1).
int burrow_total_refs(struct Burrow *v) {
    if (!v) return 0;
    if (v->magic != VMO_MAGIC) return 0;
    spin_lock(&v->lock);
    int refs = v->handle_count + v->mapping_count;
    spin_unlock(&v->lock);
    return refs;
}

#ifdef KERNEL_TESTS
u64 burrow_total_created(void)    { return g_vmo_created; }
u64 burrow_total_destroyed(void)  { return g_vmo_destroyed; }

// REVENANT R-1 test hooks — let test_burrow.c exercise the FILE-Burrow
// resident-page free path before the R-2 fault arm exists to populate slots.
size_t burrow_file_page_count_for_test(const struct Burrow *v) {
    if (!v || v->magic != VMO_MAGIC)
        extinction("burrow_file_page_count_for_test: bad Burrow");
    if (v->type != BURROW_TYPE_FILE)
        extinction("burrow_file_page_count_for_test: not a FILE Burrow");
    return v->page_count;
}

void burrow_file_install_page_for_test(struct Burrow *v, size_t idx) {
    if (!v || v->magic != VMO_MAGIC)
        extinction("burrow_file_install_page_for_test: bad Burrow");
    if (v->type != BURROW_TYPE_FILE)
        extinction("burrow_file_install_page_for_test: not a FILE Burrow");
    if (!pagemap_live(&v->pm) || idx >= v->page_count)
        extinction("burrow_file_install_page_for_test: idx out of range");
    if (pagemap_get(&v->pm, idx))
        extinction("burrow_file_install_page_for_test: slot already resident");
    struct page *p = alloc_user_pages(0, KP_ZERO, true);
    if (!p)
        extinction("burrow_file_install_page_for_test: alloc_pages OOM");
    if (pagemap_install(&v->pm, &v->lock, idx, p, NULL, true, NULL) != 0)
        extinction("burrow_file_install_page_for_test: install failed");
}

struct page *burrow_file_slot_for_test(const struct Burrow *v, size_t idx) {
    if (!v || v->magic != VMO_MAGIC)
        extinction("burrow_file_slot_for_test: bad Burrow");
    if (v->type != BURROW_TYPE_FILE)
        extinction("burrow_file_slot_for_test: not a FILE Burrow");
    return pagemap_get(&v->pm, idx);
}

struct page *burrow_lazy_slot_for_test(const struct Burrow *v, size_t idx) {
    if (!v || v->magic != VMO_MAGIC)
        extinction("burrow_lazy_slot_for_test: bad Burrow");
    if (v->type != BURROW_TYPE_ANON_LAZY && v->type != BURROW_TYPE_CODE &&
        v->type != BURROW_TYPE_ANON_SHARED)
        extinction("burrow_lazy_slot_for_test: not an ANON_LAZY, CODE or ANON_SHARED Burrow");
    return pagemap_get(&v->pm, idx);
}
#endif

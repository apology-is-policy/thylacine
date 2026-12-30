// Virtual Memory Object (BURROW) — kernel object representing a memory
// region, independent of any address space (P2-Fd / P3-Db).
//
// Per ARCHITECTURE.md §19 + specs/burrow.tla. A BURROW holds:
//   - size (page-aligned, rounded up at create)
//   - backing type (BURROW_TYPE_ANON at v1.0; PHYS at Phase 3; FILE post-v1.0)
//   - handle_count + mapping_count (the dual-refcount lifecycle)
//   - the backing pages (alloc_pages chunk; freed when both counts reach 0)
//
// State invariant pinned by specs/burrow.tla::NoUseAfterFree (TLC-checked):
//
//   pages alive iff (handle_count > 0 OR mapping_count > 0)
//
// API surface (P3-Db):
//   - burrow_create_anon / burrow_ref / burrow_unref — handle-side lifecycle.
//   - burrow_map(Proc, Burrow, vaddr, length, prot) — install a VMA in a Proc's
//     address space. Calls vma_alloc + vma_insert; mapping_count++ on
//     success. Returns 0 on success, negative errno on failure.
//   - burrow_unmap(Proc, vaddr, length) — remove the matching VMA from a
//     Proc; mapping_count--. At v1.0 the (vaddr, length) must match the
//     VMA exactly (no partial unmap; that's post-v1.0).
//   - burrow_acquire_mapping / burrow_release_mapping — the bare refcount-only
//     ops (renamed from old burrow_map/burrow_unmap). Internal to the vma
//     layer; not for general use. Public so test_burrow.c can exercise the
//     refcount lifecycle in isolation per specs/burrow.tla.
//
// At v1.0 P3-Db:
//   - BURROW_TYPE_ANON only. Eager allocation of one block, zeroed after it,
//     where order = ceil_log2(page_count). Size rounded up to page_count
//     * PAGE_SIZE. Wasted memory possible for non-power-of-two page_count
//     (acceptable for tests; production-grade per-page allocation deferred).
//   - burrow_map creates a VMA via vma_alloc + vma_insert, and no PTE: a
//     touch installs one (P3-Dc), or burrow_fill all of them, which every call
//     that hands out memory that is there does.
//   - SMP-safe lifecycle (#847): handle_count + mapping_count + the
//     dual-counter free decision are serialized by a per-Burrow spin_lock.
//     A multi-threaded Proc (stratumd) can have one thread close a Burrow
//     handle while another unmaps a mapping of the same Burrow; without the
//     lock the non-atomic ++/-- torn-updated the count and the two
//     `handle_count==0 && mapping_count==0` free sites raced (double-free or
//     leak). Pulled forward as the precursor to the #844 handle-lifetime
//     pass, whose handle_put drops the Burrow ref outside the table lock.
//
// Phase 3+ refinement (P3-Dc):
//   - arch_fault_handle's user-mode dispatch path → vma_lookup → page
//     allocate → PTE install in the per-Proc TTBR0 tree.
//
// Phase 3+ extensions:
//   - BURROW_TYPE_PHYS for DMA buffers (CMA-allocated; pinned).
//   - burrow_create_physical(paddr, size) for driver pre-existing-memory.
//
// Post-v1.0:
//   - BURROW_TYPE_FILE for Stratum page cache integration.
//   - Partial unmap (burrow_unmap with sub-VMA range; splits the VMA).

#ifndef THYLACINE_VMO_H
#define THYLACINE_VMO_H

#include <thylacine/page.h>         // #194: PAGE_SIZE (burrow_file_limit_known)
#include <thylacine/pagemap.h>      // B-1a': the charged sparse slot table (FILE / ANON_LAZY)
#include <thylacine/retain.h>
#include <thylacine/spinlock.h>     // #847: per-Burrow lock (spin_lock_t)
#include <thylacine/types.h>

struct Proc;
struct vma_dead;

// VMO_MAGIC — sentinel set at burrow_create_anon; checked at burrow_ref /
// burrow_unref / burrow_acquire_mapping / burrow_release_mapping. Sits at offset
// 0 so SLUB's freelist write on kmem_cache_free clobbers it; subsequent
// operation on a freed BURROW sees magic != VMO_MAGIC and extincts with a
// clear UAF diagnostic.
#define VMO_MAGIC 0x564D4F00BADC0DE5ULL    // 'BURROW\0' || 0xBADC0DE5

enum burrow_type {
    BURROW_TYPE_INVALID = 0,
    BURROW_TYPE_ANON    = 1,
    // P4-Ic1: BURROW_TYPE_MMIO — backing is a fixed physical-memory range
    // owned by a KObj_MMIO (the spec-pinned PA-exclusivity claim ticket
    // from P4-Ib). The Burrow holds a reference to the underlying
    // KObj_MMIO; `pages` is NULL (no alloc_pages backing); `pa` carries
    // the device PA. burrow_unref of a MMIO Burrow skips free_pages and
    // calls kobj_mmio_unref(kobj_mmio) to release the held reference.
    BURROW_TYPE_MMIO    = 2,
    // P4-Ic5b1b: BURROW_TYPE_DMA — backing is a kernel-allocated contiguous
    // page chunk owned by a KObj_DMA (PA-stable claim ticket from
    // P4-Ic5b1b). The Burrow holds a reference to the underlying KObj_DMA;
    // `pages` is NULL on the Burrow (the page chunk lives on the KObj_DMA
    // itself, not the Burrow); `pa` carries the buddy-chosen PA. Distinct
    // from BURROW_TYPE_ANON because:
    //   - The backing is owned by a separately-refcounted KObj_DMA (so
    //     handle_close on the user's KObj_DMA handle and burrow_unmap on
    //     the user's VMA can race; either path drops a ref on KObj_DMA
    //     and the last one frees the pages).
    //   - The PTE attrs are Normal cacheable (matches BURROW_TYPE_ANON;
    //     distinct from BURROW_TYPE_MMIO which uses Device-nGnRnE).
    // burrow_unref of a DMA Burrow skips free_pages and calls
    // kobj_dma_unref(kobj_dma) to release the held reference.
    BURROW_TYPE_DMA     = 3,
    // REVENANT / I-36: BURROW_TYPE_FILE — backing is a `length`-byte range of
    // a FILE, demand-paged one page at a time from a kernel-pinned Spoor (the
    // executable's Chan). This is the Plan 9 Image model (docs/REVENANT.md
    // §4.1): the kernel loads a binary by mapping each PT_LOAD text segment as
    // a file-backed VMA and faulting its pages in lazily (dev->read), instead
    // of slurping the whole ELF eagerly. `pages` is NULL (no contiguous
    // alloc_pages chunk); the per-page physical pages live in the pagemap
    // `pm` (B-1a': a charged, on-touch radix), read in on demand by the R-2
    // fault arm and freed at burrow_free_internal. The Burrow ADOPTS one reference on the backing
    // `spoor` (pinned at exec, never re-resolved at fault — the I-30 discipline)
    // and spoor_clunks it on the last unref. Text is R+X (W^X-clean by
    // construction — never writable); writable .data is eager-copied into a
    // BURROW_TYPE_ANON segment at exec (D4), so a FILE Burrow is read-only and
    // shareable across Procs (the Image's cross-Proc text share, R-3).
    BURROW_TYPE_FILE    = 4,
    // Overcommit / I-32 (ARCH §6.5 "The overcommit model"; SYS_BURROW_ATTACH_LAZY):
    // BURROW_TYPE_ANON_LAZY — backing is a `length`-byte ANONYMOUS region whose
    // pages are demand-ZEROED one at a time on first touch. The structural twin of
    // BURROW_TYPE_FILE but SIMPLER: there is no backing file, so the fault arm
    // allocates + zero-fills + installs RW/XN ENTIRELY under as->lock (no blocking
    // read -> no slow path / no pin / no death-interruptible read). `pages` is NULL
    // (no contiguous alloc_pages chunk); the per-page physical pages live in the
    // pagemap `pm` (the SAME field FILE uses), each slot absent until faulted
    // in (or after SYS_BURROW_DECOMMIT releases it), the map's own nodes
    // charged to the mapping address space as they are touched (B-1a': an
    // untouched reservation holds no node). The I-32 page_count
    // charge moves to FAULT time, per page — the whole point is a free reservation,
    // so page_count tracks true committed RSS. No `spoor` (anon), no file/cache
    // fields, no kobj. burrow_free_internal frees every resident page (order 0) +
    // destroys the pagemap (mirrors the FILE arm, minus the spoor_clunk).
    BURROW_TYPE_ANON_LAZY = 5,
    // I-42 (CL-7k; docs/JIT-ON-WX-DESIGN.md, LLVM-DESIGN.md §8):
    // BURROW_TYPE_CODE — an anonymous, demand-zeroed region that is the ONLY
    // backing object from which userspace may hold an EXECUTABLE mapping. Backing
    // is identical to BURROW_TYPE_ANON_LAZY (the sparse pagemap `pm`, each page
    // committed and charged on first touch; B-2a); the type is not a different
    // allocator, it is a different ADMISSIBILITY. It exists so "this region may carry an RX alias" is a property
    // the KERNEL mints at creation under CAP_JIT — never one a caller asserts at map
    // time. That is the G-2 WEAVE discipline (a shareable DMA region is minted by
    // SYS_DMA_CREATE_WEAVE, not flagged by its creator) applied to the W^X boundary:
    // with the property carried by the object, "may I map this executable?" is
    // answered by a field the caller cannot forge, and every future mapping path
    // gets the gate for free rather than having to remember it.
    //
    // The I-42 mechanism is TWO aliases of this one physical region in ONE Proc:
    // RW at VA_w (the JIT writes) and RX at VA_x (it executes). No PTE is ever
    // W AND X — each alias is a separate VMA with a separate, fixed prot, so
    // I-12 holds at page granularity exactly as it does for any other mapping.
    // This is the Lazarus W1.5 LSE alternatives-patcher's own discipline (it
    // writes .text through a transient RW-not-X scratch alias while the canonical
    // mapping stays RO+X) turned outward for userspace.
    //
    // Emitted bytes become fetchable only after an explicit SYS_ICACHE_SYNC over
    // the range — the D-cache-clean / I-cache-invalidate sequence the architecture
    // requires between a data write and an instruction fetch of the same address.
    // A page is also I-cache-invalidated when the fault arm commits it, before
    // either alias maps it, so an un-emitted page fetches its zeroes (UDF #0),
    // never a recycled page's stale lines.
    BURROW_TYPE_CODE    = 6,
    // V-2 (Warp-6 Venus / GPU-DESIGN 6.2.1): backing is a subrange of a PCI
    // hostmem BAR -- host-visible shared memory (VIRTIO_PCI_CAP_SHARED_MEMORY_
    // CFG, cfg_type 8), NOT device registers. `pages` is NULL (no alloc_pages
    // backing); `kobj_pci` pins the owning claim for the Burrow's lifetime;
    // `pa` is bars[shm.bar].pa + shm.offset + the caller's offset; `hostmem_mair`
    // is the create-time MAIR index (host-dictated CACHED -> WB / WC -> NC).
    // Unlike BURROW_TYPE_MMIO it is share-admissible (burrow_share_into): the
    // client's cacheable/NC RW mapping conveys zero hardware authority (I-45) --
    // a shared-memory window is device-passive DATA, not a command/register
    // surface the device interprets.
    BURROW_TYPE_HOSTMEM = 7,
    // Operator votes 117 + 119 (ARCH 28 I-44 + I-32; VIVARIUM 6.21): the
    // anonymous memory a fork SHARES -- Linux's MAP_SHARED|MAP_ANONYMOUS and a
    // shared map of /dev/zero. Backing is ANON_LAZY's (the sparse pagemap, each
    // page demand-zeroed on first touch); the type differs in what happens at
    // fork, where the child maps this same Burrow instead of a COW clone, so a
    // write by either side is the other's. A separate TYPE rather than a flag
    // because every private-lazy mechanism tests `type == BURROW_TYPE_ANON_LAZY`
    // (the COW routing, the clone, the swap, the release, the extension, the
    // populate), so each one refuses this Burrow without having to remember
    // to. Its pages are never COW-shared (a plain free), never released while
    // the Burrow lives (I-7: another space may map them), and paid by a payer
    // record (vote 119: the creating space pays every mint, whoever faults).
    // Never executable: no path mints it with an X ceiling.
    BURROW_TYPE_ANON_SHARED = 8,
    // The memory of a waterhole (SYS_WATERHOLE; ARCH 18.6,
    // docs/BROWSER-IPC-DESIGN.md section 5): an open file's bytes, which processes
    // that hold the file map. The pagemap's pages again, but every one is there
    // from birth, zeroed, and none goes before the Burrow does. A mapping has all
    // its leaves before the call that makes it returns, so touching one can neither
    // fail nor charge. No payer: every process that holds the file or maps it is
    // counted for the whole of it (HandleTable.held_pages, VMA_FLAG_SHARED_IN).
    // Data, never part of an image: a mapping joins no share family (I-39), and
    // burrow_map_waterhole, the only way in, refuses X.
    BURROW_TYPE_WATERHOLE = 9,
};

struct page;
struct vma_gone;       // <thylacine/vma.h>: what an unmap has still to give back
struct AddrSpace;      // <thylacine/addrspace.h> — LINEAGE L-1; burrow_lazy_populate /
                       //   burrow_map_in take one. Forward-declared so a translation
                       //   unit that includes only this header does not get the
                       //   -Wvisibility "will not be visible outside of this function"
                       //   warning (and, worse, a struct type incompatible with the
                       //   real one). Pre-existing since L-4a; noticed at L-4b.
struct KObj_MMIO;
struct KObj_DMA;
struct KObj_PCI;       // V-2: BURROW_TYPE_HOSTMEM pins the owning PCI claim
struct Spoor;          // <thylacine/spoor.h> — REVENANT: the pinned backing Chan

struct Burrow {
    u64            magic;          // VMO_MAGIC; clobbered to 0 in burrow_free_internal before kmem_cache_free (R9 F148 discipline; R13 F213)
    enum burrow_type  type;
    size_t         size;           // rounded-up to page_count * PAGE_SIZE
    size_t         page_count;
    // #847: serializes the two counts below + the dual-counter free decision
    // against concurrent ref/unref/{acquire,release}_mapping from sibling
    // threads of a multi-threaded Proc. Plain spin_lock (process-context only,
    // never from IRQ -- matches p->as->lock). KP_ZERO at create inits it
    // unlocked (SPIN_LOCK_INIT == {0}). burrow_free_internal runs OUTSIDE it, and
    // nothing is taken under it but what a wakeup takes (capacity_spare_moved). Lock order (with #844): handle-table lock -> v->lock (a
    // handle_get/dup acquire is under the table lock); never the reverse.
    spin_lock_t    lock;
    int            handle_count;   // open handles to this BURROW (under lock)
    int            mapping_count;  // open mappings / vma's (under lock)
    struct page   *pages;          // alloc_pages chunk; NULL after free; NULL for MMIO
    unsigned       order;          // for free_pages; unused for MMIO
    // P4-Ic1 / P4-Ic5b1b: hw-backed-Burrow fields. For BURROW_TYPE_ANON
    // these are zero. For BURROW_TYPE_MMIO: kobj_mmio is the underlying
    // KObj_MMIO whose PA claim this Burrow holds; pa is the device PA
    // (page-aligned, within kobj_mmio). For BURROW_TYPE_DMA:
    // kobj_dma is the underlying KObj_DMA whose pinned skein this Burrow
    // wraps, and `pa` is 0 -- WEAVE-SKEIN made the backing a LIST of
    // contiguous runs, so there is no base to add an offset to; the fault arm
    // resolves each page through kobj_dma_pa_at instead.
    // For BURROW_TYPE_HOSTMEM (V-2): kobj_pci is the owning PCI claim whose
    // hostmem BAR subrange this Burrow maps; pa is that subrange's absolute PA.
    // PCI MMIO mappings retain both kobj_mmio and kobj_pci. Other hw types
    // retain only their corresponding object;
    // all are NULL for BURROW_TYPE_ANON. The non-NULL hw ref is released at
    // burrow_free_internal via the type-dispatched switch.
    struct KObj_MMIO *kobj_mmio;   // NULL except for BURROW_TYPE_MMIO
    struct KObj_DMA  *kobj_dma;    // NULL except for BURROW_TYPE_DMA
    struct KObj_PCI  *kobj_pci;    // HOSTMEM or PCI-backed MMIO
    u64               pa;           // MMIO/HOSTMEM base PA; 0 for ANON and DMA
    u8                hostmem_mair; // HOSTMEM only: create-time MAIR_IDX_* (V-2)

    // REVENANT / I-36: BURROW_TYPE_FILE fields. Zero/NULL for every other type.
    // The Burrow ADOPTS one ref on `spoor` at burrow_create_file (the I-30 pin:
    // the backing Chan is pinned at exec, never re-resolved at fault) and
    // spoor_clunks it in burrow_free_internal on the last unref. `file_offset`
    // is the segment's base byte offset in the backing file; the segment length
    // is v->size. `file_devno` and `file_qid_path` name the backing file for
    // the maps listing; the Image cache keys its own slots (image.c), so a
    // binary replaced since keys afresh while the running Proc keeps the
    // Burrow it exec'd. `pm` is the sparse per-page
    // pagemap (B-1a': page_count slots behind a charged, on-touch radix -- an
    // untouched map holds no node; each slot absent until the R-2 fault arm
    // dev->reads that page in); the slots are protected by v->lock
    // (read/install), with the blocking dev->read done OUTSIDE the lock.
    // burrow_free_internal frees every resident page (order 0) + destroys the
    // map + clunks the spoor (free runs at {h:0,m:0} — no mapping holds it, so
    // no concurrent faulter touches the map).
    struct Spoor     *spoor;        // NULL except FILE: the adopted+pinned backing Chan
    // FILE: the hold on `spoor` is a keep, not a reference: the image cache
    // registered this Burrow (burrow_keep_spoor). Only the free reads it.
    bool              spoor_kept;
    // FILE: its file lost a name (burrow_lose_name), so the cache keeps it no longer than it
    // is in use. Written under the cache's lock and this one, read under either; never cleared.
    bool              unnamed;
    // FILE: the image cache holds a handle reference, from the entry until an image that has left
    // it is empty (image.c), so a free meanwhile is another's drop too many.
    bool              cached;
    // FILE: the pages counted as spare in the pool (capacity_spare_moved): all that are resident,
    // and the nodes over them, while nobody but the cache holds this Burrow, else none. Under v->lock.
    u32               spare;
    u64               file_offset;  // FILE: segment base byte offset in the backing file
    // #194 (I-32): bytes in the backing file, sampled ONCE when the Burrow is
    // created (image_lookup_or_create stamps it from the caller's stat; the
    // close-to-open posture makes creation-time the honest sample point). The
    // fault arm refuses to demand-page a page WHOLLY past round_up(file_limit)
    // -- Linux's SIGBUS-past-EOF -- so no anonymous-in-effect page is ever
    // minted against the uncharged FILE posture. BURROW_FILE_LIMIT_UNKNOWN
    // disables the bound (a backing Dev with no stat_native: the baked,
    // immutable ramfs -- argued at the image.c stamp site).
    u64               file_limit;   // FILE: backing file size in bytes at create
    // FILE: the exec class, fixed at create (the Image key's `exec`). The fault
    // arm syncs the I-cache for every page filled into an exec-class Burrow,
    // whichever mapping's fault filled it: a protect can cut an RX mapping
    // down to R, so the faulting mapping's prot does not say whether some
    // other mapping of the Burrow executes the page. vma_args_ok refuses an
    // executable mapping of a Burrow that is not exec-class.
    bool              file_exec;
    u64               file_devno;   // FILE: backing devno    (sampled at create)
    u64               file_qid_path;// FILE: backing qid.path (sampled at create)
    // Votes 118 + 119 (I-32): the pages of a PRIVATE image (FILE) or of a
    // shared anonymous Burrow (ANON_SHARED) are their payer's. payer_record
    // is fixed before the Burrow is published (image_lookup_or_create's
    // private arm or the cache's bypass; burrow_create_anon_shared) and read
    // without a lock. The rest
    // is the payer record, read and written only under g_payer_lock
    // (burrow.c): payer is the address space charged for every resident
    // page -- NULL once it has died (lapsed) -- and payer_charge_pages is the
    // resident count (plus an ANON_SHARED map's nodes, vote 121, plus what a
    // fill has charged and is installing under its as->lock), which a live
    // payer has paid exactly. The payer's list of the Burrows it pays
    // for (AddrSpace.paid_burrows) is what lets its teardown lapse them, so the
    // pointer never outlives the descriptor it names.
    bool              payer_record;
    bool              payer_exempt;
    u32               payer_charge_pages;
    struct AddrSpace *payer;
    struct Burrow    *paid_next;
    struct Burrow    *paid_prev;
    struct pagemap    pm;           // FILE / ANON_LAZY / CODE / ANON_SHARED / WATERHOLE: the sparse slot table; not live for other types
    // ANON_SHARED / WATERHOLE: names this memory to a futex in every space that
    // maps it (burrow_futex_key). From a global counter, never 0 and never reused:
    // a thread asleep on a word in it holds nothing of the Burrow, so the memory can
    // go without it, and what is allocated at the address next is another memory.
    // 0 for the types whose futexes are keyed by the space.
    u64               futex_id;

    // #131/#132: WHO PAID the I-32 page_count for this region, and how much.
    // A Burrow's `type` tells you the region's SHAPE; it has never told you who
    // paid, and every refund site before this recorded field had to INFER the
    // payer from the shape it happened to be looking at. That inference is what
    // #122 got wrong at the detach path (refunding a SHARED_IN mapping nobody
    // paid for) and what #132 got wrong again at the two Loom refunds -- where
    // "p owns the Loom" was silently read as "p paid for the buffer", though a
    // registered buffer may be a weft ring NETD paid for (the shipped Weft-6c-1
    // path). Recording the payer makes a refund ATTRIBUTED instead of inferred,
    // so a new refund site is safe by construction rather than by remembering.
    //
    // charge_as_id names the ADDRESS SPACE that paid (AddrSpace.id -- never a
    // pointer: the payer can die while the region lives on in a consumer, and
    // a raw pointer would dangle; never the pid, which survives exec and would
    // let a handle that outlived the outgoing space refund against the
    // successor's, which never paid -- B-1a' audit F4). Both are under `lock`,
    // and the release is a CLAIM (read-and-clear) so exactly one caller ever
    // refunds; charge_pages == 0 means unpaid or already released.
    u64              charge_as_id;  // the paying address space's id; meaningful iff charge_pages != 0
    u32              charge_pages;  // what it paid (buddy-rounded, the alloc's own count)

    // #131: set once by burrow_share_into -- this region has been mapped into
    // a SECOND Proc. Monotonic (a region is never un-shared in a way that
    // returns the charge to the sharer). It is the discriminator the sharer's
    // own detach needs: when the sharer unmaps and the region survives, this
    // says whether the survivor is somebody ELSE (release the charge -- the
    // sharer can no longer reach the pages) or the sharer's OWN other claim,
    // e.g. a Loom registered-buffer pin (keep it -- that claim's own drop
    // refunds). Read under `lock`.
    bool             shared_out;

    // The payer's last mapping went while a handle, its own, held the region: a call that has let
    // the lock go in the middle has one. The last handle's drop settles then, though a fork may
    // still map the region, for nobody of the payer's comes after it. A new mapping of the payer's
    // takes it back, but not one that was lent to it (burrow_share_into). (A ring's pin is never
    // beside a fork's mapping: a ring registers what is written, and a fork shares what nobody
    // writes.) Under `lock`.
    bool             payer_unmapped;

    // Set once: something writes the block past the mapping of the space that attached it.
    // The guests of a share do (SYS_WEFT_SHARE), and so does an I/O ring, which reaches its
    // own block and its registered buffers by the kernel's address, whatever has become of
    // the mapping since. Such a block can never again be one "that nobody writes", which is
    // what lets a fork share an eager block outright (clone_one_vma). Set under `lock`, first
    // in an as->lock hold of that space or before anybody maps the block, so that lock is
    // enough for the fork to read it.
    bool             written_past;

    // D-3c F1: a single-linked stack for DEFERRED free. A teardown that runs
    // under as->lock cannot free a Burrow inline -- the FILE arm's spoor_clunk
    // may sleep (a 9P Tclunk), and sleeping under a plain spinlock is the
    // lock-across-sleep extinction. So the locked teardown decrements the
    // mapping ref (burrow_release_mapping_settled_deferred), and if that was
    // the last ref it pushes the dead Burrow onto a caller-local stack via this
    // link and frees the whole chain (burrow_free_deferred) AFTER dropping
    // as->lock.
    // Meaningful ONLY while a Burrow sits on such a stack -- {handle:0,map:0},
    // unreachable by any other path, so the write needs no lock; NULL always
    // otherwise. (Or a cached image whose session nobody else holds, with a handle
    // reference of the stack's own. No second stack takes it: a drop pushes at a
    // handle count of 1 only, and this reference makes it 2. Or an image that is
    // leaving the cache, until it is empty, under the cache's lock: it has the cache's
    // reference and no mapping, so no drop but the last is to come.) This is the teardown twin of #193 (which hoisted the mmap
    // success-path construction-handle unref outside the lock for the same
    // reason). Freeing inline was the pre-D-3 norm because every detachable
    // Burrow's free was non-sleeping (ANON free_pages); D-3 put a 9P-backed
    // FILE Burrow at a guest-detachable address, which is what made it live.
    struct Burrow   *deferred_free_next;

    // B-1a: the fork's per-source dedupe cursor. addrspace_clone mints ONE
    // clone per SOURCE Burrow, not per VMA: once a protect (or a D-3b window)
    // has split a lazy mapping into pieces, several VMAs of one address space
    // name one Burrow, and a clone per VMA would take one COW share per PIECE
    // on every resident page -- the count would lie from the fork onwards
    // (cow.tla::BUGGY_CLONE_PER_PIECE; ShareIsHolderCount). The first piece
    // mints and parks the clone here; later pieces of the same Burrow map it.
    // Meaningful ONLY under the source address space's lock, for the duration
    // of one addrspace_clone, which clears every cursor it set before it
    // unlocks -- NULL at all other times, and never read by anything else.
    struct Burrow   *clone_cursor;

    // The slot that the count of a commit looked at last here, and the number of that count
    // (lack_in, burrow.c). A range can go from one Burrow to another and back, and a node that
    // the first part needs is not the second part's as well. Under the lock of the one space
    // that maps it, and stale as soon as another count has begun.
    u64              count_run;
    size_t           count_slot;

    // ARCH 6.5 "Adjacent anonymous mappings merge" (B-3e): ANON_LAZY only.
    // Every mapping of the Burrow puts its byte offset 0 at ONE address,
    // lazy_va0 = vaddr_start - burrow_offset: a split or a trim moves start
    // and offset together, a fork's clone is mapped at the parent's
    // addresses, and nothing maps an ANON_LAZY Burrow by handle. That is
    // what lets an extension reason from "these addresses are free" to
    // "these offsets are mapped by no VMA". Stamped when the Burrow's first
    // mapping is inserted and compared at every later insert
    // (burrow_lazy_bind_va0); a mapping at another bias sets
    // lazy_multi_bias, and such a Burrow is never extended. Under `lock`.
    u64              lazy_va0;
    bool             lazy_va0_set;
    bool             lazy_multi_bias;

    // Who can keep this Burrow alive pays through here (retain.h). NULL for memory that
    // nobody has shared or registered, and for a DMA wrapper, whose object has the record.
    struct retain_unit *retain;
};

_Static_assert(__builtin_offsetof(struct Burrow, magic) == 0,
               "magic must be at offset 0 — SLUB freelist write on free "
               "clobbers it (use-after-free defense)");

// Bring up the BURROW subsystem. Allocates the SLUB cache. Must be called
// after slub_init; idempotent guard panics on re-call.
void burrow_init(void);

// Allocate an anonymous BURROW of `size` bytes. Size is rounded up to a
// multiple of PAGE_SIZE. Backing pages are allocated eagerly via
// alloc_pages(order), and zeroed, where order = ceil_log2(page_count) —
// this rounds the allocation up to a power of two of pages, possibly
// wasting some.
//
// Returns a struct Burrow * with handle_count=1, mapping_count=0,
// representing the caller's exclusive initial reference. Returns NULL
// on:
//   - size == 0
//   - SLUB OOM
//   - alloc_pages OOM
//   - a death of the calling thread, seen while zeroing
//
// The caller holds no spin lock: a block of SCHED_LOOP_STRIDE pages or more
// gives the CPU up while it is zeroed.
//
// The caller's handle_count=1 is "consumed" — handle_alloc on this
// BURROW does NOT increment; burrow_create_anon's count of 1 IS the count
// that the eventual handle_close will decrement.
//
// `exempt` is the creator's I-32 exemption: the chunk is a user allocation
// (alloc_user_pages), refused past the user pool unless exempt (B-1a').
struct Burrow *burrow_create_anon(size_t size, bool exempt);

// P4-Ic1: burrow_create_mmio — wrap a KObj_MMIO in a Burrow so the
// VMA + page-fault dispatch path can install device-memory PTEs
// uniformly with the anon-Burrow flow.
//
// The Burrow takes a reference on the KObj_MMIO via kobj_mmio_ref so
// the underlying PA claim survives the caller's eventual kobj_mmio_unref
// (typically the user's handle_close on their KOBJ_MMIO handle). The
// Burrow's reference is released when burrow_free_internal fires
// (handle_count + mapping_count both reach 0).
//
// Returns the Burrow with handle_count=1 (caller's construction
// reference, consumed by either burrow_map → burrow_unref transfer or
// explicit burrow_unref).
//
// Returns NULL on:
//   - NULL kobj_mmio, corrupted magic.
//   - kobj_mmio->size == 0 (defensive; kobj_mmio_create rejects this).
//   - SLUB OOM.
//
// At v1.0 P4-Ic1 the Burrow does NOT install any PTEs — that's the
// VMA layer's job at burrow_map. Demand-page integration in
// arch/arm64/fault.c (handling the MMIO PA + device-memory PTE attrs)
// lands at P4-Ic2.
struct Burrow *burrow_create_mmio(struct KObj_MMIO *kobj_mmio);
struct Burrow *burrow_create_pci_mmio(struct KObj_PCI *pci, u32 bar,
                                     u64 offset, size_t length);
// V-2: wrap a subrange of a PCI hostmem BAR in a share-admissible Burrow.
// `pa` is the absolute CPU PA of the subrange base (page-aligned), `len` its
// byte length (page multiple, non-zero), `mair_idx` the host-dictated MAIR
// attribute index (MAIR_IDX_NORMAL_WB / _NORMAL_NC). Takes one kobj_pci_ref
// for the Burrow's lifetime (released in burrow_free_internal). Returns NULL
// on OOM or bad args.
struct Burrow *burrow_create_hostmem(struct KObj_PCI *kobj_pci, u64 pa,
                                     size_t len, u8 mair_idx);

// P4-Ic5b1b: burrow_create_dma — wrap a KObj_DMA in a Burrow so the
// VMA + page-fault dispatch path can install user-VA mappings backed
// by the kernel-allocated pinned page chunk.
//
// The Burrow takes a reference on the KObj_DMA via kobj_dma_ref so the
// underlying page chunk survives the caller's eventual handle_close on
// their KOBJ_DMA handle. The Burrow's reference is released when
// burrow_free_internal fires (handle_count + mapping_count both reach 0).
//
// Returns the Burrow with handle_count=1 (caller's construction
// reference, consumed by either burrow_map → burrow_unref transfer or
// explicit burrow_unref).
//
// Returns NULL on:
//   - NULL kobj_dma, corrupted magic.
//   - kobj_dma->size == 0 (defensive; kobj_dma_create rejects).
//   - SLUB OOM.
//
// Distinct from burrow_create_mmio in its leaves: DMA Burrows have Normal
// cacheable PTEs (CPU + device coherent on QEMU virt's VirtIO transports), but
// not those of a buffer from the memory that a board keeps for its devices
// (mm/devmem.h), MMIO Burrows Device-nGnRnE ones. burrow_pages_there decides.
struct Burrow *burrow_create_dma(struct KObj_DMA *kobj_dma);

// REVENANT / I-36: burrow_create_file — the file-backed demand-paged text
// Burrow (the Plan 9 Image realized as BURROW_TYPE_FILE; docs/REVENANT.md §4).
// Backs a `length`-byte segment of the file behind `spoor`, starting at byte
// `file_offset`. The Burrow ADOPTS one reference on `spoor` (transfers
// ownership, like loom_register_handles "adopt the caller's ref"):
//   - on SUCCESS the Burrow owns the ref and spoor_clunks it at
//     burrow_free_internal (the last unref);
//   - on FAILURE (NULL return) the caller RETAINS its ref (must spoor_clunk it)
//     — burrow_create_file takes NO ref on any error path.
// `spoor` should be opened OEXEC (the R-2 fault arm dev->reads it) and is
// pinned for the Burrow's life (the I-30 "pin at exec, never re-resolve at
// fault" discipline). The backing file's devno and qid.path are sampled from
// `spoor` here, for the maps listing.
// `exec` is the Burrow's exec class (file_exec): only an exec-class Burrow may
// be mapped executable, and every page filled into one is I-cache synced.
//
// The backing pages are NOT allocated here — they are demand-paged one at a
// time by the R-2 fault arm into the sparse pagemap (initialized here for
// page_count slots; no node until a page is). `length` is rounded up to a page multiple
// (size = page_count * PAGE_SIZE); v->pages stays NULL + v->order 0 (FILE has
// no contiguous alloc_pages chunk). handle_count starts at 1 (the construction
// reference, consumed by burrow_map -> burrow_unref transfer or explicit unref).
//
// Returns NULL (taking NO spoor ref) on:
//   - NULL spoor / corrupted spoor magic, burrow_init not run, length == 0,
//     length overflow, SLUB OOM, or pagemap OOM.
struct Burrow *burrow_create_file(struct Spoor *spoor, u64 file_offset, size_t length,
                                  bool exec);

// The image cache registered v: its reference on the backing Spoor becomes a
// keep, so the file counts against whoever opened it only while something else
// holds it (ARCH 21.12 part 7). Once, by a caller holding a handle reference;
// no lock held, since it can run Dev.handover.
void burrow_keep_spoor(struct Burrow *v);

// The file of a cached image lost a name. Marks the image, and says whether the cache's own
// reference is all that is left of it. The caller holds the cache's lock, and that reference.
bool burrow_lose_name(struct Burrow *v);

// Is a cached image's one reference, the cache's own, all that is left of it? Both counts in one
// hold of v->lock: the last unmap can turn its mapping into a reference, and that is no idle image.
bool burrow_idle(struct Burrow *v);

// #194: `file_limit` sentinel + validity predicate. A limit in the top page's
// worth of u64 values would wrap the fault arm's round-up, so the predicate
// excludes the whole band -- a hostile server reporting a near-2^64 size gets
// the UNBOUNDED (pre-#194) behavior, never a wrapped false-BUS window.
#define BURROW_FILE_LIMIT_UNKNOWN ((u64)-1)
static inline bool burrow_file_limit_known(u64 lim) {
    return lim < (u64)-1 - (u64)(PAGE_SIZE - 1);
}

// Overcommit / I-32: burrow_create_anon_lazy — the demand-ZERO anonymous Burrow
// (ARCH §6.5 "The overcommit model"; SYS_BURROW_ATTACH_LAZY). Reserves a `size`-byte
// anonymous region (rounded up to whole pages) but allocates NO backing pages: each
// page faults in zero-filled on first touch (the BURROW_TYPE_ANON_LAZY arm of
// userland_demand_page), into the sparse pagemap initialized here (page_count
// slots; no node until a page is). The structural twin of burrow_create_file minus the
// backing Spoor — the simpler half (zero-fill, no read). handle_count starts at 1
// (the construction reference, consumed by burrow_map -> burrow_unref transfer or
// explicit unref); pages == NULL, order 0 (no contiguous chunk).
//
// Returns NULL on: burrow_init not run (extincts), size == 0, size overflow, SLUB
// OOM, or pagemap OOM.
struct Burrow *burrow_create_anon_lazy(size_t size);

// Votes 117 + 119: burrow_create_anon_shared -- the anonymous Burrow a fork
// shares (BURROW_TYPE_ANON_SHARED). Allocation is burrow_create_anon_lazy's;
// the record is set before return, `payer` the creating space (exempt: its
// I-32 verdict), so the first mapping into that space is a payer mapping.
// NULL as burrow_create_anon_lazy.
struct Burrow *burrow_create_anon_shared(size_t size, struct AddrSpace *payer,
                                         bool exempt);

// I-42 / CL-7k: burrow_create_code — the dual-mappable CODE Burrow, the only
// backing object from which userspace may hold an executable mapping
// (docs/JIT-ON-WX-DESIGN.md; LLVM-DESIGN.md §8). Allocation is byte-identical to
// burrow_create_anon_lazy (B-2a: nothing allocated until a page is touched); the
// ONLY difference is `type`, which is the kernel-minted, create-immutable
// admissibility token the RX-mapping gate reads.
//
// The demand-zero commit is load-bearing here, not incidental hygiene: a code
// page handed back with stale contents would be a region the Proc can EXECUTE
// without having written it. Zero-filled AArch64 decodes as UDF #0 (an
// always-undefined encoding), so an un-emitted page faults rather than running
// whatever the previous owner left behind.
//
// Callers MUST hold CAP_JIT (enforced at the syscall boundary, not here — this
// is the mechanism; kernel tests drive it directly). handle_count starts at 1
// (the construction reference), mapping_count 0, exactly as burrow_create_anon.
//
// Returns NULL on: burrow_init not run (extincts), size == 0, size overflow, SLUB
// OOM, or pagemap OOM.
struct Burrow *burrow_create_code(size_t size);
// LINEAGE L-4b: clone an ANON_LAZY Burrow for a forking address space -- Plan 9's
// dupseg. The result is a SEPARATE Burrow of the same size whose pagemap holds
// the SAME page pointers, one extra COW share taken per resident page.
//
// WHY A CLONE AND NOT A SHARED REFERENCE. A COW break has to put the private page
// somewhere, and a shared Burrow's slot is the one place it cannot go -- the other
// sharer still needs the pristine page there. Cloning gives each address space a
// slot it may overwrite; cow.h has the rest of the argument, including why that in
// turn forces the share count onto the PAGE rather than onto a slot.
//
// The clone preserves the property every other ANON_LAZY path already relies on:
// ONE Burrow, ONE address space (burrow_share_into admits only ANON and the DMA
// weave, and SYS_BURROW_ATTACH_LAZY drops the construction handle, so no
// ANON_LAZY Burrow is reachable from two address spaces). Since B-1a a Burrow
// may be mapped by SEVERAL VMAs of that one address space -- a protect splits a
// mapping into pieces -- and every one of them faults under the same as->lock,
// which is still what lets the break's slot swap be serialized by the faulting
// address space's OWN lock.
//
// burrow_clone_empty makes the clone: the source's size, no page, and a construction handle.
// NULL on a Burrow that is not ANON_LAZY, a malformed one, or OOM.
//
// burrow_clone_some shares one piece of what the mapping `v` of `as` has of its Burrow: the
// first resident pages from `at` on, under one node of its pagemap and in at most `most`
// slots. Their leaves in `as` go, their tables stay (`c->tables` is 0), and the caller ends `c`
// before it lets the lock go: from then on no CPU can store to those pages. *stop is where the
// next piece starts, v's end when there is none. Returns the pages and nodes the clone has more, which the caller charges to
// the child as one decision, or -1 with no page shared when a node could not be allocated (a
// user page under `exempt`'s pool policy). The caller holds as->lock, and `as` stands still
// from the first piece to the last (addrspace_clone).
//
// NON-resident slots stay NULL in the clone, and that is correct rather than lazy:
// a slot with no page has never been written, so it reads as zero -- and each side
// demand-zeroing its own page after the fork is exactly the divergence a fork is
// supposed to produce.
//
// A share takes the global COW lock beneath the Burrow's -- the established
// as->lock -> v->lock -> g_cow_lock order.
struct Vma;
struct user_clear;
struct Burrow *burrow_clone_empty(const struct Burrow *src);
int burrow_clone_some(struct AddrSpace *as, const struct Vma *v, struct Burrow *clone,
                      u64 at, u32 most, bool exempt, struct user_clear *c, u64 *stop);

// LINEAGE L-4b: swap a private page into one ANON_LAZY slot, replacing `expect`.
// The COW break's commit step -- separated out so burrow.c keeps its monopoly on
// the pagemap and on the v->lock discipline.
//
// Returns true when the slot still held `expect` and now holds `replacement`.
// Returns false if the slot has changed (unreachable at v1.0 -- see the ONE
// Burrow, ONE address space property above -- so the caller may treat it as a
// bail rather than a retry).
//
// Does NOT touch either page's share count: the caller establishes the new page's
// count BEFORE the swap (it must be set before the page is reachable) and releases
// the old page's AFTER it (the retained share is the pin that keeps a concurrent
// exit from freeing the page mid-copy -- cow.tla::BUGGY_TEARDOWN_NO_PIN).
bool burrow_lazy_swap_slot(struct Burrow *v, size_t slot,
                           struct page *expect, struct page *replacement);

// LINEAGE L-4a: make slots [first, first+n) of an ANON_LAZY Burrow resident up
// front, instead of leaving them to the demand-zero fault arm. exec is the only
// caller: it has bytes to put in these pages (a segment's `filesz`, or the argv/
// auxv frame), so faulting them in and then writing them would allocate the same
// pages one syscall later for no gain.
//
// Charges the I-32 page axis against `as` -- the SAME per-page charge the fault
// arm makes, taken here because these pages are resident for the same reason and
// `page_count == true RSS` (ARCH §6.5) must hold either way. Charged ONCE for the
// whole run so the cap decision sees the entire request; a run that would straddle
// the budget is refused whole rather than half-populated. Takes as->lock
// (addrspace_charge_pages' stated precondition) and v->lock, in that order; the
// buddy allocator is entered under NEITHER (the leaf-lock discipline burrow.c
// already keeps for free_pages).
//
// ALL-OR-NOTHING: on any failure every page this call installed is freed and the
// whole charge returned, leaving the Burrow exactly as it was found -- so a caller
// that gives up can simply burrow_unref. Returns 0, or -1 on: a non-ANON_LAZY
// Burrow, a range outside page_count, an alloc_pages shortfall, an over-cap charge,
// a death of the calling thread, or a slot in the run that was ALREADY resident (a
// caller bug -- exec populates each run exactly once; failing closed beats silently
// miscounting the charge). The caller holds no spin lock: a long run gives the CPU up.
int burrow_lazy_populate(struct AddrSpace *as, bool exempt, struct Burrow *v,
                         size_t first, size_t n);

// ARCH 6.5 "Adjacent anonymous mappings merge": stamp an ANON_LAZY Burrow's
// bias -- the address of its byte offset 0 -- at its first mapping, or check
// a later mapping against it (struct Burrow, lazy_va0). A mapping at another
// bias marks the Burrow lazy_multi_bias, which burrow_lazy_extend refuses:
// only the merge needs one bias, and a kernel caller may map one lazy Burrow
// twice. Other types return at once (a CODE Burrow's two aliases differ by
// design). vma_insert_in calls it once the mapping is linked; takes v->lock.
void burrow_lazy_bind_va0(struct Burrow *v, u64 va0);

// ARCH 6.5 "Adjacent anonymous mappings merge": make slots [first, first + n)
// of an ANON_LAZY Burrow ready for a mapping of it to cover -- a reservation
// an adjacent mapping absorbs instead of minting a Burrow. The caller holds
// `as`'s lock and has found the addresses those slots sit at (at the
// Burrow's one bias) unmapped, so no VMA maps the slots and, by NoOrphan
// (specs/capacity.tla), none holds a page. That is CHECKED here, not
// trusted: a resident slot in the range extincts, since it would reach EL0
// as old memory where a fresh reservation reads zero. A Burrow that ends
// short of the range grows to cover it (pagemap_grow; nodes charged to
// `as`). `maps_here` is the caller's count of the Burrow's mappings in `as`.
// Returns 0, or -1 with nothing changed: not a live ANON_LAZY Burrow, a
// handle names it (another holder could reach it outside this address
// space), its mapping count exceeds `maps_here` (another space maps it),
// it is mapped at a second bias (its free addresses no longer say which
// offsets are free), a retention claim is or was on it (a claimed object keeps
// its size, retain.h), or the growth was refused. No caller claims lazy memory
// today: a buffer's registration, a share and a waterhole's mapping take other
// types only.
int burrow_lazy_extend(struct AddrSpace *as, bool exempt, struct Burrow *v,
                       int maps_here, size_t first, size_t n);

// LINEAGE L-4a: the kernel direct-map address of one resident ANON_LAZY slot, or
// NULL if the slot is not resident (or the Burrow is the wrong type / the slot is
// out of range).
//
// PRECONDITION -- the Burrow must be PRIVATE to the caller: not yet mapped into any
// address space, and not yet reachable from a second thread. That is exec's
// situation and nothing else's (it creates the Burrow, populates it, fills it, and
// only then burrow_map_ins it), which is what makes the returned raw pointer safe
// without a lifetime guard: no concurrent decommit or teardown can free the page
// under the caller. Do NOT reach for this from a path where the Burrow is live.
void *burrow_lazy_slot_kva(struct Burrow *v, size_t slot);

// Increment handle_count. Maps to spec's HandleOpen action. Called by
// handle_dup (and Phase 4's handle_transfer_via_9p) for KOBJ_BURROW
// handles.
//
// Extincts on NULL or corrupted magic (UAF defense).
void burrow_ref(struct Burrow *v);

// From now on something writes `v` past its mapping (Burrow.written_past, which names the lock).
void burrow_note_written_past(struct Burrow *v);

// Decrement handle_count. If both counts reach 0, free pages and the
// struct. Maps to spec's HandleClose action. Called by handle_close
// for KOBJ_BURROW handles.
//
// Extincts on corrupted magic or zero-ref unref. NULL is a safe no-op.
//
// IMPORTANT: after the last unref that triggers free, the v pointer
// is INVALID — the SLUB freelist clobbers magic and the memory may be
// reused. Callers must not dereference v after the unref that brings
// both counts to 0.
void burrow_unref(struct Burrow *v);

// Increment mapping_count (refcount-only — does NOT install a VMA or
// PTEs). Maps to spec's MapVmo action. Internal helper used by the VMA
// layer (vma_alloc) and by tests that exercise the refcount lifecycle in
// isolation. Public callers should use burrow_map(Proc, ...) below.
//
// Extincts on NULL, corrupted magic, or BURROW whose pages have been
// freed (this is impossible if the caller holds a handle — the handle
// keeps handle_count > 0, which keeps pages alive).
//
// Was named `burrow_map` pre-P3-Db; renamed when the high-level
// burrow_map(Proc*, ...) entry point arrived.
void burrow_acquire_mapping(struct Burrow *v);

#ifdef KERNEL_TESTS
// Decrement mapping_count (refcount-only — does NOT remove any VMA).
// If both counts reach 0, free pages and the struct. Maps to spec's
// UnmapVmo action. Internal helper used by the VMA layer (vma_free).
// Public callers should use burrow_unmap(Proc, ...) below.
//
// Extincts on NULL, corrupted magic, or zero-mapping unmap.
//
// IMPORTANT: same pointer-invalidation caveat as burrow_unref.
//
// Was named `burrow_unmap` pre-P3-Db.
void burrow_release_mapping(struct Burrow *v);
#endif // KERNEL_TESTS

// #130: the ref-drop primitives, reporting whether THIS drop freed the pages.
//
// I-32 charges OCCUPANCY, so the uncharge belongs to the drop that ENDS the
// occupancy. Which drop that is cannot be predicted from the VMA or the Burrow
// type: a Loom ring, a Loom registered buffer, and a Weft share each hold a
// handle_count ref that can outlive the mapping, so "the VMA went away" and
// "the pages went away" are different events. Each charger pairs its uncharge
// to the bool rather than inferring the event from a type or from a
// handle_count sampled BEFORE the drop (which is both racy and, on the normal
// Loom teardown order, simply wrong -- the #130 P1).
//
// The void-returning names above stay as wrappers for the many callers that
// have no charge to settle.
#ifdef KERNEL_TESTS
bool burrow_unref_freed(struct Burrow *v);
#endif // KERNEL_TESTS
bool burrow_release_mapping_freed(struct Burrow *v);

// D-3c F1: the DEFERRED free. A teardown under as->lock drops its mapping ref
// with burrow_release_mapping_settled_deferred (below), which returns the dead
// Burrow (or NULL) WITHOUT freeing; the caller, once it has dropped as->lock,
// frees it here. Together they keep the FILE arm's sleeping spoor_clunk off the
// locked teardown path (the twin of #193). See the deferred_free_next field.
// An image that only the image cache holds, of a session nobody can open again, comes
// back the same way, alive and with a handle reference, for the cache to let go here.
// Frees `v` and every Burrow chained behind it on deferred_free_next (B-1a': a
// range detach drops several last refs in one locked pass and hands back the
// chain). NULL-safe; unlinks as it goes.
void burrow_free_deferred(struct Burrow *v);

// #131/#132: the I-32 charge record -- WHO paid, so a refund is attributed
// instead of inferred from the region's shape (see struct Burrow above).
//
// burrow_charge_record: stamp the payer at the eager charge. Called by each
// site that succeeds a proc_page_charge for a whole region (SYS_BURROW_ATTACH,
// SYS_LOOM_SETUP's ring).
//
// The record is released only by a CLAIM (read-and-clear) taken inside the drop
// that settles it, below. The clear is what makes a refund exactly-once: two
// paths racing to settle the same region cannot both win, so the counter can
// never be refunded twice -- the direction that would inflate a Proc's
// effective budget.
//
// AS-R9: there is deliberately no stand-alone claim, and no restore. The old
// sequence -- claim, drop a reference, restore the record if that drop was not
// the last -- held v->lock for each step and for none of the gaps, and an
// earlier version of this comment wrongly called its window benign. Between a
// nonfinal drop and the restore, another holder can make the final drop and
// free the descriptor; the restore then writes charge_as_id/charge_pages
// through a pointer whose last reference is gone. That is a use-after-free
// write, and if the storage is recycled into a live Burrow the charge is
// planted on an UNRELATED region -- a later claim then refunds pages the payer
// never bought for it, an UNDER-count, the direction that inflates a budget
// and breaks I-32. The converse loss is just as real: the racing final holder
// reads the momentarily-cleared record, claims nothing, and refunds nothing.
void burrow_charge_record(struct Burrow *v, const struct Proc *p, u32 pages);

// AS-R9: the settled drops -- a drop whose charge decision happens INSIDE the
// same v->lock interval that decides finality, which is what makes the two
// atomic with respect to each other. There is no window to lose: a drop that
// does not qualify leaves the record untouched (so the holder that does qualify
// still finds it), and a drop that does qualify takes the record with it under
// the lock (so it is settled exactly once). Neither form touches `v` after the
// reference it dropped is gone, so no caller needs a surviving reference.
//
// `payer` is the EXACT AddrSpace incarnation that paid; NULL means "settle
// nothing" and is how a caller whose policy predicate fails opts out. The
// returned refund is nonzero only on the drop that qualified, so a caller can
// refund unconditionally on a nonzero scalar. Refund OUTSIDE the leaf lock --
// these return a scalar precisely so the caller can.
//
// burrow_unref_settled*: handle drop. Qualifies iff this drop frees the region, or it is
// the last handle's and the payer has no mapping any more (payer_unmapped).
// burrow_release_mapping_settled_deferred: mapping drop, DEFERRED (D-3c F1,
// above) -- returns the now-dead Burrow without freeing it, for a caller
// holding as->lock to free after the unlock (or an image the cache should let go,
// with a handle reference: burrow_free_deferred takes both). Qualifies iff this drop
// frees the region OR it is the payer's last mapping and the region survives
// elsewhere (the payer's own detach must settle then, because the surviving
// foreign mapping cannot name the payer): shared out, or with no handle on it;
// shared_out is observed under that same lock, and being monotonic false->true
// a later observation can only ADD a reason to settle.
//
// burrow_unref_charged: the same drop for a caller that cannot hold the payer's space
// still. The drop that settles hands its record out (zero pages: nothing was
// owed), and the caller finds the space it names (proc_page_refund).
struct burrow_charge { u64 as_id; u32 pages; };
bool burrow_unref_charged(struct Burrow *v, struct burrow_charge *out);
// burrow_shared_charged: for the one who has just shared the region out. The payer's last
// unmap settles a region that is shared out by then; when it came first, and a handle held the
// region (payer_unmapped), the record comes out here, and the sharer does not pay until the
// guest is done.
void burrow_shared_charged(struct Burrow *v, struct burrow_charge *out);
bool burrow_unref_settled_in(struct Burrow *v, const struct AddrSpace *payer,
                             u32 *out_refund);
bool burrow_unref_settled(struct Burrow *v, const struct Proc *payer,
                          u32 *out_refund);
// `last`: no other mapping of `payer` names the region. What it paid comes back then,
// though another space maps the region yet, unless a handle holds it: that may be the
// payer's own (a Loom's registered buffer), whose drop settles when it frees the region.
// Of a region shared out the handle is not asked, so there a Loom of the payer's goes on
// holding what nobody counts (a known caveat of sub-kernel-loom). `whole`: no record names `payer`, which
// paid for the whole block all the same (VMA_FLAG_WHOLE); no handle is its own.
struct Burrow *burrow_release_mapping_settled_deferred(struct Burrow *v,
                                                       const struct AddrSpace *payer,
                                                       bool last, bool whole,
                                                       u32 *out_refund);

// Votes 118 + 119: the payer record of a PRIVATE FILE Burrow (ARCH 25.4
// REVENANT row, the private-page charge addendum) or of an ANON_SHARED one
// (the LINEAGE row's shared anonymous memory addendum). Every function takes
// g_payer_lock, a leaf: callable under as->lock or v->lock, never
// across a sleep.
//
// burrow_payer_set: give `v` (FILE or ANON_SHARED) its record and, for a non-NULL `as`, make it
// the payer (an empty record). Called once, before `v` is published; `as`
// must have a live owner. A NULL `as` leaves the record lapsed, so the first
// mint makes its faulter the payer.
void burrow_payer_set(struct Burrow *v, struct AddrSpace *as, bool exempt);
// burrow_mint_charge: charge up to `want` pages about to be minted into
// `v` to its payer, clamped to the payer's headroom. A lapsed record is first
// handed over to `faulter` (exempt: its I-32 verdict), which is charged the
// whole residency as well. The cap binds unless both the payer and the
// faulter are exempt. Returns the pages charged and added to the record, 0
// when even one is refused (nothing changes then). A caller charges a page
// right before it installs it, never across a sleep: a charge held across a
// read would refuse the payer's own concurrent allocations (round 34 F1).
u32  burrow_mint_charge(struct Burrow *v, struct AddrSpace *faulter, bool exempt,
                             u32 want);
// burrow_mint_headroom: how many of `want` such a charge could take now,
// charging nothing -- what sizes a read-ahead window before its read.
u32  burrow_mint_headroom(struct Burrow *v, struct AddrSpace *faulter, bool exempt,
                               u32 want);
// burrow_mint_refund: take back `pages` charged mints that did not end
// resident -- from the record and from whoever is the payer NOW (it paid the
// whole record); a lapsed record refunds nobody.
void burrow_mint_refund(struct Burrow *v, u32 pages);
// burrow_record_install: pagemap_install into `v`'s map with the nodes the
// path needs charged through the record, all of them or none (vote 121), on
// the same terms as a mint -- so the charge may hand a lapsed record over to
// `faulter` as a mint's can. Results as pagemap_install's. Every Burrow with a
// record: ANON_SHARED (vote 121) and a private FILE image (vote 124).
int  burrow_record_install(struct Burrow *v, struct AddrSpace *faulter, size_t slot,
                           struct page *pg, bool exempt, struct page **out_winner);
// burrow_payer_is: is `as` the payer of `v` right now?
bool burrow_payer_is(struct Burrow *v, const struct AddrSpace *as);
// burrow_payers_lapse: `as` is dying (its last owner drained it):
// unlink every record that names it. After this nothing points at `as`.
void burrow_payers_lapse(struct AddrSpace *as);
#ifdef KERNEL_TESTS
u32               burrow_payer_charge_pages_for_test(struct Burrow *v);
struct AddrSpace *burrow_payer_for_test(struct Burrow *v);
#endif

// =============================================================================
// P3-Db: high-level map / unmap into a Proc's address space.
// =============================================================================

// burrow_map: install a VMA backed by `v` into Proc `p`'s address space at
// user-VA range [vaddr, vaddr + length). Allocates a Vma via vma_alloc
// (which takes burrow_acquire_mapping; mapping_count++) and inserts it via
// vma_insert (which rejects overlap with existing VMAs).
//
// Does NOT install PTEs — the per-Proc TTBR0 tree starts empty (every L0
// entry invalid) and pages are populated on demand by the user-mode page-
// fault handler (P3-Dc).
//
// Returns:
//   0  on success.
//   -1 on any failure: invalid argument (zero-length, unaligned vaddr/
//      length, NULL inputs, W+X prot), VMA SLUB OOM, or VMA overlap with
//      existing entry. On failure, no VMA is installed and mapping_count
//      is unchanged.
//
// Constraints (validated by vma_alloc):
//   - p, v non-NULL.
//   - length > 0.
//   - vaddr and (vaddr + length) page-aligned.
//   - prot ∈ {0, R, RW, RX} (W+X rejected per ARCH §28 I-12).
//
// At v1.0 P3-Db, burrow_offset is implicitly 0 (the VMA covers the head of
// the BURROW). Phase 5+ extends with an explicit offset for shared VMOs.
//
// PRECONDITION (#713 / RW-1 C-F2): the caller MUST hold `p->as->lock` -- this
// is a `p->vmas` mutator (via vma_insert), and every vmas mutator + the
// demand-page reader serialize on as->lock for multi-thread-Proc SMP safety.
// Lock order: as->lock -> buddy zone->lock. (exec_setup is exempt -- single-
// threaded by construction.)
int burrow_map(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length, u32 prot);

// LINEAGE L-2: map into an explicit address space (see vma.h's *_in block for
// why exec needs a detached target). burrow_map is the wrapper; this is the
// body. `exempt` is the I-32 policy verdict for whoever the address space is
// being built for.
struct AddrSpace;
int burrow_map_in(struct AddrSpace *as, bool exempt, struct Burrow *v,
                  u64 vaddr, size_t length, u32 prot);

// DISTRO D-3b: burrow_map_fixed -- install `v` over [vaddr, vaddr+length) at the
// CALLER'S address rather than wherever a gap search lands it, replacing
// whatever is mapped there. The MAP_FIXED half of the phenotype mmap. B-1a'
// rebuilt the surgery as the range detach followed by an insert
// (vma_replace_range_in), so every shape the detach serves is served here --
// free space, a window inside one mapping, a span across several, a cut at
// either end -- and the replaced window's resident pages are released before
// the swap (the B-1a audit's F5 closed by construction). The PTE teardown is
// the detach's own, after its refusals are decided, so a refused call no longer
// costs the window a re-fault.
//
// Returns 0 or -T_E_* (vma.h: INVAL for the shape, ACCES for a CODE alias or a
// cut shared-in mapping, NOMEM for headroom or slab). `p` is also the payer whose
// eager charges under the window may be refunded. `*gone` (mandatory, written on every
// return path) is what was there: the caller hands it to burrow_gone_end AFTER dropping
// as->lock, because a 9P FILE Burrow's free may sleep (spoor_clunk) and a long range's
// pages are still in it. Caller holds as->lock, exactly as for burrow_map.
int burrow_map_fixed(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length,
                     u32 prot, u64 burrow_offset, struct vma_gone *gone);

// B-1a: burrow_protect -- the permission ceiling's one mutation (ARCH 6.5;
// SYS_BURROW_PROTECT). Move [vaddr, vaddr+length) to `prot` in {none, R, RW}
// under each mapping's ceiling, `seal` lowering the ceiling to `prot`. The D-3b
// rule in one locked step: every refusal is decided first
// (vma_reprotect_precheck_in, nothing mutated), then the range's leaf PTEs are
// uninstalled -- necessarily BEFORE the prot changes, since hardware resolves a
// PTE without taking as->lock and a writable PTE must not outlive the
// permission that justified it (cow.tla::BUGGY_PROTECT_KEEPS_PTE) -- then the
// VMAs are cut, changed in place and merged (vma_reprotect_range_in). A
// resident page costs one re-fault and nothing else: its slot and its charge
// stay (Linux keeps a PROT_NONE mapping's contents; SYS_BURROW_DECOMMIT is how
// pages are returned).
//
// Returns 0 or -T_E_* (the vma.h contract: INVAL / NOMEM / ACCES). The one
// failure after the uninstall -- no memory for a split piece -- leaves every
// prot unchanged and merely costs the range's resident pages a re-fault.
//
// Any user mapping the precheck admits, in any region: RELRO lives in the image,
// thread stacks in the burrow window.
//
// The caller of burrow_protect holds no lock. The change itself is one hold of as->lock,
// so a sibling sees all of the range at the old permission or all of it at the new one.
// The leaves of a long range go ahead of it in pieces (burrow_piece_pause); a touch puts
// one back at the old permission, and the hold takes what it finds. -T_E_IO: the thread
// is to die, and no permission changed. burrow_protect_in is that one hold, and its
// caller holds as->lock.
int burrow_protect(struct Proc *p, u64 vaddr, size_t length, u32 prot, bool seal);
#ifdef KERNEL_TESTS
int burrow_protect_in(struct AddrSpace *as, bool exempt,
                      u64 vaddr, size_t length, u32 prot, bool seal);
#endif // KERNEL_TESTS

// burrow_unmap: remove the VMA at user-VA range [vaddr, vaddr + length)
// from Proc `p`. Calls vma_remove_in + vma_free (which calls
// burrow_release_mapping; mapping_count--).
//
// At v1.0 P3-Db, the (vaddr, length) range must match an existing VMA
// EXACTLY — partial unmap (splitting a VMA into two halves with a hole)
// is post-v1.0.
//
// Returns:
//   0  on success.
//   -1 on no matching VMA (no VMA starts at `vaddr` with the requested
//      length).
//
// DOES tear down PTEs (RW-1 C-F6 doc-fold; the p6 hardening #2 / F1 fix):
// burrow_unmap calls mmu_uninstall_user_range over the VMA's range, clearing
// the leaf PTEs + broadcasting `tlbi vaae1is` BEFORE the backing pages are
// freed -- without it, stale PTEs/TLB entries would persist after detach (the
// suspected AEGIS-256/mallocng corruption class). Idempotent on never-faulted-
// in pages.
//
// PRECONDITION (#713 / RW-1 C-F2): the caller MUST hold `p->as->lock` (a
// `p->vmas` mutator; same discipline as burrow_map).
int burrow_unmap(struct Proc *p, u64 vaddr, size_t length);
#ifdef KERNEL_TESTS
// SYS_BURROW_DETACH's inner (kernel/syscall.c): the CHARGE-SETTLING unmap of an
// exact burrow-window range -- refunds the recorded payer iff this drop frees the
// pages. burrow_unmap above settles nothing. 0, or -1 when nothing matched.
s64 sys_burrow_detach_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw);
#endif // KERNEL_TESTS

// burrow_unmap against an address space the caller names, whose lock it holds.
int burrow_unmap_in(struct AddrSpace *as, u64 vaddr, size_t length);
// The same, leaving the Burrow's free and the mapping's claim in *dead, for the caller to
// finish after the unlock (vma.h): the only one for a mapping that has a claim. The space is
// named because the reaper found it under g_proc_table_lock, and an exec may have moved the
// Proc to another since.
int burrow_unmap_dead_in(struct AddrSpace *as, u64 vaddr, size_t length,
                         struct vma_dead *dead);

// =============================================================================
// Overcommit / I-32: lazy-anon decommit + resident-page accounting (ARCH §6.5).
// =============================================================================

// burrow_decommit: release the resident pages backing [vaddr, vaddr+length)
// WITHOUT removing any mapping — the madvise(MADV_DONTNEED) analog
// (SYS_BURROW_DECOMMIT). B-1a': the range may span SEVERAL mappings (a protect
// cuts a reservation into pieces, and Linux's madvise spans VMAs), and every
// refusal is decided BEFORE the first release: a hole, or any mapping in the
// range that is not a plain BURROW_TYPE_ANON_LAZY one (eager ANON, FILE,
// hardware, a shared-in or a guard) is refused with nothing changed. Then the
// range's leaf PTEs are cleared (+ broadcast TLBI BEFORE any page is freed to
// the buddy — the burrow_unmap / §"MMU user-PTE clear + TLBI" discipline) and
// each mapping's overlap is released: every resident slot's page freed (a COW
// put: the buddy gets it only from its last holder), the slot emptied, the
// nodes that emptied with it freed, and the I-32 page_count uncharged for the
// pages AND the nodes. The mappings + the reservation stay; a later touch
// re-faults a fresh zero page. Idempotent on never-faulted slots.
//
// The admission is one look under as->lock. The release then goes in pieces of
// SCHED_LOOP_STRIDE resident pages, and between two of them the lock is let go and the
// CPU offered (sched_loop_pause). So a sibling thread's fault waits for a piece, not for
// the range; and what a sibling maps into the range meanwhile is released like the rest
// if it is plain lazy memory, else left alone.
//
// Returns 0 on success (>= 0 pages released); -T_E_IO if the calling thread is to die
// (some pieces were released, some not); -T_E_INVAL on a bad range or a
// mapping that is not plain lazy anonymous memory (Linux's "advice not
// applicable to this mapping"); -T_E_NOMEM on a hole (B-1b: the errno reaches
// the phenotype madvise row; the native SYS_BURROW_DECOMMIT flattens to -1).
//
// The caller holds no lock. Each piece runs under as->lock, which excludes concurrent
// faulters (the single-address-space invariant of an ANON_LAZY Burrow), so a take is
// race-free; free_pages runs under as->lock (the established attach/unmap order), never
// under v->lock. Lock order as->lock -> v->lock for the per-slot take.
int burrow_decommit(struct Proc *p, u64 vaddr, size_t length);

// burrow_commit: the twin (SYS_BURROW_COMMIT; ARCH 6.5 "Commit", SHARED-MEMORY-ACCOUNTING
// 21). Every page of [vaddr, vaddr+length) that a write would have to fault for is there
// when it returns 0, with the map's nodes and the page tables, and a page that a fork
// shares has been copied: no touch of the range can be refused until the program changes
// it. What that takes is counted, paid for in one step (the space's budget, the account's
// limits, the pool) and in hand before the first page goes in.
//
// -T_E_NOMEM: one of the three has no room, or the machine no page. Nothing has changed,
// unless a sibling gave back memory of the range during the call: then what is in stays,
// zeroed, for the program may have written to it. -T_E_INVAL: a bad range, a hole, or a
// mapping that is not plain lazy memory the program may write. -T_E_IO: the calling thread
// is to die. The caller holds no lock. as->lock is held for a piece at a time, as in
// burrow_decommit, and the pages are fetched and zeroed with no lock held.
int burrow_commit(struct Proc *p, u64 vaddr, size_t length);

// burrow_dontneed: the phenotype's madvise(MADV_DONTNEED) (votes 117 + 119;
// VIVARIUM 6.21). burrow_decommit, except that a shared anonymous mapping in
// the range is admitted too, and only unmapped: its pages stay in the Burrow
// (another space may map them, I-7), its leaves are refunded if this space is
// not the payer, and the next touch reads what is there -- Linux's zap. Same
// errnos, same locks.
int burrow_dontneed(struct Proc *p, u64 vaddr, size_t length);

// The unmap of any page range (SYS_BURROW_DETACH and munmap in the burrow window). The
// leaves of a long range go ahead in pieces, which nobody sees; then one hold decides,
// and takes the whole range from its addresses (vma_unmap_in); then what it held is given
// back in pieces. So a refused call changes nothing, and a sibling thread finds the range
// mapped whole or not at all. When the call returns every page is free that nothing else
// holds, and paid for by nobody, whoever helped, unless the thread is to die: that one does
// not wait for a helper to end.
//
// The caller holds no lock and has checked that the range may go. Returns 0; the
// detach's refusal; -T_E_IO for a thread that is to die, with nothing unmapped.
int burrow_detach_range(struct Proc *p, u64 vaddr, u64 length);

// The three steps of that, for a caller with more to do in the hold (a MAP_FIXED, which
// is burrow_map_fixed in the middle). The first and the last are called with no lock held.
// The first answers 0 with as->lock held, for the hold that follows, or a refusal with it
// free. The last is owed whatever the middle one answered.
//
// The first also bounds what is leaving, for that is in no count of the space's
// (vma_count): an unmap of more than SCHED_LOOP_STRIDE pages or mappings starts when no
// other's is left, and helps those to their ends. Others may go on unmapping for as long
// as they like, and it waits for that, but not for a thread that is to die. So the mappings
// of a space number PROC_VMA_MAX, as many again while one long unmap gives back, and a
// piece for each shorter one. What they leave dead is a piece for each thread too: who
// releases it frees it before it takes more (struct vma_gone).
int  burrow_unmap_ahead(struct Proc *p, u64 vaddr, u64 length);
void burrow_gone_end(struct AddrSpace *as, struct vma_gone *gone);

// The wait alone, by helping, for a long unmap and for a fork, whose copy goes through the mappings
// that the list shows. Called with as->lock held. False with it held, when nothing is leaving
// and no other thread's copy runs; true with it free, for a thread that is to die.
bool burrow_leaving_finish(struct AddrSpace *as);

// Lets go of as->lock between two pieces of a long call, for a sibling's fault and for
// the CPU (sched_loop_pause), and takes it as one that changes the space does
// (addrspace_lock_change). The next starts at `at`. False: the lock is held again, and
// what is mapped may have changed. True: the thread is to die, and the lock is not held.
bool burrow_piece_pause(struct AddrSpace *as, u64 at);

// The per-mapping half of the above, for vma.c's range detach: release the
// resident slots of ONE plain ANON_LAZY mapping `v` over [lo, hi) (within it;
// PTEs already uninstalled by the caller), freeing + uncharging pages and the
// nodes they emptied. Caller holds as->lock. Returns the pages released.
struct Vma;
u32 burrow_release_lazy_range_in(struct AddrSpace *as, const struct Vma *v,
                                 u64 lo, u64 hi);
// The same, `most` pages of it at most. *stop is where it ended: `hi`, or where the next
// call goes on.
u32 burrow_release_lazy_some_in(struct AddrSpace *as, const struct Vma *v,
                                u64 lo, u64 hi, size_t most, u64 *stop);

#ifdef KERNEL_TESTS
// Called between two pieces of a long call, with no lock held and the address the next
// piece starts at, or 0 while an unmap gives back what it took. NULL takes it out.
void burrow_piece_pause_hook_for_test(void (*hook)(struct AddrSpace *as, u64 at));
#endif // KERNEL_TESTS

// Either side of the hold in which a file's image is marked (burrow_lose_name), and after the
// one in which a handle reference goes, before anything follows from it.
enum burrow_hold { BURROW_BEFORE_MARK, BURROW_AFTER_MARK, BURROW_AFTER_DROP };
#ifdef KERNEL_TESTS
// Called there for `v`, or for every Burrow with NULL. A NULL hook takes it out.
void burrow_hold_hook_for_test(const struct Burrow *v, void (*hook)(const struct Burrow *v, enum burrow_hold at));
#endif // KERNEL_TESTS

// burrow_lazy_resident_count: the number of resident (faulted-in, not-decommitted)
// pages in a lazy Burrow (ANON_LAZY, CODE or ANON_SHARED) — O(1) since B-1a' (the pagemap keeps
// the count). Read under v->lock (lock order as->lock -> v->lock; the caller
// holds as->lock). Returns 0 for a NULL / corrupted / other-type Burrow.
u32 burrow_lazy_resident_count(struct Burrow *v);
// burrow_lazy_footprint: resident pages PLUS the pagemap's node pages -- what a
// clone charges its address space for (the nodes are real pages the address
// space holds; they are uncharged again by the takes that empty them).
u32 burrow_lazy_footprint(struct Burrow *v);

// B-1a' audit F8: the Image cache's reclaim, on a FILE Burrow. The resident
// count (v->lock; 0 for any other type), and the strip: up to `want` resident
// pages taken out of the map, lowest slots first (the nodes they
// empty too), leaving the Burrow live, cached, and empty once every page has
// gone -- a later mapper pages it in again. The
// CALLER guarantees no mapping and no handle but the cache's can reach the map
// (image.c's {1,0} idleness proof under g_image_lock); FILE pages are never
// COW-shared, so they are its to free. They go on `leaving`, strung together by
// page->next, for the caller to free once it holds no lock that others need: a
// free wipes them. Returns how many, the nodes among them: `want`, or up to
// PAGEMAP_MAX_DEPTH more.
u32 burrow_image_resident_count(struct Burrow *v);
u32 burrow_image_strip(struct Burrow *v, u32 want, struct page **leaving);
#ifdef KERNEL_TESTS
// The cache lets go of an image that is in use, or just was: none of its pages is spare from here on.
void burrow_uncached_for_test(struct Burrow *v);
u32 burrow_image_pages_for_test(struct Burrow *v);      // what is resident, and the nodes over it
#endif

// #106: burrow_backing_pages — the number of physical pages an EAGER Burrow of
// `size` bytes actually OCCUPIES, i.e. the buddy's power-of-two rounding rather
// than the page-rounded request. THIS is the I-32 charge unit for every eager
// anon/code region; size / PAGE_SIZE understates it by up to 2x, which is
// exactly enough for a Proc to hold twice its page budget.
//
// Pairs both ways: a charge site computes it from the requested length before
// creating the Burrow (so an over-budget Proc never reaches the allocator), and
// the matching uncharge recomputes it from the VMA's length -- the same input,
// hence the same answer. Returns 0 for size 0 and for a size whose page
// round-up would wrap (the inputs on which burrow_create_anon /
// burrow_create_code refuse to produce a Burrow at all). Full rationale,
// including why the underlying waste is deliberate, at the definition.
size_t burrow_backing_pages(size_t size);

// What a holder of `v` keeps alive and pays for (docs/SHARED-MEMORY-ACCOUNTING.md section
// 16): the whole object, a DMA wrapper's being the DMA object's own. Nothing for a device
// window, and nothing for file pages, which the system cache account pays for.
struct retainee burrow_retainee(struct Burrow *v);

// =============================================================================
// Weft-2 / I-37: cross-Proc Burrow share (the per-flow dataplane ring).
// =============================================================================

// burrow_share_into: map the WHOLE of an existing ANON Burrow `v` into a
// SECOND Proc `dst`'s address space at `vaddr`, establishing the cross-Proc
// share the Weft capability dataplane (ARCH §28 I-37; docs/NET-THROUGHPUT.md
// §6) builds the per-flow guest<->netd ring on. The tree's FIRST path that
// makes one Burrow reachable from two Procs: the mapping_count ref taken here
// keeps `v` alive for `dst` independent of the other Proc's refs (the #847
// dual-refcount, now cross-Proc). NO Burrow handle crosses Procs -- `dst`
// holds only a mapping (grant-is-the-share; the capability is holding the
// namespace-gated flow fid, I-1/I-28).
//
// Length is the whole Burrow (v->size) -- a share is always whole-ring, so the
// caller passes no length (unlike burrow_map). ANON only (cross-Proc MMIO/DMA
// mapping is out of scope; I-5 analysis owed). prot is RW (W+X rejected by
// vma_alloc, I-12).
//
// Returns 0 on success; -T_E_NOMEM where there is no room (dst's budget for what
// others share in, its cap of VMAs, SLUB OOM); -1 on NULL inputs, a
// corrupted/non-ANON `v`, W+X prot or VMA overlap. On failure no mapping is
// installed and v's refcount is unchanged.
//
// PRECONDITIONS (see kernel/burrow.c for the cross-Proc #847 proof + lock
// order): the caller MUST hold `dst->as->lock` (a dst->vmas mutator, the same
// #713 / RW-1 C-F2 discipline as burrow_map) AND MUST guarantee `v` stays live
// across the call (a held ref, or a higher-level lock excluding a concurrent
// teardown to {h:0,m:0} -- the Weft-6 caller serializes the data-fid open
// against flow teardown).
int burrow_share_into(struct Proc *dst, struct Burrow *v, u64 vaddr, u32 prot);

// The memory of a waterhole: `size` bytes rounded up to whole pages, all of them
// allocated and zeroed here, at most WATERHOLE_PAGES_MAX. The pool is charged for
// them under `exempt`'s policy, and for the page map's own nodes (one page in 512);
// who is counted for holding them is the caller's to have decided. The caller owns
// the one handle reference. NULL, with nothing left allocated, for a size out of
// range, when the memory is not there, or when the calling thread is to die. It yields as
// it goes, so the caller holds no lock.
#define WATERHOLE_PAGES_MAX  32768u     // 128 MiB: what one process may hold (I-32)
struct Burrow *burrow_create_waterhole(size_t size, bool exempt);

// Maps [offset, offset + length) of waterhole `v` at `vaddr`, R or RW, without a leaf:
// burrow_fill puts them in. Counts the WHOLE object against p's shared-in limit,
// whatever part is mapped, because any part keeps the whole alive; the VMA carries
// VMA_FLAG_SHARED_IN, so its teardown gives that back, a fork is refused, and no
// protect, decommit or partial detach touches it.
//   -T_E_INVAL  not a waterhole, a range outside it, unaligned, or W without R
//   -T_E_ACCES  X
//   -T_E_NOMEM  the shared-in limit or p's page budget (whichever is smaller), the mapping
//               limit, the slab
// On a refusal nothing is mapped and nothing charged. Caller holds p->as->lock and a
// reference to v, and found [vaddr, vaddr + length) free under that lock.
int burrow_map_waterhole(struct Proc *p, struct Burrow *v, u64 vaddr,
                         size_t length, u32 prot, u64 offset);

// The `n` pages of `v` from byte `off` on (page-aligned, all inside it), and the MAIR index
// they are mapped with, for memory that is there from its birth: an eager block, a device's
// window, a DMA buffer, host memory, a waterhole, a sealed code region. The one place that
// knows, for a touch (arch/arm64/fault.c) and for burrow_fill. False for any other type, and
// for a page that is not there.
bool burrow_pages_there(struct Burrow *v, u64 off, paddr_t *pa, u32 n, u32 *mair);

// Every leaf of the mapping of all or a part of `v` just made at [vaddr, vaddr + length),
// SCHED_LOOP_STRIDE a hold. A call that hands out memory which is there owes its caller
// the page tables too (ARCH 6.5): had at the touch, they are refused at the touch, and
// that ends the program. `v` is as burrow_pages_there wants it. Called with p->as->lock
// held, in the hold that made the mapping, and with a reference to `v` of the caller's own;
// the lock is free after. The page tables are charged to p's space as any mapping's are.
//   -T_E_NOMEM  a page table is refused: the mapping has gone, and all that it cost
//   -T_E_IO     the thread is to die; the mapping stands, with the leaves so far, or, refused a
//               page table before that, some of it does
// A sibling may unmap or protect some of it between two holds. What is left of it then has its
// leaves, with the rights that are left, and the answer is as if that had come after the call.
int burrow_fill(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length);

// The same for lazy memory of the program's own, mapped RW with all of its pages there: a
// file's private copy. A fork between two holds shares those pages, so the leaves are had as
// burrow_commit has them, all paid for before the first goes in. Called without the lock, once
// the mapping is made and what it replaced has gone. The answers are burrow_fill's; what a
// refusal takes out gives its pages back too.
int burrow_fill_private(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length);

// For a mapping that the kernel takes out by itself, whatever becomes of the thread: the
// mapping of `v` that is exactly [vaddr, vaddr + length), and nothing else that a sibling has
// put there. Its leaves go SCHED_LOOP_STRIDE a hold; a touch in between puts one back, and
// nobody finds the mapping gone before all of it is. Called with no lock held. No fork copies
// the space meanwhile: the caller holds copies off, or `v` is lent memory that it holds a
// reference to, and a space that maps such is not copied.
//
// burrow_unmap_made: false when it is not there. The other takes only the leaves, all but the
// last piece, for a caller with a hold of its own to follow; it compares `v` and does not
// follow it, and leaves a space alone that a death path walks.
bool burrow_unmap_made(struct Proc *p, struct Burrow *v, u64 vaddr, size_t length);
void burrow_made_leaves_ahead(struct AddrSpace *as, const struct Burrow *v, u64 vaddr, size_t length);

// The direct-map address of page `slot` of waterhole `v`, which the caller holds a
// reference to; NULL past its end. Good for as long as the reference: a waterhole's
// pages never leave it.
void *burrow_waterhole_kva(struct Burrow *v, size_t slot);

// The futex key of the word at user address `va` of mapping `vma`. True with the
// memory's futex_id and the word's offset in it when spaces share that memory: they
// may map it at different addresses and still mean one word. False when the space
// and the address are the key: private and copied pages, and a Weft ring, whose
// Burrow becomes shared only after it is in use. Caller holds the space's lock.
bool burrow_futex_key(const struct Vma *vma, u64 va, u64 *id, u64 *offset);

// Diagnostic accessors. Safe to call on a non-NULL, non-freed BURROW.
// Behavior on a freed BURROW is UB (the magic check would catch a
// straight post-free deref, but a coincidental magic re-use after
// SLUB recycle is theoretically possible).
//
// #130-R2 F3/F4: the two counts are SNAPSHOTS. They do not take v->lock (a
// caller may hold it), so an ACQUIRE load is all they promise: the value was
// true at some instant. "Did this drop free the pages?" is answered by
// burrow_unref_freed / burrow_release_mapping_freed,
// which decide it under the lock and REPORT it -- never by reading these first.
// Branching a lifecycle decision on a snapshot is legitimate ONLY with an
// external lock that makes it stable AND a ref-discipline argument for why no
// untracked party can bump it. Two of them are no snapshot of both: burrow_idle.
size_t burrow_get_size(const struct Burrow *v);
int    burrow_handle_count(const struct Burrow *v);
int    burrow_mapping_count(const struct Burrow *v);
// handle_count + mapping_count read ATOMICALLY under v->lock (a coherent
// snapshot, not two separately-ACQUIRE'd loads). Non-const: it locks.
int    burrow_total_refs(struct Burrow *v);

#ifdef KERNEL_TESTS
// Cumulative diagnostic counters. Tests use these to verify lifecycle
// transitions:
//   - burrow_total_created increments on every successful burrow_create_anon.
//   - burrow_total_destroyed increments on every actual page-free.
//   - At any state, (created - destroyed) == live BURROW count.
u64 burrow_total_created(void);
u64 burrow_total_destroyed(void);

// REVENANT R-1 test hooks — exercise the FILE-Burrow lifecycle (the
// resident-page free) in isolation, before the R-2 fault arm exists to
// populate slots. Returns the FILE Burrow's page_count; extincts on a
// non-FILE Burrow.
size_t burrow_file_page_count_for_test(const struct Burrow *v);
// Install a freshly alloc_pages(0, KP_ZERO) page into the pagemap at idx, so the
// burrow_free_internal FILE arm has a resident page to free. Extincts on a
// non-FILE Burrow, out-of-range idx, an already-resident slot, or page OOM.
void   burrow_file_install_page_for_test(struct Burrow *v, size_t idx);
// REVENANT R-2: the page resident in the pagemap at idx (NULL if not faulted in or
// out of range) -- lets the demand-page tests verify the PTE target + content.
struct page *burrow_file_slot_for_test(const struct Burrow *v, size_t idx);
// Overcommit: the page resident in an ANON_LAZY Burrow's pagemap at idx (NULL if
// not faulted in / decommitted / out of range) -- lets the lazy-fault tests verify
// the demand-zero install + the decommit release. Extincts on a Burrow that is
// not ANON_LAZY, CODE or ANON_SHARED.
struct page *burrow_lazy_slot_for_test(const struct Burrow *v, size_t idx);
#endif

#endif // THYLACINE_VMO_H

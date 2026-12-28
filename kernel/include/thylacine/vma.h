// Per-Proc Virtual Memory Area — P3-Da.
//
// A VMA describes a contiguous range of user virtual addresses
// `[vaddr_start, vaddr_end)` with associated permissions and a backing
// BURROW. The sorted-list of VMAs anchored at `struct Proc.vmas` is
// per-Proc state; it forms the "address space description" against
// which page faults are dispatched (P3-Dc adds the dispatcher
// integration).
//
// At v1.0 P3-Da the data structure is a simple sorted doubly-linked
// list: O(N) insert / lookup. RB-tree (or interval-tree) layered on
// top is a Phase 5+ optimization once N grows past ~32 entries per
// Proc — which won't happen at v1.0 (early userspace has a handful of
// segments + a stack).
//
// Per ARCHITECTURE.md §16 (process address space).

#ifndef THYLACINE_VMA_H
#define THYLACINE_VMA_H

#include <thylacine/rendez.h>
#include <thylacine/types.h>

struct Proc;
struct Burrow;
struct retain_hold;
struct AddrSpace;   // LINEAGE L-1/L-2: the *_in forms address by address space
struct Thread;

// VMA permission bits. Map to PTE_KERN_TEXT/RO/RW + user-bit at PTE
// installation time (P3-Db). At v1.0 P3-Da these are policy markers
// stored in the VMA; the page-fault handler consults them when
// installing PTEs.
#define VMA_PROT_READ   (1u << 0)
#define VMA_PROT_WRITE  (1u << 1)
#define VMA_PROT_EXEC   (1u << 2)

#define VMA_PROT_RW   (VMA_PROT_READ | VMA_PROT_WRITE)
#define VMA_PROT_RX   (VMA_PROT_READ | VMA_PROT_EXEC)

// VMA_FLAG_SHARED_IN (G-2; TAPESTRY.md §18.12 R2-F3): this VMA was installed by
// burrow_share_into — the backing Burrow is ANOTHER Proc's memory (a netd flow
// ring or a tapestryd weave) mapped cross-Proc into this one. Set by
// burrow_share_into after vma_insert (under the same as->lock hold); read at
// the two flagged-VMA teardown sites (burrow_unmap + vma_drain) to uncharge the
// per-client shared-mapping budget (Proc.shared_map_pages) exactly once per
// charge. The budget invariant: shared_map_pages == Σ vma_shared_in_pages.
// burrow_map_waterhole sets it too, on every mapping of a waterhole, the maker's
// own included: no process is the sharer.
#define VMA_FLAG_SHARED_IN  (1u << 0)

// VMA_FLAG_COW (LINEAGE L-4b; docs/LINEAGE.md section 5.4): this VMA's
// BURROW_TYPE_ANON_LAZY backing may hold pages that a SECOND address space's
// clone Burrow also points at, so a write must go through the copy-on-write
// break rather than straight to the page. Set by addrspace_clone on BOTH the
// parent's VMA and the child's at fork, never cleared.
//
// Never cleared, deliberately. The flag says "this mapping participates in
// COW", and the per-PAGE cow_share count is what actually decides each break --
// so a VMA whose pages have all been taken in place costs one extra fault per
// page and nothing else, while clearing it would need a scan proving no page in
// the range is still shared. The page count is the truth; this is the routing.
//
// It is the PTE, not the VMA, that is made read-only: vma->prot keeps
// VMA_PROT_WRITE so a write fault passes demand_page_locked's step-2 permission
// check and reaches the break. A VMA that dropped WRITE would turn every COW
// write into a segfault.
#define VMA_FLAG_COW        (1u << 1)

// AS-2: kernel-owned private Loom SQ/CQ mapping. Never a userspace map flag.
// COW fork omits it; protect/range splits retain it. Only the private ring
// setup path may stamp it, never registration of an ordinary user I/O buffer.
#define VMA_FLAG_PRIVATE_RING (1u << 2)

// VMA_FLAG_WHOLE (I-32): this VMA maps an eager block whose pages the space paid for,
// all of them, though no record on the Burrow names it: a fork's child, which shares the
// block its parent's record names, and an executable's segment. A cut copies it, a
// clone sets it anew, and the range detach gives the block's pages back with the space's
// last mapping of it, whoever holds the block by a handle: such a mapping can never be
// written, and a ring registers only what can, so the handle is not this space's.
#define VMA_FLAG_WHOLE   (1u << 3)

// The permission CEILING (B-1a; ARCH 6.5 "The permission ceiling"; I-12): bits
// 8..10 of `flags` hold the VMA_PROT_* set this mapping may never be raised past.
// Fixed by the mint and lowered only by PROTECT_SEAL; nothing raises it.
//
// vma_alloc sets it to the MINT prot, which is the safe default and not merely
// the lazy one: the vDSO clock page is a kernel-owned eager anon Burrow mapped
// read-only into every address space (exec_map_vdso), and a default of RW would
// let any Proc raise that mapping and write the kernel's clock. The reserve-style
// mints -- SYS_BURROW_RESERVE, SYS_BURROW_ATTACH_LAZY, the phenotype anon arms --
// raise it to RW explicitly, because their mapping may start at none or R and
// commit later. A guard's ceiling is none. A split piece carries its parent's; a
// fork's child VMA carries the parent's (clone_one_vma), which is also what keeps
// the eager-anon SHARE arm sound: an eager mapping is shared across a fork only
// when its CEILING excludes WRITE, since the current prot can be raised back.
//
// Lives in `flags` so struct Vma stays 64 bytes. The low bits below it are the
// mapping's STATE (VMA_FLAG_STATE_MASK).
#define VMA_FLAG_MAX_SHIFT  8
#define VMA_FLAG_MAX_MASK   (7u << VMA_FLAG_MAX_SHIFT)
#define VMA_FLAG_STATE_MASK (VMA_FLAG_SHARED_IN | VMA_FLAG_COW | VMA_FLAG_PRIVATE_RING | \
                             VMA_FLAG_WHOLE)

// VMA_MAGIC at offset 0 — SLUB freelist clobber defense (mirrors
// struct Proc / struct Thread / struct Burrow / struct Handle pattern).
#define VMA_MAGIC 0x564D413043ADEFADULL    // 'VMA0' || 0xCADE'FADE

struct Vma {
    u64 magic;            // VMA_MAGIC
    u64 vaddr_start;      // inclusive, page-aligned
    u64 vaddr_end;        // exclusive, page-aligned
    u32 prot;             // VMA_PROT_* bitmask
    u32 flags;            // VMA_FLAG_* bitmask (was the alignment pad; 0 for
                          //   every pre-G-2 VMA — vma_alloc KP_ZEROs it)
    struct Burrow *burrow;      // backing object (refcounted)
    u64 burrow_offset;       // byte offset into BURROW

    // Sorted doubly-linked list. Sorted by vaddr_start ascending.
    // Anchored at struct Proc.vmas.
    struct Vma *next;
    struct Vma *prev;
};

_Static_assert(sizeof(struct Vma) == 64,
               "struct Vma size pinned at 64 bytes (8 u64 = 64). Adding a "
               "field grows the SLUB cache; update this assert deliberately.");
_Static_assert(__builtin_offsetof(struct Vma, magic) == 0,
               "magic must be at offset 0 for SLUB freelist clobber defense");

// What a space has in one Burrow that it may have to pay for: an eager block
// (BURROW_TYPE_ANON), or a Burrow with a payer record (Burrow.payer_record: a private
// image, shared anonymous memory). The pieces that a detach or a protect cut from one
// mapping have one stake between them, and nothing maps such a Burrow into a space twice,
// but as somebody's share, which cannot be cut. So these are answered in one step, however
// many pieces there are:
//   - whether a mapping that goes is the space's last of a block, which gives back what
//     the space paid for it (I-32);
//   - whether a clone is at the first piece of it, for which the child pays;
//   - what the space has paid for single leaves, which a hand-over gives back (votes 117
//     to 119; ARCH 25.4). A fault makes that one, with interrupts masked.
// Under as->lock, as the list is.
struct Stake {
    struct Stake *twin;     // the child's, while addrspace_clone makes it; else NULL
    u32           pieces;   // the mappings that have this stake
    u32           leaves;   // the leaves installed that the space was charged for, one each
    bool          pays;     // the space is the record's payer: its mints were charged, and
                            // its leaves are not. Never taken back while the space lives.
};

// The descriptor of such a mapping, and of one with a claim (retain.h), which can keep
// memory alive that its space's page count does not pay for: a shared-in object or the
// Proc's own DMA buffer. vma_alloc chooses the descriptor by the Burrow, whose type, record
// and futex_id are fixed before anything can map it, and whose claim is taken before the
// mapping that has it is made; an ordinary mapping keeps to one cache line.
struct StakeVma {
    struct Vma          v;
    struct Stake       *stake;      // NULL for a kind that has none
    struct retain_hold *hold;       // shared by the pieces of one mapping; NULL for no claim
};

// The descriptor of a mapping whose Burrow names its futexes (Burrow.futex_id): the
// same (a waterhole's stake is NULL), with a second pair of links, which join a space's
// few such mappings so that a futex call searches those and not the whole space. The links
// are part of the descriptor because a mapping can be cut in two where nothing may fail.
struct KeyedVma {
    struct StakeVma  s;
    struct KeyedVma *knext;
    struct KeyedVma *kprev;
};

// What removing mappings leaves to be done once as->lock is dropped: the Burrows that lost
// their last one, whose free may sleep, and the claims that ended with them. A removal adds
// to it; whoever began it empty calls vma_dead_finish.
struct vma_dead {
    struct Burrow      *burrows;    // by deferred_free_next
    struct retain_hold *owed;
};
// No lock held. The pages go before the account that paid for them stops.
void vma_dead_finish(struct vma_dead *dead);

// What `v` was counted for against its space's shared-in limit, and so what its
// teardown gives back: 0 unless VMA_FLAG_SHARED_IN. The mapping's length, but a
// waterhole whole, whatever part of it is mapped.
u32 vma_shared_in_pages(const struct Vma *v);

static inline u32 vma_prot_max(const struct Vma *v) {
    return (v->flags & VMA_FLAG_MAX_MASK) >> VMA_FLAG_MAX_SHIFT;
}
static inline void vma_set_prot_max(struct Vma *v, u32 prot) {
    v->flags = (v->flags & ~VMA_FLAG_MAX_MASK) |
               ((prot & 7u) << VMA_FLAG_MAX_SHIFT);
}

// Bring up the VMA subsystem (allocate the SLUB cache). Must run after
// slub_init; before any vma_alloc.
void vma_init(void);

// Whether vma_alloc's arguments are ones it can take, so that a NULL from it after a
// yes is the slab's refusal and no fault of the caller's.
struct Burrow;
bool vma_args_ok(u64 vaddr_start, u64 vaddr_end, u32 prot,
                 const struct Burrow *burrow, u64 burrow_offset);

#ifdef KERNEL_TESTS
void vma_refuse_alloc_for_test(bool on);
#endif

// Allocate a fresh Vma descriptor. Initializes magic + the passed
// fields; next/prev set to NULL (caller's responsibility to insert
// into the per-Proc list via vma_insert). Refcounts the BURROW via
// burrow_acquire_mapping (mapping_count++). Returns NULL on OOM or any
// constraint violation.
//
// Constraints:
//   - vaddr_start < vaddr_end.
//   - both page-aligned (4 KiB).
//   - burrow non-NULL.
//   - prot ∈ {0, R, RW, RX} (at v1.0 we reject W+X to mirror the W^X
//     invariant; runtime enforcement happens at PTE installation).
//
// Returns NULL on any constraint violation (without partial allocation).
struct Vma *vma_alloc(u64 vaddr_start, u64 vaddr_end, u32 prot,
                     struct Burrow *burrow, u64 burrow_offset);

// Allocate a guard VMA — a reserved address range with NO backing
// BURROW and prot == 0. It exists purely to occupy address space:
//   - vma_insert's overlap rejection keeps any future mapping out of
//     the range, so a stack/heap guard region stays reliably unmapped.
//   - userland_demand_page rejects every fault into it: the prot == 0
//     permission check fails for read, write, AND instruction faults
//     alike, returning before the (NULL) BURROW is ever dereferenced.
// Used for the unmapped guard page directly below the user stack
// (exec.c) so an overflow faults instead of corrupting a lower VMA.
//
// A guard VMA owns no BURROW, so it does not participate in the BURROW
// dual-refcount lifecycle (no burrow_acquire_mapping); vma_free is
// NULL-burrow-safe and mirrors this.
//
// Constraints: vaddr_start < vaddr_end, both page-aligned (4 KiB).
// Returns NULL on OOM or constraint violation. The caller inserts via
// vma_insert and, on overlap rejection, frees the VMA via vma_free.
struct Vma *vma_alloc_guard(u64 vaddr_start, u64 vaddr_end);

// Free a Vma descriptor. Releases the BURROW ref. Caller MUST have
// removed it from any per-Proc list (extincts otherwise — magic check
// + next/prev != NULL detection).
void vma_free(struct Vma *v);

// D-3c F1: vma_free that DEFERS the Burrow free. Frees the Vma struct and drops
// the mapping ref, but leaves the Burrow's own free in *dead instead of doing it
// inline -- so a caller holding as->lock can do it AFTER the unlock (the FILE
// arm's spoor_clunk may sleep) -- and the mapping's claim beside it. Answers whether
// this mapping was the Burrow's last reference. A mapping with a claim of its own is
// freed only by this.
bool vma_free_deferred(struct Vma *v, struct vma_dead *dead);


#ifdef KERNEL_TESTS
// Insert `v` into Proc `p`'s sorted VMA list. Rejects overlap with
// any existing VMA in the list. Returns 0 on success, -1 on overlap
// (caller must vma_free the rejected VMA themselves; this function
// doesn't free).
//
// At v1.0 P3-Da this is the single-thread-Proc serialization point.
// Phase 5+ multi-thread Procs need a per-Proc lock around the list;
// documented as a trip-hazard when added.
int vma_insert(struct Proc *p, struct Vma *v);
#endif // KERNEL_TESTS

// Look up the VMA covering `vaddr`. Returns the matching Vma * or
// NULL. O(N) at v1.0 (sorted list walk; Phase 5+ RB-tree is O(log N)).
//
// `vaddr` need not be page-aligned; the lookup uses
// `vaddr_start <= vaddr < vaddr_end` as the membership predicate.
struct Vma *vma_lookup(struct Proc *p, u64 vaddr);

// P6-pouch-mem: first-fit free-range finder for SYS_BURROW_ATTACH.
// Scans Proc `p`'s sorted VMA list for the lowest free gap of at least
// `length` bytes within [window_start, window_end). On success writes
// the gap's base VA to *out_vaddr and returns 0; returns -1 if no gap
// of that size fits (or on a constraint violation).
//
// `length` must be > 0 and page-aligned; `window_start <= window_end`,
// both page-aligned. The returned range [*out_vaddr, *out_vaddr+length)
// overlaps no existing VMA — vma_insert's overlap rejection is the
// backstop, but a correct find never trips it.
//
// Caller must hold the serializing lock (AddrSpace.lock) across the
// find AND the subsequent vma_insert — the same single-mutator
// discipline vma_insert / vma_remove_in already assume.
int vma_find_gap(struct Proc *p, u64 length,
                 u64 window_start, u64 window_end, u64 *out_vaddr);

// B-1a: the ALIGNED first-fit (SYS_BURROW_RESERVE's align_log2; Fuchsia's
// ZX_VM_ALIGN_*). `align` is a power of two >= PAGE_SIZE, or 0 for page
// alignment; the candidate base is rounded up to it after every VMA it jumps.
// Same contract and lock discipline as vma_find_gap, which is this with 0.
int vma_find_gap_aligned(struct Proc *p, u64 length, u64 align,
                         u64 window_start, u64 window_end, u64 *out_vaddr);

// ARCH 6.5 "Adjacent anonymous mappings merge" (operator vote 2026-10-18; the
// FreeBSD vm_object_coalesce shape over the Burrow). Serve a fresh lazy
// anonymous reservation of the free range [vaddr, vaddr + length) at `prot` by
// extending a neighbouring mapping over it, instead of minting a Burrow and a
// VMA: the predecessor that ends at `vaddr` grows forward, its Burrow growing
// if it ends short; failing that, the successor that starts at the range's end
// grows backward, only into offsets its Burrow already has below it. A
// neighbour qualifies when it is a plain lazy anonymous mapping at `prot` with
// the RW ceiling and no state bits, wholly inside [win_lo, win_hi). A
// reservation that refills the hole between two pieces of one Burrow joins
// them into one mapping. The range's slots are checked empty
// (burrow_lazy_extend). No VMA is charged, and a join gives one back. Caller
// holds as->lock and found the range free under it. Returns 0 when the range
// is mapped, or -1 with nothing changed (no neighbour qualifies, or its
// Burrow's growth was refused) -- the caller then mints as before.
int vma_extend_anon_in(struct AddrSpace *as, bool exempt, u64 vaddr, u64 length,
                       u32 prot, u64 win_lo, u64 win_hi);

#ifdef KERNEL_TESTS
// Walk every VMA in Proc `p`'s list and free it. Used at proc_free
// to release all VMAs (and decrement their VMOs' mapping counts).
// Caller (proc_free) calls this BEFORE handle_table_free — handle
// closure of BURROW handles independently decrements burrow->handle_count.
void vma_drain(struct Proc *p);
#endif // KERNEL_TESTS

// B-1a' (ARCH 6.5 "Range detach"): remove [vaddr, vaddr+length) from the
// address space, whatever it cuts -- the Linux munmap shape, and the primitive
// both detach syscalls and the MAP_FIXED replace are built from. A mapping
// wholly inside the range goes; one the range cuts at an end is trimmed in
// place; one the range lies strictly inside is cut into a head (the original
// struct, shrunk) and a tail piece -- the ONE allocation, carrying its parent's
// prot, flags (ceiling and COW routing) and byte identity: for every VA a piece
// still covers, `burrow_offset + (va - vaddr_start)` is unchanged. Holes are
// fine; a range that maps nothing answers 0.
//
// THE RELEASE PRECEDES THE GEOMETRY CHANGE (specs/capacity.tla, Detach). A
// plain ANON_LAZY mapping's overlap has its resident slots released -- pages
// freed (COW-aware), nodes reclaimed, page_count uncharged for both -- BEFORE
// the mapping shrinks or goes, because the only refund paths walk mappings and
// the Burrow's own free is Proc-agnostic: a slot that stopped being mapped while
// still resident would be charged for the rest of the address space's life
// (NoOrphan; the B-1a audit's F5, and the piece-detach bug before it). An EAGER
// anon region's pages are one block and go with its LAST mapping: a whole
// mapping that goes settles the region's charge record inside its own drop
// (AS-R9), matched against `as`: it claims and refunds iff that drop freed the
// pages or no other mapping of `as` names them and the region survives only in
// another space, and otherwise leaves the record for the drop that does end it
// (#130/#131). A space that paid without a record (VMA_FLAG_WHOLE) is refunded by the
// same rule. A trimmed eager mapping refunds nothing -- its pages are still
// allocated. A SHARED_IN mapping that goes whole uncharges the shared-in budget
// for its span; a guard goes with no accounting at all; a DMA / MMIO / HOSTMEM
// window's pages are the device object's.
//
// ALL OR NOTHING. Phase 1 decides every refusal before the first mutation;
// phase 2 uninstalls the range's leaf PTEs (hardware resolves a PTE without the
// lock, so a PTE must be gone before the page or the mapping that justified
// it); phase 3 releases and re-shapes. Refused, as -T_E_*:
//   INVAL  unaligned / zero length / wrap / above USER_VA_TOP
//   ACCES  a CODE alias anywhere in the range (the I-42 pair is one charge and
//          two aliases; the JIT syscalls own its lifetime), or a SHARED_IN
//          mapping the range CUTS (its exact span is what the sharer's teardown
//          matches; whole is fine)
//   NOMEM  no I-32 headroom for the tail piece plus the `extra_vmas` the caller
//          will insert itself (vma_replace_range_in reserves one), or no slab
//          for the piece
// `payer` opts in to refunding eager charges (each record is matched against
// `as`, the space refunded); NULL settles none (an eager region freed then
// stays charged -- the safe direction). What the removal leaves to do is added to
// `*dead` (mandatory), for the caller to finish AFTER the unlock (a FILE Burrow's
// free may sleep).
//
// CALLER MUST HOLD as->lock. The whole release is in that hold, so this form is for a
// range the caller knows to be short; a program's own range goes through vma_unmap_in.
int vma_detach_range_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                        u64 vaddr, u64 length, u32 extra_vmas,
                        struct vma_dead *dead);

// What an unmap took from its addresses and has still to give back. It lives with the
// call, which does not return before burrow_gone_end has emptied it. Any call may release a
// piece of `leaving`, and frees what died of that piece itself, so what no lock holder counts
// is a piece for each thread. The unmap's own call waits for them: freed after its return,
// that memory could have its program refused at a limit for what it has given back.
struct vma_gone {
    struct vma_dead  dead;      // of the mappings that went in the unmap's hold: the call's own
    struct Vma      *leaving;   // mappings in no list of the space, linked by `next`
    struct vma_gone *next;      // AddrSpace.leaving
    struct vma_help *helps;     // the other calls that are freeing a piece; under as->lock
    struct Rendez    unhelped;  // the call, until there is none
    u64              tables;    // from here to tables_end empty tables are still linked
    u64              tables_end;
    bool             settles;   // the detach had a payer
    bool             linked;    // in AddrSpace.leaving: set by the unmap, cleared by the call
};

// The same detach for a range of any length: one hold decides, takes the range from its
// addresses and re-shapes, all as above, but releases SCHED_LOOP_STRIDE pages at most. A
// mapping past that leaves the list as it is, with its pages, its charge and its hold on
// the Burrow; a mapping the range cuts leaves in part, as a mapping of its own. The hold is
// as long as the range has mappings, but one walk over them decides, and where the space
// has no other record of any (vma_in_list_alone) the rest leave in one step. So
// NoOrphan holds with `leaving` counted among the mappings (capacity.tla, Unmap and
// ReleaseLeft), and two calls have to know of it:
//   - the anonymous merge, which would map the slots of a page that is leaving, extends no
//     Burrow that has more mappings than the list shows (burrow_lazy_extend);
//   - a fork's copy stands on a list that does not change, so nothing leaves while it runs
//     (burrow_leaving_finish).
// With no struct for a part, that part is released in the hold. A device window never
// leaves: its claim is free when the unmap returns. Its leaves go in the hold, those that
// burrow_unmap_ahead has left of them, and past GONE_TABLES the tables they empty after it.
#define GONE_TABLES 64u
//
// *out is written on every path. Caller holds as->lock, then calls burrow_gone_end.
int vma_unmap_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                 u64 vaddr, u64 length, struct vma_gone *out);

// Releases SCHED_LOOP_STRIDE pages of what is leaving, a mapping with none counting for
// one. Any call may, under as->lock, and what is dead then is added to its own *dead. A
// Burrow and the claim of the mapping that let it go are so in one hand, which frees the
// first before it settles the second.
void vma_leaving_piece_in(struct AddrSpace *as, struct vma_gone *gone, struct vma_dead *dead);

// Another call's piece, on that call's stack, from the hold that released it until it is
// free. Both under as->lock. A call that is to die does not wait: it lets its helpers go
// (vma_help_forget_in), and then `of` is NULL.
struct vma_help {
    struct vma_gone  *of;
    struct vma_help  *next;
    struct vma_help **at;       // what points here
};
void vma_help_begin_in(struct vma_gone *gone, struct vma_help *help);
void vma_help_end_in(struct vma_help *help);
void vma_help_forget_in(struct vma_gone *gone);

// DISTRO D-3b / B-1a': place a mapping at a CHOSEN address over whatever is
// there. The MAP_FIXED primitive: musl's map_library reserves a whole-span
// mapping and overlays each PT_LOAD onto it (dynlink.c:842 / :851). As built at
// B-1a' it is the range detach followed by an insert, so every shape the detach
// serves -- free space, wholly inside one mapping, spanning several, cutting
// one at either end -- is served here, and the replaced window's resident pages
// are released BEFORE the swap, which closes the orphan-slot over-charge by
// construction (capacity.tla, Replace; the B-1a audit's F5). The new mapping is
// allocated first, so a slab shortfall changes nothing; the insert after the
// detach cannot fail (the range was just vacated and the detach reserved the
// headroom).
//
// Returns 0 or the detach's -T_E_* (a NULL `nb` is INVAL; W+X and W-without-R
// are refused by vma_alloc as NOMEM, so I-12 needs no separate gate here).
// `*dead` (mandatory) is added to, for vma_dead_finish AFTER the unlock. CALLER
// MUST HOLD as->lock. The whole release is in that hold, so this form is for a range
// known to be short; burrow_map_fixed goes through the next.
int vma_replace_range_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                         u64 vaddr, u64 length,
                         struct Burrow *nb, u32 prot, u64 nb_offset,
                         struct vma_dead *dead);

// The same over a range of any length (vma_unmap_in): what was there may be leaving still
// when the new mapping stands.
int vma_replace_gone_in(struct AddrSpace *as, bool exempt, struct Proc *payer,
                        u64 vaddr, u64 length,
                        struct Burrow *nb, u32 prot, u64 nb_offset,
                        struct vma_gone *out);

// LINEAGE L-2: the same four operations, addressed by AddrSpace instead of by
// Proc. The Proc-taking forms above are thin wrappers over these -- they resolve
// p->as and, where a cap is involved, ask proc_resource_exempt for the policy
// verdict. Nothing else changes; the ~90 existing call sites keep their
// signatures, and only the exec load path uses these.
//
// The distinction is not cosmetic: exec must build a COMPLETE address space
// before it commits to it, so the target is DETACHED -- no Proc points at it
// yet, so there is no p->as to route through, and charging the caller's current
// (outgoing) address space would inflate a counter that is about to be freed
// while leaving the new one reading zero for the rest of the Proc's life.
//
// `exempt` is the I-32 policy verdict for whoever the address space is being
// built FOR. Passing it in rather than a Proc keeps this layer free of identity.
int         vma_insert_in(struct AddrSpace *as, bool exempt, struct Vma *v);
// vma_insert_in for a caller that knows where v goes: right after prev, a
// mapping in as's list (NULL: at the head). O(1); -1 when v does not fit there,
// as for an overlap. The fork builds the child in ascending order through it.
int         vma_insert_after_in(struct AddrSpace *as, bool exempt, struct Vma *v,
                                struct Vma *prev);
void        vma_remove_in(struct AddrSpace *as, struct Vma *v);

// The mapping of `b` that starts at vaddr, just made in this hold of as->lock, keeps `h`, the
// caller's claim on b (NULL: b costs nothing), taken before the mapping was made. What is
// left of the claim when the mapping is removed is in the removal's vma_dead.
void        vma_retain_in(struct AddrSpace *as, u64 vaddr, const struct Burrow *b,
                          struct retain_hold *h);
#ifdef KERNEL_TESTS
// Every list node an insert's walk visits (vma_insert_in; the cursor form walks
// none), counted only on the owner thread, so no other Proc's insert moves it.
extern u64            g_vma_insert_steps_for_test;
extern struct Thread *g_vma_insert_steps_owner_for_test;
// The same owner's steps in vma_lookup_in and vma_keyed_at_in.
extern u64            g_vma_lookup_steps_for_test;
// True iff v sits in as's list, by its links and the head -- for a Vma in as's
// list or in none; one interior to another space's list reads linked.
// vma_remove_in extincts on a Vma for which this is false. Caller holds as->lock.
bool        vma_linked_in(const struct AddrSpace *as, const struct Vma *v);
#endif // KERNEL_TESTS
struct Vma *vma_lookup_in(struct AddrSpace *as, u64 vaddr);

// The mapping at `vaddr` if it is one whose Burrow names its futexes, else NULL. It
// looks at such mappings alone. Caller holds as->lock.
struct Vma *vma_keyed_at_in(struct AddrSpace *as, u64 vaddr);
#ifdef KERNEL_TESTS
// The mappings in that list, or ~0 when they are not those the space maps.
u32 vma_keyed_count_for_test(struct AddrSpace *as);
#endif

// #199: lowest-addressed VMA overlapping [lo, hi), or NULL. Caller holds
// as->lock. The point probe (vma_lookup) is blind to a VMA lying strictly
// inside a range; this is the range scan the phenotype munmap row needs to
// tell "nothing mapped here" (Linux: success) from a boundary-straddling
// partial overlap (refused: partial unmap is post-v1.0).
struct Vma *vma_next_overlap_in(struct AddrSpace *as, u64 lo, u64 hi);

// B-1b: is every byte of [lo, hi) under some mapping? The phenotype madvise
// row's answer for a pure hint (Linux: 0 over a mapped range, ENOMEM over a
// hole, nothing changed either way). One scan then successors. Caller holds
// as->lock. An empty range is not mapped.
bool vma_range_is_mapped_in(struct AddrSpace *as, u64 lo, u64 hi);

// The charge of one leaf that a fault installs in `v`, and its return, `n` at a time: a
// FILE mapping's (B-1a' audit F8: the pages are the Image cache's, the mapping is the
// holder's) and a shared anonymous one's (votes 117 + 119). Nothing for any other type,
// whose pages settle with their own release, nor in a space that pays for the Burrow
// (Stake.pays), whose mints were charged. The charge is false when the space has no room.
// CALLER HOLDS as->lock.
bool vma_leaf_charge_in(struct AddrSpace *as, struct Vma *v, bool exempt);
void vma_leaves_refund_in(struct AddrSpace *as, const struct Vma *v, u32 n);

// Clear the leaves of [lo, hi) mapping by mapping, so each leaf's refund lands on the
// right counter. Tables the range empties are reclaimed (mmu_uninstall_user_range).
// Returns the leaves cleared. CALLER MUST HOLD as->lock; the range may cover holes and
// mappings of any type.
long vma_uninstall_range_in(struct AddrSpace *as, u64 lo, u64 hi);

// The part of that which is `v`'s, for a caller that walks the range itself: a walk from
// the head for each mapping would be quadratic under the lock. vma_clear_one_in puts the wait
// for the other CPUs off to mmu_clear_end: one for all the mappings of a hold.
struct user_clear;
long vma_uninstall_one_in(struct AddrSpace *as, const struct Vma *v, u64 lo, u64 hi);
long vma_clear_one_in(struct AddrSpace *as, const struct Vma *v, u64 lo, u64 hi, struct user_clear *c);

// The space has paid for the whole eager block that the mapping at `vaddr` names.
// CALLER holds as->lock, or a space nobody else has.
void vma_paid_whole_in(struct AddrSpace *as, u64 vaddr);

// For addrspace_clone, which goes through a space's mappings in the order of their
// addresses: the child's mapping of `b` where `v` is, in no list yet, whose stake is the
// one of the child's pieces before it (`b` is v's Burrow, or a copy-on-write clone, which
// has none); whether no piece of v's Burrow has been cloned yet; and to forget the child's
// stake again, whatever became of it. Under the source's lock.
struct Vma *vma_alloc_clone(const struct Vma *v, struct Burrow *b);
bool vma_clone_first(const struct Vma *v);
void vma_clone_done(struct Vma *v);

// Votes 118 + 119. vma_pays: whether the space pays for the pages behind `v` by their
// Burrow's record. vma_payer_mark_fresh: `v` was just allocated and holds no leaf; `as`
// may be the payer already. vma_payer_adopt_in: `as` has become the payer of v's Burrow (a
// hand-over): what it paid for single leaves goes back. The leaves stay, and are the
// payer's from here on. CALLER HOLDS as->lock.
bool vma_pays(const struct Vma *v);
void vma_payer_mark_fresh(struct AddrSpace *as, struct Vma *v);
void vma_payer_adopt_in(struct AddrSpace *as, struct Vma *v);
void        vma_drain_in(struct AddrSpace *as);

// B-1a: the permission change (ARCH 6.5 "The permission ceiling"). Move every
// page of [vaddr, vaddr+length) to `prot` (a subset of R|W -- X is never a
// target), splitting the first and last mapping where the range cuts them (at
// most two new pieces, each carrying its parent's identity: for every VA a piece
// still covers, `burrow_offset + (va - vaddr_start)` is unchanged) and changing
// every interior mapping IN PLACE. `seal` also lowers each affected mapping's
// ceiling to `prot`, irrevocably.
//
// ALL OR NOTHING. vma_reprotect_precheck_in decides every refusal before the
// first mutation, and vma_reprotect_range_in runs it again before it touches
// the list: a refusal leaves every mapping exactly as it was. Refused, as
// -T_E_*:
//   INVAL  unaligned / zero length / wrap; a prot with X, W-without-R, or
//          bits beyond R|W
//   NOMEM  a hole in the range (nothing mapped, or a gap between mappings), a
//          guard (unmapped address space that happens to be reserved), or no
//          I-32 headroom for the split pieces (decided in the precheck, before
//          the caller's uninstall); a slab shortfall for a piece is the one
//          refusal that can follow the uninstall, and it costs a re-fault
//   ACCES  a shared-in mapping (another Proc's memory), a CODE alias (the I-42
//          pair), a hardware mapping (MMIO / DMA / HOSTMEM), or `prot` above
//          the mapping's ceiling
// The range may span several mappings: a whole-region protect over a partially
// committed reservation is two VMAs (rw then none), and Linux serves it. After
// the change a MERGE pass coalesces each affected piece with a neighbour of the
// same Burrow, prot, flags and contiguous offset, so the grow/shrink ladders an
// engine runs over a reservation stay at two VMAs instead of one per step
// (PROC_VMA_MAX is 65536, and a 4 GiB Wasm reservation grown in 64 KiB pages
// would otherwise reach it).
//
// CALLER MUST HOLD as->lock, and MUST have already uninstalled the leaf PTEs of
// the range (the D-3b rule: hardware resolves a PTE without the lock, so a
// writable PTE must be gone before the prot that justified it is) -- see
// burrow_protect_in, the wrapper that does both, and cow.tla's
// BUGGY_PROTECT_KEEPS_PTE for what skipping it looks like.
int vma_reprotect_precheck_in(struct AddrSpace *as, u64 vaddr, u64 length,
                              u32 prot);
int vma_reprotect_range_in(struct AddrSpace *as, bool exempt,
                           u64 vaddr, u64 length, u32 prot, bool seal);

// True when a protect over the (precheck-admitted) range would change nothing:
// burrow_protect_in then answers 0 without an uninstall, and
// vma_reprotect_range_in without a cut -- a no-op must not need I-32 headroom
// for pieces the merge would fold straight back (B-1a audit F6).
bool vma_reprotect_is_noop_in(struct AddrSpace *as, u64 vaddr, u64 length,
                              u32 prot, bool seal);

// The I-32 headroom for the pieces a cut would add: 0 or -T_E_NOMEM. Decided
// by burrow_protect_in after the no-op short-circuit and BEFORE its uninstall,
// so a cap hit changes nothing (the audit close); re-checked by
// vma_reprotect_range_in under the same lock hold.
int  vma_reprotect_headroom_in(struct AddrSpace *as, bool exempt, u64 vaddr,
                              u64 length);

#ifdef KERNEL_TESTS
// Diagnostic accessors.
u64      vma_total_allocated(void);
u64      vma_total_freed(void);
u64      vma_scan_steps(void);      // nodes visited by vma_next_overlap_in (audit F2)
#endif // KERNEL_TESTS

#endif // THYLACINE_VMA_H

// kernel/include/thylacine/addrspace.h -- struct AddrSpace: the refcounted
// address space (LINEAGE L-1; docs/LINEAGE.md section 5.1; ARCH section 28 I-44).
//
// WHY THIS OBJECT EXISTS
//
// Until L-1 the address space was six inline fields of struct Proc, which made
// "two Procs, one address space" unrepresentable -- and that is precisely what
// rfork(RFPROC|RFMEM) (L-3) and copy-on-write fork (L-4/L-5) both need. The two
// features block on the SAME extraction, which is why it is the arc's stage 0
// rather than a COW implementation detail.
//
// RFMEM shares mappings through owner references. AS-2a also admits kernel
// descriptor pins for asynchronous cleanup: they keep the exact account alive
// after Proc death, but not arbitrary file-backed VMAs. The final owner drains
// mappings; the final total lifetime reference releases descriptor/page tables.
// Registered I/O buffers have their own Burrow refs and stable direct-map KVAs.
//
// WHICH FIELDS LIVE HERE, AND WHY EACH ONE
//
// The membership test is "does this describe the TRANSLATION, or the PROCESS?"
//
//   pgtable_root      the L0 table itself -- the definition of the address space
//   context_id        the rolling ASID (I-31) names a TRANSLATION TABLE, which is
//                     what the allocator always semantically meant. Two Procs
//                     sharing an AS share one ASID: correct, and cheaper than
//                     two. The inverse (two tables, one ASID) is the I-31
//                     corruption the ASID arc exists to prevent, and holding the
//                     field here makes that structurally unrepresentable.
//   vmas              the mapping list -- shared by definition
//   lock              was Proc.vma_lock; serializes the shared VMA list, so it
//                     must be the AS's lock, not any one sharer's
//   page_count        the I-32 RSS axis. Sharing an AS means sharing the pages,
//                     so one charge is the honest count; the per-Proc cap
//                     becomes a per-AS cap. A fork bomb is still bounded -- N
//                     children means N address spaces, each capped.
//   vma_count         the I-32 VMA-slab axis, same argument
//   shared_map_pages  the I-32 cross-Proc shared-in axis (G-2). vma.h states the
//                     invariant as `shared_map_pages == sum of pages of
//                     SHARED_IN VMAs`, and the uncharge runs off the VMA list --
//                     which lives here. Two Procs sharing an AS would otherwise
//                     keep divergent counts for one VMA set, and the uncharge
//                     would not know whose counter to decrement.
//
// Deliberately NOT here: bounce_bytes (CF-3 syscall staging, a per-caller
// budget), and everything else in struct Proc -- identity, handles, territory,
// notes, the process tree. Those describe the PROCESS.
//
// `as == NULL` MEANS KERNEL-ONLY
//
// kproc is built by proc_init via a direct KP_ZERO kmem_cache_alloc and never
// calls proc_alloc, so its `as` stays NULL for free -- exactly the equivalence
// the old `pgtable_root == 0` test encoded, now held in one pointer. A NULL
// deref on a kernel-only path is a LOUD failure, which is the intent: it is the
// opposite of the silent-miss class, where a half-converted predicate would
// quietly treat a live user address space as a kernel Proc.
//
// Note the mmu API is unaffected and deliberately so: mmu_install_user_pte and
// friends keep taking a bare `paddr_t pgtable_root`, because the MMU layer has
// no business knowing what a Proc is. Their own `pgtable_root == 0` rejects are
// parameter validation, not the kernel-Proc test, and do not convert.

#ifndef THYLACINE_ADDRSPACE_H
#define THYLACINE_ADDRSPACE_H

#include <thylacine/caps.h>      // caps_t
#include <thylacine/page.h>      // paddr_t
#include <thylacine/poll.h>      // struct poll_waiter_list
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Vma;
struct KeyedVma;
struct vma_gone;
struct Burrow;
struct Thread;

struct AddrSpace {
    // Total lifetime references, including kernel descriptor pins. Accessed
    // via __atomic_* with ACQ_REL on drop; the final release happens after
    // every holder's final access. owners below separately governs mappings.
    int            ref; // total lifetime: process/constructor owners + kernel pins

    // Was Proc.vma_lock (#713). Serializes every `vmas` mutation and the
    // demand-page reader, and guards the three I-32 counters below so they stay
    // EXACT. Lock order is unchanged by the extraction: as->lock -> burrow
    // v->lock -> buddy zone->lock.
    spin_lock_t    lock;

    // PA of the L0 translation table for TTBR0 (user half). Created by
    // addrspace_alloc, destroyed by the last total lifetime drop.
    paddr_t        pgtable_root;

    // The rolling-ASID context (generation | hardware ASID) -- RW-1 B-F1, ARCH
    // section 6.2.1. 0 == "never assigned" (always misses); stamped at the first
    // context switch by asid_resolve, never freed at teardown (rollover reclaims
    // the whole space at once). Accessed via __atomic_* -- the fast path is
    // lockless.
    u64            context_id;

    // Sorted-by-vaddr_start VMA list: the address-space description against
    // which page faults are dispatched.
    struct Vma    *vmas;

    // I-32 resource axes. All three are charged/uncharged under `lock` so they
    // are exact, and stored with __atomic_store_n so lockless /proc readers get
    // a coherent snapshot.
    u32            page_count;         // the HOLDER count: anon + mapped file pages, the nodes + tables that map them, and the pages its payer records charge it (votes 118 + 119)
    u32            vma_count;          // VMA-slab bound
    u32            shared_map_pages;   // pages shared IN from other Procs (G-2)

    // I-32 shape (A), ratified at the aux-2 merge: the page axis is bounded
    // PER-ADDRESS-SPACE, so the CAP lives beside the COUNT it bounds.
    //
    // Sharing an address space means sharing the pages, so it must also mean
    // sharing the cap. A low-budget Proc that rfork(RFMEM)s into a high-budget
    // address space thereby acquires the high cap -- and that is NOT a
    // privilege escalation, because RFMEM already means the two Procs can write
    // each other's memory. They are mutually trusting by construction; sharing
    // the cap confers no authority that sharing the address space did not.
    //
    // The rejected alternative (count here, cap on the Proc) would let two
    // RFMEM siblings return DIFFERENT verdicts on one shared counter, making
    // the effective bound a property of which sibling happened to fault. A
    // resource bound whose value depends on scheduling is not a bound.
    //
    // Seeded by addrspace_alloc from the creating Proc's AUTHORIZATION
    // (Proc.page_budget). Never 0 on a live address space. Compared against by
    // addrspace_charge_pages -- do NOT reintroduce a caller-supplied cap
    // parameter, which is the rejected shape wearing a different signature.
    u32            page_budget;        // the enforced per-AS cap

    // High-water mark of page_count. Pure telemetry -- no policy reads it.
    // It lives HERE and not on Proc because it mirrors page_count, and a
    // high-water mark separated from the counter it tracks is how the merge
    // nearly shipped a silently-reverted CL-5.
    u32            page_peak;

    // B-1a' audit F1: how much of page_count is user PAGE TABLES (L1/L2/L3,
    // charged by the MMU install, refunded by the reclaim that frees an
    // emptied table). Telemetry -- the cap reads page_count -- so a reader
    // can tell tables from data.
    u32            pgtable_pages;

    // B-1a' audit F8: how much of page_count is FILE pages -- the Image cache's
    // pages this space maps, charged per leaf installed (the holder reading,
    // like a COW-shared page) and refunded per leaf cleared. The page itself
    // is the cache's: it outlives the mapping, and it is what the pool
    // reclaims from an idle image under pressure. Telemetry, like
    // pgtable_pages.
    u32            file_pages;

    // The image's record of the Procs that have LEFT it (I-39; DEBUG-FS-DESIGN
    // 3.3): the NODUMP / NOTRACE / DEBUG_TAINTED bits they carried (PROC_IMAGE_GUARDS)
    // here, their caps in caps_ever below. A holder's authority stays in the bytes
    // after the holder is gone -- an RFMEM child keeps the image its creator filled
    // -- so the image join weighs the record beside its live mappers. Written at
    // every departure (addrspace_record_holder), and with the taint of a shared
    // anonymous Burrow this space unmaps (vma_remove_in, vote 120); never
    // cleared; exec's fresh space starts without one.
    u32            guards_ever;

    // B-1a' audit F4: this space's identity, for the records that outlive it.
    // The eager charge record on a Burrow names the address space that PAID
    // (Burrow.charge_as_id), never the pid: a pid survives exec and would name
    // the successor's space, which never paid. From a global counter at
    // addrspace_alloc; never 0, never reused.
    u64            id;

    // The caps half of the record above.
    caps_t         caps_ever;

    // AS-2a: only constructor/Proc references contribute to ownership. A
    // kernel retirement pin keeps the descriptor/account alive, not arbitrary
    // mappings. It cannot execute userspace, share authority, or postpone
    // last-Proc device quiescence. I/O buffers need independent Burrow pins.
    // Separate from ref so those predicates never count cleanup as a mapper.
    // Increment after taking the total ref; decrement before dropping it.
    int            owners;
    // AS-2: live private-ring setup/retirement guards, under lock. Sharing and
    // guard admission are one exclusion domain. Each guard owns a kernel pin;
    // it persists until the final local ring borrow retires, not merely close.
    u32            private_rings;

    // Vote 118: the private FILE Burrows whose payer record names this space
    // (Burrow.paid_next/prev), under g_payer_lock (burrow.c), never
    // as->lock. addrspace_destroy lapses them after the drain.
    struct Burrow *paid_burrows;

    // Votes 120 + 122 (I-39; DEBUG-FS-DESIGN 3.4): the share family this space
    // belongs to, NULL until a fork maps its shared anonymous memory into a
    // second space (or it is such a fork's child). The clone sets it on the
    // child's unpublished space; the publication sets the parent's under
    // g_proc_table_lock alone (a release store), so a reader holding that lock
    // sees it stable, and the clone and the unmap fold, which do not, read it
    // with acquire and are sound on either value (proc_image_share_fork_locked
    // says why). Never cleared or re-pointed once published; one reference,
    // dropped at the final lifetime put.
    struct ShareFamily *family;

    // The shared anonymous mappings linked here, kept by vma_insert_in and
    // vma_remove_in (the only two places a mapping is linked) under lock and
    // read by the join without it: the family joins this image only while it
    // is nonzero.
    u32            shared_maps;

    // Set under lock by the device quiesce, which then walks `vmas` WITHOUT the
    // lock: from here the list is that death path's until its drain, and the
    // weft reaper, the one cross-Proc writer, no longer unmaps in it. Never
    // cleared.
    bool           quiesced;

    // The mappings linked here whose futexes are keyed by their Burrow
    // (Burrow.futex_id), kept under lock in the same two places as shared_maps. While
    // it is NULL a futex call needs neither the lock nor the mapping: every word is
    // keyed by this space. That one test reads it without the lock: a thread that waits
    // on such a word had its address from the call that mapped it, so it sees the list
    // that call left.
    struct KeyedVma *keyed;

    // The unmaps that have pages to give back still (struct vma_gone, on the stacks of the
    // calls), under lock. Their mappings are in no list above. A fork finishes them first.
    struct vma_gone *leaving;

    // The thread whose fork copies this space, or NULL: from the first piece of the copy to
    // the last the space stands still (addrspace_lock_change). Under lock.
    struct Thread *copying;

    // Threads in a stretch that no copy may begin in (addrspace_hold_copies), and those that
    // wait for this one's end (addrspace_await_copy). Under lock.
    u32            copy_holds;

    // Who waits for the copy to end. Registered under lock.
    struct poll_waiter_list copy_waiters;

    // The forks that are to copy this space (struct copy_turn, on the stacks of the calls), in
    // the order they asked. The first copies it, or is the next that may. Under lock.
    struct copy_turn *copy_turns;

    // No copy begins before this time (addrspace_rest_from_copies). Under lock.
    u64            copy_rest_until;
};

_Static_assert(sizeof(struct AddrSpace) == 176,
               "AddrSpace is 176 bytes: ref+lock (8) + pgtable_root (8) + "
               "context_id (8) + vmas (8) + the three I-32 u32 axes + "
               "page_budget + page_peak + pgtable_pages + file_pages + "
               "guards_ever (32) + id (8) + caps_ever (8) + owners + "
               "private_rings (8) + paid_burrows (8) + family (8) + "
               "shared_maps + quiesced (8) + keyed (8) + leaving (8) + "
               "copying (8) + copy_holds (8) + copy_waiters (16) + "
               "copy_turns (8) + copy_rest_until (8). "
               "Growth is fine -- this assert is a drift alarm, not an ABI.");

// A fork copies a space in pieces, with the lock and the CPU given away between them, and
// from the first to the last nothing that it copies may change (ARCH 6.5; specs/fork_copy.tla). So
// whoever changes the mappings, their pages or what they are to the fork takes the lock here
// and not with spin_lock: it waits, asleep, until no copy runs. False: the thread is to
// die, and does not hold the lock. No other spin lock may be held. A store to a page that
// the copy has not reached is not stopped, and the child will have it.
//
// What only looks, or only moves the counters, needs none of this. vma.c and burrow.c check
// every change (addrspace_check_change).
bool addrspace_lock_change(struct AddrSpace *as);

// The wait itself, for one that found `copying` set under a lock it took to look. The lock was
// free meanwhile, so all it knew is to be looked at anew. The answer is the same. No other copy
// begins before this thread has had the lock, unless it was stopped while it waited.
bool addrspace_await_copy(struct AddrSpace *as);

// Lock held, by a page fault that waited so and has its page in. The instruction that faulted
// has still to run, and may need a second page; a fork that began at once could take the page
// back first, every time. So the next one begins after a moment in which the thread can run.
void addrspace_rest_from_copies(struct AddrSpace *as);

// The same for a change that must be made even by a thread that is to die: no death ends the
// wait (Thread.death_held).
void addrspace_lock_to_finish(struct AddrSpace *as);

// Between these two no copy of `as` begins, and none runs. For a stretch whose change, or
// whose access to the space's memory, cannot wait where it is made: an exiting thread's store
// to its thread-id word (ARCH 7.3.1), the frame of a note, and the close of a file that unmaps.
// Short, and without a wait of its own, for the forks of every Proc on the space wait for its
// end. The first may wait; no lock may be held.
void addrspace_hold_copies(struct AddrSpace *as);
// The same without the wait, for a caller that holds another lock. False, and nothing is held
// off: a copy runs, and is to be waited for with that lock let go, by the third. That one holds
// copies off from the moment the copy has ended, or nothing if it is false: the thread is to die.
bool addrspace_try_hold_copies(struct AddrSpace *as);
bool addrspace_wait_hold_copies(struct AddrSpace *as);
void addrspace_let_copies(struct AddrSpace *as);

// Extinct if a copy runs and it is not the caller's. Caller holds the lock.
void addrspace_check_change(const struct AddrSpace *as);

// Vote 122 (I-39; DEBUG-FS-DESIGN 3.4): the record of a share family, the
// address spaces a chain of forks joined through shared anonymous memory --
// the guards (PROC_IMAGE_GUARDS bits) and caps of every Proc that has held a
// member image. Both are atomic ORs written under g_proc_table_lock (the
// fork's publication, the image stamp), read under it by the image join and
// under a member's as->lock by its unmap fold; never cleared. `refs` counts
// member spaces (and a fork's spare until it is put).
struct ShareFamily {
    u32    refs;
    u32    guards;
    caps_t caps;
};

// A new family record holding one reference, or NULL on OOM.
struct ShareFamily *share_family_new(void);
void share_family_get(struct ShareFamily *f);
// Drop one reference (NULL is a no-op); frees at the last. Never under
// g_proc_table_lock: the publication hands its spare back to be put after.
void share_family_put(struct ShareFamily *f);
#ifdef KERNEL_TESTS
u64 share_family_live_for_test(void);
#endif

// Allocate an address space with a fresh, empty L0 table. Returns NULL on OOM
// (either the struct or the page table), having freed whatever it did get --
// callers roll back exactly as they did for the old proc_pgtable_create.
// ref starts at 1, held by the allocating Proc.
//
// `page_budget` is the creating Proc's AUTHORIZATION (Proc.page_budget), which
// seeds this address space's enforced cap -- I-32 shape (A). Pass the creating
// Proc's own budget; 0 is refused as a programming error rather than silently
// meaning "unlimited", because an address space with no cap is exactly the DoS
// hole I-32 exists to close. (B-1a': the machine-wide bound is the user pool
// below, which every charge is ALSO held to; the budget is the parent's
// narrowing of this Proc, and its default is the pool itself.)
struct AddrSpace *addrspace_alloc(u32 page_budget);

#ifdef KERNEL_TESTS
// Take a constructor/Proc owner reference and its lifetime reference. Caller
// already holds an owner reference; a kernel-only pin must not resurrect an
// ownerless address space. RFMEM takes this reference before publishing a child.
void addrspace_ref(struct AddrSpace *as);
#endif // KERNEL_TESTS
// As above, but return false if private rings forbid another process owner.
// Caller already owns the AS. Sharing and private_begin serialize under as->lock;
// do not call either while already holding that lock. The void ref is a checked
// internal form, never a policy-refusal path; proc_alloc_in uses the try form.
bool addrspace_try_ref(struct AddrSpace *as);

// Reserve/release a private ring's sharing guard and descriptor pin. Begin only
// succeeds for exactly one process owner. Caller owns that image, and publishes
// no ring until the guard succeeds. End is after local retirement: no pending
// kernel user-buffer write may remain. It does not wait for a peer or drain VMAs.
bool addrspace_private_begin(struct AddrSpace *as);
void addrspace_private_end(struct AddrSpace *as);


// Kernel-only lifetime pins: no execution or process-sharing authority. A live
// owner or pin must exist and be unable to go across the call -- the caller's
// own, or a linked Proc naming the space under g_proc_table_lock (an exec swaps it
// and an exit clears it under that lock, so its ownership holds). Unpin is NULL-safe; the last
// total ref alone frees the descriptor/page tables, so it is never called under
// as->lock. The last OWNER drains mappings through the ordinary exit/exec path,
// which can sleep on file clunk; a pinned space's list is then empty, and the
// drain runs under as->lock, so a walk under it sees all of the list or none.
// No Proc pointer is needed or permitted after its owner's lifetime ends.
void addrspace_pin(struct AddrSpace *as);
void addrspace_unpin(struct AddrSpace *as);

// Constructor/Proc owner count, excluding kernel pins. Use for process sharing
// and last-process device quiescence, with the existing publication/exit proof.
// This is a snapshot, not a lock or permission to create a concurrent owner.
int addrspace_owner_count(const struct AddrSpace *as);

// Drop an owner reference; the last OWNER drains mappings, then drops its
// lifetime reference. The last total ref frees page tables and the descriptor.
// NULL-safe (kernel-only Proc or rollback before addrspace_alloc ran).
//
// The drain lives here rather than in the callers -- L-3 moved it -- because the
// VMA list is a property of the ADDRESS SPACE, not of any one Proc that happens
// to reference it. Draining at a Proc's death was indistinguishable from
// draining at the last reference only while nothing shared; under RFMEM the two
// come apart, and every caller that drained on its own would have torn down a
// surviving sharer's mappings. Here "last reference" means the last OWNER;
// kernel-only pins retain the descriptor and independently pinned I/O buffers,
// without moving potentially sleeping file-mapping teardown into retirement.
// Both such callers existed (proc_free and
// proc_exec_replace -- the latter reached by a vfork child execing, which is the
// posix_spawn shape exactly), so this is one fix at the right layer rather than
// a gate repeated at each site.
//
// PRECONDITION on the last drop: no CPU can still translate through this table.
//
// No TLB flush happens here (the Linux model: no flush at mm teardown; reclaim
// at ASID rollover). What makes that sound is the ASID tag, NOT any earlier
// invalidation -- vma_drain issues NO TLBI at all (measured at L-2; it frees Vma
// structs and drops Burrow mapping refs, nothing more, because the whole page
// table is about to be destroyed). The two load-bearing facts are:
//
//   - every user PTE is non-global (PTE_NG, arch/arm64/mmu.c), so every stale
//     entry is tagged with THIS address space's hardware ASID and is
//     unreachable from any other; and
//   - the rollover's per-CPU flush_pending local flush runs before that ASID
//     value can go live again (ARCH section 6.2.1 / asid.tla).
//
// So each caller owes only "no CPU is translating under this ASID *now*", by
// its own argument:
//   - the last thread out of a dying Proc (proc_leave_space_locked): it is the only
//     thread left, and its CPU translates through a root that maps nothing, in the
//     hold that drops the count.
//   - proc_free: a Proc that never ran, so no CPU holds this TTBR0 at all.
//   - kernel-only pins: do not install TTBR0 or authorize VA accesses. Their
//     final unpin only destroys page tables whose last owner already met this
//     obligation before draining mappings;
//   - proc_exec_replace (L-2): the execing thread IS live and holds it, so the
//     swap writes TTBR0_EL1 with the NEW address space's (distinct) ASID and
//     `isb`s BEFORE the drop -- after which no walk on this CPU reaches the old
//     root and no lookup matches the old tag.
void addrspace_unref(struct AddrSpace *as);

// addrspace_unref in two steps, for a caller with work that must follow the
// decision and precede the drain (exec's device reset). addrspace_release drops
// one reference and returns true when it was the last; the caller then owns the
// space and MUST call addrspace_destroy, under the same no-translation
// precondition as addrspace_unref. Everyone else calls addrspace_unref.
bool addrspace_release(struct AddrSpace *as);
void addrspace_destroy(struct AddrSpace *as);

// LINEAGE L-4b: build a COPY-ON-WRITE clone of `src` -- the address-space half of
// fork. Returns a fresh AddrSpace with ref 1 whose VMA list mirrors `src`'s, or
// NULL (having freed everything it allocated) on OOM, an over-cap child, or a VMA
// this arc cannot yet copy.
//
// WHAT EACH VMA BECOMES
//
//   BURROW_TYPE_ANON_LAZY  the Burrow is CLONED (burrow_clone_empty) and BOTH VMAs
//                          are flagged VMA_FLAG_COW. Read-only lazy VMAs are
//                          cloned too rather than shared: a write can never reach
//                          them, so sharing would be safe, but cloning keeps the
//                          ONE-Burrow-ONE-address-space property uniform, and that
//                          property is what the break's locking rests on.
//   BURROW_TYPE_FILE       the Burrow is SHARED (one more mapping reference). Text
//                          and rodata are read-only by construction (REVENANT's
//                          dispatch gate admits only non-writable segments), so
//                          there is nothing to break -- and sharing is the entire
//                          point of the I-36 Image cache. A writable FILE VMA
//                          would be a contradiction; it is refused.
//   BURROW_TYPE_ANON       depends on WRITABILITY, and this is the one kind where
//                          it does. Eager anon is one indivisible buddy block, so
//                          one whose CEILING carries WRITE has no per-page
//                          ownership for a break to take and the fork is REFUSED.
//                          One whose ceiling excludes it can never be written by
//                          either side -- the ceiling is what makes read-only
//                          permanent now that burrow_protect exists (B-1a) -- and
//                          is SHARED, on exactly the FILE reasoning above, unless
//                          something writes it past the mapping (written_past: a
//                          share's guest, an I/O ring): then it is REFUSED. The
//                          vDSO clock page is this case, and it is in EVERY
//                          address space, so without the read-only arm no real
//                          fork clones at all (#136).
//   BURROW_TYPE_ANON_SHARED  SHARED, writable or not (votes 117 + 119): the
//                          child maps the SAME Burrow, with no COW flag and as
//                          no payer, so a write by either side is the other's
//                          -- the one writable share across fork (I-44). Its
//                          pages are paid by the Burrow's payer record, so the
//                          fork charges nothing; the child pays its own leaves
//                          as it faults them.
//   several VMAs, ONE      a lazy Burrow a protect has split into pieces is
//   ANON_LAZY Burrow       cloned ONCE (the clone_cursor dedupe, B-1a); every
//                          piece maps that one clone. cow.tla's
//                          BUGGY_CLONE_PER_PIECE is the clone-per-VMA shape.
//   guard VMA              reproduced as a guard (no Burrow, prot 0). Dropping it
//                          would silently delete the child's stack guard page.
//   anything else          REFUSED, so the fork fails cleanly rather than handing
//                          the child a mapping with the wrong sharing semantics:
//                            - MMIO / DMA are I-34 hardware the child must not get
//                              a second mapping of, at ANY prot: sharing a device
//                              window is an authority transfer, not a copy;
//                            - VMA_FLAG_SHARED_IN is another Proc's memory, whose
//                              G-2 budget is charged to the mapping address space.
//
// THE PARENT IS MODIFIED TOO, and must be: its own already-installed writable PTEs
// are UNINSTALLED for every COW range, so its next touch re-faults and re-installs
// read-only. Skipping that would leave the parent writing through a stale writable
// PTE into a page the child now shares -- silent cross-address-space corruption,
// the I-44 violation this whole arc exists to prevent.
//
// LOCKING: takes src->lock, and lets it go after every SCHED_LOOP_STRIDE mappings and
// pages. The source stands still meanwhile (addrspace_lock_change): a peer thread that
// faults, or would change the mappings, sleeps until the copy has ended. So the child has
// the parent's memory as it was at one instant, the end of the copy. The thread sleeps
// first, if need be, until nothing of the source's is leaving and nobody holds copies off.
//
// The CHILD's counters are guarded by UNREACHABILITY, not by its lock (L-7 F3
// corrected this paragraph, which used to claim vma_insert_in took dst->lock --
// it does not; it REQUIRES one, and every other caller supplies it). `dst` is
// unpublished for the whole clone: no Proc points at it, so no other CPU can
// reach it to charge, fault, or drain. That is what makes the exactness argument
// for addrspace_charge_vma hold here without a lock.
//
// The page charge a few lines further down DOES take dst->lock. It is redundant
// under the same argument and is kept deliberately: it costs an uncontended
// acquire on a lock no one else can hold, and it keeps every addrspace_charge_*
// call site in the tree uniform, so the rule stays "these run under as->lock"
// with exactly one documented exception rather than two shapes to remember.
//
// ANYTHING THAT PUBLISHES `dst` EARLIER INVALIDATES THIS -- the counters would
// then need the lock for real, and vma_insert_in would need it supplied.
//
// `exempt` is the CHILD's I-32 exemption (proc_resource_exempt of the forking
// Proc, which the child inherits). Resident shared pages are charged to the child
// as well as the parent -- each address space maps them, so each counts them, the
// Linux RSS reading. That deliberately over-counts physical memory between the
// fork and the break, in the safe direction: the fork fails up front rather than
// the break OOMing later, when there is nowhere good to put the failure.
struct AddrSpace *addrspace_clone(struct AddrSpace *src, bool exempt);

#ifdef KERNEL_TESTS
// Called between two pieces of a copy, with no lock held. NULL takes it out.
void addrspace_copy_hook_for_test(void (*hook)(struct AddrSpace *src));
// The forks that wait for this space, and the one that copies it.
u32  addrspace_turns_for_test(struct AddrSpace *as);
// The copies that threads have waited for so far, each counted for each of them.
u32  addrspace_copy_waits_for_test(void);
#endif // KERNEL_TESTS

// Total lifetime references, including kernel pins. 0 for NULL. Diagnostic
// only: process-sharing and device-quiescence predicates use owner_count.
//
// A count is not a lock and cannot justify taking a reference to an otherwise
// unpinned object. Destruction is decided only by the atomic final-ref drop.
int addrspace_ref_count(const struct AddrSpace *as);

// =============================================================================
// The I-32 counter mechanics.
// =============================================================================
//
// The counters live here, so their arithmetic lives here too; the POLICY --
// which Procs are exempt (PRINCIPAL_SYSTEM, the TCB) -- stays in proc.c, which
// passes the verdict in as `exempt`. proc_page_charge and friends are the thin
// wrappers, and are what ordinary code calls.
//
// Taking the AddrSpace explicitly is what lets exec charge a DETACHED address
// space it is building (L-2): the target is not yet any Proc's `as`, so there is
// no Proc to route the charge through.
//
// PRECONDITION: caller holds as->lock, which is what makes each cap EXACT (the
// load, the decision and the store are atomic against a sibling charge). The
// stores are __ATOMIC_RELEASE so a lockless cross-Proc /proc reader still gets a
// coherent snapshot.
bool addrspace_charge_pages(struct AddrSpace *as, u32 npages, bool exempt);
// Whether that would succeed now; charges nothing.
bool addrspace_has_room(const struct AddrSpace *as, u32 npages, bool exempt);
void addrspace_uncharge_pages(struct AddrSpace *as, u32 npages);
bool addrspace_charge_vma(struct AddrSpace *as, bool exempt);
void addrspace_uncharge_vma(struct AddrSpace *as);
void addrspace_uncharge_vmas(struct AddrSpace *as, u32 n);      // the same for n of them
bool addrspace_charge_shared_map(struct AddrSpace *as, u32 npages, bool exempt);
// The same axis for a waterhole's mapping, whose total must also fit the space's own
// page budget: a sharer pays for the other pages of the axis, and for these there may
// be none. A process can make the memory itself, map it and close it.
bool addrspace_charge_waterhole_map(struct AddrSpace *as, u32 npages, bool exempt);
void addrspace_uncharge_shared_map(struct AddrSpace *as, u32 npages);

// =============================================================================
// B-1a' (ARCH 6.5 "Capacity, and the I-32 default"): the user pool lives with
// the physical allocator (mm/phys.h: capacity_init, capacity_pool_pages,
// capacity_pool_charged, alloc_user_pages). It is PHYSICAL -- charged at
// allocation, returned at free_pages -- so the counters here keep the HOLDER
// reading (a COW-shared page is charged to every space that maps it) while the
// pool counts each page once. Nothing in this file charges or refunds the
// pool, and nothing returns to it at death: the drain's frees do.
// =============================================================================

// B-1a' audit F1: a user page-table page is charged like a pagemap node -- to
// page_count (the I-32 cap decides) and to pgtable_pages (telemetry). Called by
// the MMU install and reclaim with the tree's lock held; the page itself comes
// from alloc_user_pages, which is the pool's charge.
bool addrspace_charge_table(struct AddrSpace *as, bool exempt);
void addrspace_uncharge_table(struct AddrSpace *as);
// The table of a page that page_count has already: a commit's (mm/phys.h, struct user_stock).
void addrspace_table_from_stock(struct AddrSpace *as);

// B-1a' audit F8: a FILE page this space maps is charged like a COW-shared
// page -- to page_count (the cap decides) and to file_pages (telemetry) -- per
// leaf the fault installs, and refunded per leaf a range clear removes
// (vma_uninstall_range_in attributes the count by the mapping's Burrow type).
bool addrspace_charge_file(struct AddrSpace *as, bool exempt);
void addrspace_uncharge_file(struct AddrSpace *as, u32 npages);

// Every uncharge above floors its count at zero, so I-32 fails clean on a refund
// the count cannot cover; this counts each such refund, which would otherwise pass
// as a smaller number (memaccount.h's account_unpaired, for the space's own counts).
u64 addrspace_overrefunds(void);

#ifdef KERNEL_TESTS
// The runner's read-and-clear, after each test.
u64 addrspace_overrefunds_take_for_test(void);
// A test that refunds past zero on purpose takes back the counts it made, before the runner reads.
void addrspace_overrefunds_forgive_for_test(u64 n);
// The in-kernel tests' reach into addrspace.c (.claude/rules/kernel-code.md,
// "Cross-file declarations"): hooks compiled only with the tests, and
// functions that are static in a production build (VISIBLE_IF_KERNEL_TESTS).
u64 addrspace_drain_device_resets_for_test(void);
u64 addrspace_drain_seq_for_test(void);
u64 addrspace_teardown_stamp(void);
#endif // KERNEL_TESTS

#endif // THYLACINE_ADDRSPACE_H

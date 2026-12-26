// arch/arm64/fault.c — page-fault dispatcher (P3-C / P3-Dc).
//
// Decodes ESR_EL1 / FAR_EL1 / ELR_EL1 into a structured `fault_info`
// and dispatches to handlers. At P3-Dc the user-mode path resolves
// faults via demand paging: `userland_demand_page` looks up the VMA
// covering FAR, validates the access type vs VMA prot, resolves to
// the backing BURROW PA, and installs an L3 PTE in the per-Proc TTBR0
// tree (mmu_install_user_pte). Other fault paths still extinct
// (kstack guard / W^X / unhandled kernel translation).
//
// Per ARCHITECTURE.md §12 (exception model) + §16 (process address
// space) + §28 invariants I-7 + I-12.

#include "fault.h"
#include "uaccess.h"

#include "kaslr.h"
#include "mmu.h"
#include "sections.h"

#include <thylacine/dev.h>           // REVENANT R-2: struct Dev (spoor->dev->read) for the FILE fault arm
#include <thylacine/dma_handle.h>    // WEAVE-SKEIN: kobj_dma_pa_at for the DMA fault arm
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/notes.h>      // thread_die_pending: a page-in failed by a death
#include <thylacine/smp.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>         // REVENANT R-2: struct Spoor for the pinned backing Chan
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/burrow.h>
#include <thylacine/cow.h>          // LINEAGE L-4b: cow_page_set_sole at the demand-zero install

#include "../../mm/phys.h"           // REVENANT R-2: alloc_pages/free_pages for the demand-read page

#ifdef KERNEL_TESTS
void (*g_cow_copy_probe_for_test)(struct Proc *p, struct page *original);
void (*g_shared_mint_probe_for_test)(struct Proc *p, struct Burrow *v, size_t slot);
void (*g_cluster_readahead_probe_for_test)(struct Proc *p, struct Burrow *v);
void (*g_file_mint_probe_for_test)(struct Proc *p, struct Burrow *v);
u64 g_file_fill_syncs_for_test;
#endif

// I-36: a page filled into an exec-class FILE Burrow is cleaned to PoU and the
// I-cache invalidated before any leaf can name it (the fill sites say why).
static void file_fill_sync(void *kva) {
    arch_icache_sync_range(kva, PAGE_SIZE);
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&g_file_fill_syncs_for_test, 1, __ATOMIC_RELAXED);
#endif
}

// #806: per-CPU re-entrancy guard for the kernel-fault dispatch. A fault
// taken WHILE handling a kernel fault (classically a wild current_thread()
// deref inside stack_guard_overflow_msg) would otherwise recurse one
// KERNEL_ENTRY frame per fault until the boot stack overflows -- making the
// real bug masquerade as "kernel stack overflow (boot-stack guard)". Per-CPU
// because faults are CPU-local; see arch_fault_handle.
static volatile bool g_in_kernel_fault[DTB_MAX_CPUS];

// =============================================================================
// ESR_EL1 decode constants (mirrors exception.c; centralized here for
// the dispatcher).
// =============================================================================

#define ESR_EC_SHIFT       26
#define ESR_EC(esr)        (((esr) >> ESR_EC_SHIFT) & 0x3F)

#define EC_INST_ABORT_LOWER 0x20    /* instruction abort from lower EL */
#define EC_INST_ABORT_SAME  0x21    /* instruction abort from current EL */
#define EC_DATA_ABORT_LOWER 0x24    /* data abort from lower EL */
#define EC_DATA_ABORT_SAME  0x25    /* data abort from current EL */

// ISS bit 6 = WnR (write/not-read). Only meaningful for data aborts.
//
// #137: this said 9 from the day it was written, and 9 is EA (External Abort
// type), which is 0 for every normal abort -- so fi->is_write was ALWAYS FALSE,
// tree-wide, for the entire history of the fault path. It survived because
// nothing branched on it for correctness: the demand-zero and FILE arms install
// at vma->prot whichever way it reads, so first touch works either way, and a
// write to genuinely read-only memory is a buggy program nobody ran. LINEAGE
// L-4b's copy-on-write break is the first mechanism whose correctness DEPENDS on
// it, and with the wrong bit its write arm is simply unreachable: the store
// re-installs read-only, re-faults, and loops forever.
#define ESR_ISS_WNR_BIT    6
#define ESR_ISS_FNV_BIT    10   /* FAR not valid (external aborts) */

// FSC = ISS[5:0] for data and instruction aborts.
#define FSC_MASK           0x3F

// Translation faults at L0..L3.
#define FSC_TRANS_FAULT_L0 0x04
#define FSC_TRANS_FAULT_L1 0x05
#define FSC_TRANS_FAULT_L2 0x06
#define FSC_TRANS_FAULT_L3 0x07

// Access-flag faults at L1..L3 (FEAT_HAFDBS — hardware access flag).
// Per ARM ARM D17.2.40, FSC values 0x09..0x0B.
#define FSC_ACCESS_FAULT_L1 0x09
#define FSC_ACCESS_FAULT_L2 0x0A
#define FSC_ACCESS_FAULT_L3 0x0B

// Permission faults at L1..L3.
#define FSC_PERM_FAULT_L1   0x0D
#define FSC_PERM_FAULT_L2   0x0E
#define FSC_PERM_FAULT_L3   0x0F

// Neither class below is resolved by a page install: the page is mapped and
// the access is refused by the instruction's own alignment rule (exclusives,
// LDAR/STLR, Device memory) or by the bus. The pager answers them snare:bus.
#define FSC_ALIGN_FAULT     0x21
#define FSC_EXT_ABORT       0x10    /* synchronous external abort, not on a walk */
#define FSC_EXT_ABORT_L0    0x14    /* ... on the translation-table walk, per level */
#define FSC_EXT_ABORT_L1    0x15
#define FSC_EXT_ABORT_L2    0x16
#define FSC_EXT_ABORT_L3    0x17

// =============================================================================
// fault_info_decode — pure decoder.
// =============================================================================

void fault_info_decode(u64 esr, u64 far, u64 elr, struct fault_info *out) {
    out->esr = esr;
    out->vaddr = far;
    out->elr = elr;

    u32 ec  = (u32)ESR_EC(esr);
    u32 fsc = (u32)(esr & FSC_MASK);

    out->ec  = ec;
    out->fsc = fsc;

    // Fault level: FSC[1:0] for translation/access/permission faults.
    out->fault_level = (u8)(fsc & 0x3);

    // EC distinguishes lower-EL (user) vs current-EL (kernel) aborts.
    out->from_user = (ec == EC_DATA_ABORT_LOWER || ec == EC_INST_ABORT_LOWER);

    // Instruction abort vs data abort.
    out->is_instruction = (ec == EC_INST_ABORT_LOWER || ec == EC_INST_ABORT_SAME);

    // WnR is bit 6 of ISS. ISS = ESR[24:0]. Only meaningful for data
    // aborts; for instruction aborts the bit is RES0 in the encoding so
    // the read happens to be 0 (which maps to "read", which is the
    // correct semantic — instruction fetches are reads).
    out->is_write = !out->is_instruction &&
                    ((esr >> ESR_ISS_WNR_BIT) & 1) != 0;

    // FSC classification.
    out->is_translation =
        fsc == FSC_TRANS_FAULT_L0 ||
        fsc == FSC_TRANS_FAULT_L1 ||
        fsc == FSC_TRANS_FAULT_L2 ||
        fsc == FSC_TRANS_FAULT_L3;

    out->is_access_flag =
        fsc == FSC_ACCESS_FAULT_L1 ||
        fsc == FSC_ACCESS_FAULT_L2 ||
        fsc == FSC_ACCESS_FAULT_L3;

    out->is_permission =
        fsc == FSC_PERM_FAULT_L1 ||
        fsc == FSC_PERM_FAULT_L2 ||
        fsc == FSC_PERM_FAULT_L3;

    out->is_alignment = fsc == FSC_ALIGN_FAULT;

    out->is_external =
        fsc == FSC_EXT_ABORT    ||
        fsc == FSC_EXT_ABORT_L0 ||
        fsc == FSC_EXT_ABORT_L1 ||
        fsc == FSC_EXT_ABORT_L2 ||
        fsc == FSC_EXT_ABORT_L3;
}

bool fault_is_user_access_bus(const struct fault_info *fi) {
    if (fi->is_instruction || fi->fsc != FSC_EXT_ABORT) return false;
    bool far_not_valid = ((fi->esr >> ESR_ISS_FNV_BIT) & 1) != 0;
    return far_not_valid || fi->vaddr < UACCESS_USER_VA_TOP;
}

// =============================================================================
// Address-range classifiers.
// =============================================================================

static u64 high_va_to_pa(u64 high_va) {
    u64 high_va_kernel_start = kaslr_kernel_high_base();
    u64 pa_kernel_start = kaslr_kernel_pa_start();
    return high_va - high_va_kernel_start + pa_kernel_start;
}

static u64 sym_to_pa(const void *sym) {
    return high_va_to_pa((u64)(uintptr_t)sym);
}

// Returns the "kernel stack overflow" extinction message NAMING the guard
// region that contains `addr`, or NULL if `addr` is in no active guard.
// Four flavors: the boot CPU's _boot_stack guard (start.S), the per-secondary
// boot-stack guards (P5-secondary-stack-guard), the overflow stacks' guards, and
// the current thread's guard in the stack range, reached here only by a stray
// pointer: a thread whose SP is in its guard never gets this far (vectors.S
// el1h_sync). F4 (SMP soundness sweep, 2026-05-31):
// the message NAMES the flavor so a fault is never misattributed -- a
// secondary's (or current-thread's) wild-SP fault must not read as a
// "_boot_stack" overflow, which is exactly what left the F-B early-boot
// overflow ambiguous (the boot CPU provably cannot deepen its stack in that
// window, so a _boot_stack-named fault there had no constructible cause).
static const char *stack_guard_overflow_msg(u64 addr) {
    // Boot stack guard (PA range, then high-VA range).
    if (addr >= sym_to_pa(_boot_stack_guard) && addr < sym_to_pa(_boot_stack_bottom))
        return "kernel stack overflow (boot-stack guard)";
    if (addr >= (u64)(uintptr_t)_boot_stack_guard &&
        addr < (u64)(uintptr_t)_boot_stack_bottom)
        return "kernel stack overflow (boot-stack guard)";

    // Per-secondary boot-stack guard pages (high-VA, then PA). A secondary's
    // idle thread runs on its boot stack (it owns no per-thread kstack), so an
    // overflow OR a wild SP there lands in that slot's guard page.
    for (unsigned c = 0; c < DTB_MAX_CPUS - 1; c++) {
        u64 sg_va = (u64)(uintptr_t)&g_secondary_boot_stacks[c].guard[0];
        if (addr >= sg_va && addr < sg_va + SECONDARY_STACK_GUARD_SIZE)
            return "kernel stack overflow (secondary-stack guard)";
        u64 sg_pa = sym_to_pa(&g_secondary_boot_stacks[c].guard[0]);
        if (addr >= sg_pa && addr < sg_pa + SECONDARY_STACK_GUARD_SIZE)
            return "kernel stack overflow (secondary-stack guard)";
    }

    // #867: cpu0's idle thread (bootcpu_idle) runs on g_bootcpu_idle_stack (a
    // struct secondary_stack); an overflow or a wild SP lands in its leading
    // guard page, mapped no-access by build_page_tables (high-VA, then PA).
    {
        u64 ig_va = (u64)(uintptr_t)&g_bootcpu_idle_stack.guard[0];
        if (addr >= ig_va && addr < ig_va + SECONDARY_STACK_GUARD_SIZE)
            return "kernel stack overflow (bootcpu-idle guard)";
        u64 ig_pa = sym_to_pa(&g_bootcpu_idle_stack.guard[0]);
        if (addr >= ig_pa && addr < ig_pa + SECONDARY_STACK_GUARD_SIZE)
            return "kernel stack overflow (bootcpu-idle guard)";
    }

    // The overflow stacks' guard pages: what the dump running on one overran.
    for (unsigned c = 0; c < DTB_MAX_CPUS; c++) {
        u64 og_va = (u64)(uintptr_t)&g_overflow_stacks[c].guard[0];
        if (addr >= og_va && addr < og_va + SECONDARY_STACK_GUARD_SIZE)
            return "kernel stack overflow (overflow-stack guard)";
    }

    // Current thread's guard, in the stack range.
    struct Thread *t = current_thread();
    if (t && t->magic == THREAD_MAGIC && t->kstack_base) {
        u64 b = (u64)(uintptr_t)t->kstack_base;
        if (addr >= b && addr < b + THREAD_KSTACK_GUARD_SIZE)
            return "kernel stack overflow (current-thread kstack guard)";
    }
    return NULL;
}

// True iff `addr` falls inside the kernel image's permanent mappings
// (TEXT / RODATA / DATA / BSS). Used to recognize W^X violations.
//
// Three address forms hit the kernel image:
//   1. PA range — left over from any pre-MMU access (rare).
//   2. Kernel-image high VA — kaslr_kernel_high_base() + offset (TTBR1).
//   3. Direct-map alias — pa_to_kva(kernel_image_pa) (P3-Bca).
static bool addr_is_kernel_image(u64 addr) {
    u64 ks_pa = kaslr_kernel_pa_start();
    u64 ke_pa = kaslr_kernel_pa_end();
    if (addr >= ks_pa && addr < ke_pa) return true;

    u64 ks_va = (u64)(uintptr_t)_kernel_start;
    u64 ke_va = (u64)(uintptr_t)_kernel_end;
    if (addr >= ks_va && addr < ke_va) return true;

    u64 ks_kva = (u64)(uintptr_t)pa_to_kva(ks_pa);
    u64 ke_kva = (u64)(uintptr_t)pa_to_kva(ke_pa);
    return addr >= ks_kva && addr < ke_kva;
}

// =============================================================================
// arch_fault_handle — top-level dispatcher.
// =============================================================================

enum fault_result arch_fault_handle(const struct fault_info *fi) {
    // 1. Stack-guard recognition (kernel-mode only — user-mode faults
    //    don't have access to kernel stack pages anyway).
    //
    //    Per ARCH §28: kernel stack overflow is detected by mapping the
    //    lower N pages of every kstack as no-access (P3-Bca direct-map
    //    L3 entries). An overflow access lands in one of those pages
    //    and faults; FAR_EL1 is in the guard region.
    if (!fi->from_user) {
        // #806 re-entrancy guard. Every kernel-fault branch below extincts
        // (a kernel fault is fatal at v1.0). But the handler itself can fault:
        // stack_guard_overflow_msg dereferences current_thread() (TPIDR_EL1),
        // so a wild current_thread -- e.g. a context switch to a corrupted
        // Thread -- makes t->magic fault, re-entering here. Unguarded, that
        // recurses one KERNEL_ENTRY frame (288 B) per fault until the boot
        // stack crosses its guard, and the REAL bug masquerades as a
        // "boot-stack guard" overflow (the F-B/#806 saga: the apparent depth
        // is a recursion amplifier, not honest call depth -- normal boot-stack
        // high-water is ~4.5 KiB of 16 KiB). On re-entry, extinct NOW with the
        // nested FAR (the wild address), before re-running the faulting code.
        // Never cleared: a kernel fault is always fatal, so the CPU is dying
        // either way; the flag only has to survive long enough to break the
        // recursion. (The HALLS dump's own re-entrancy guard, HX-I1, catches a
        // further fault inside the dump.)
        // Clamp a wild MPIDR onto slot 0 (mirrors halls_cpu) rather than
        // skipping -- so the guard stays LIVE under a corrupt Aff0 instead
        // of silently disabling itself in exactly the scenario it exists for.
        unsigned cpu = smp_cpu_idx_self();
        if (cpu >= DTB_MAX_CPUS) cpu = 0;
        if (g_in_kernel_fault[cpu]) {
            extinction_with_addr("recursive kernel fault (handler re-entered)",
                                 (uintptr_t)fi->vaddr);
        }
        g_in_kernel_fault[cpu] = true;

        // F4: name the guard flavor (boot / secondary / current-thread kstack)
        // so the fault is never misattributed. FAR_EL1 (fi->vaddr) shows where
        // the access landed; the flavor names which stack's guard it is. NB:
        // a "boot-stack guard" hit is NOT proof of honest boot-CPU depth -- a
        // recursive handler fault (above) descends the boot stack too; #806's
        // re-entrancy guard fires first so that case extincts honestly.
        const char *ovf = stack_guard_overflow_msg(fi->vaddr);
        if (ovf) extinction_with_addr(ovf, (uintptr_t)fi->vaddr);
    }

    // 2. W^X violation on the kernel image (kernel-mode only).
    //
    //    Per ARCH §28 I-12: every page is writable XOR executable. The
    //    PTE_KERN_TEXT bits enforce this at PTE construction; the MMU
    //    raises a permission fault on violation. Recognized when FSC
    //    indicates permission AND FAR is in the kernel image.
    if (!fi->from_user && fi->is_permission && addr_is_kernel_image(fi->vaddr)) {
        extinction_with_addr("PTE violates W^X (kernel image)",
                             (uintptr_t)fi->vaddr);
    }

    // 3. Translation fault (kernel-mode).
    //
    //    Kernel code touched a non-mapped VA. At v1.0 this is always a
    //    bug — the kernel maps every region it uses (direct map, vmalloc,
    //    kernel image). After P3-Bda retired TTBR0 identity, a stray
    //    PA-as-VA-via-TTBR0 access faults here. Extincts with the FAR
    //    so the operator can identify the address.
    if (!fi->from_user && fi->is_translation) {
        extinction_with_addr("unhandled kernel translation fault",
                             (uintptr_t)fi->vaddr);
    }

    // 4. Permission fault (kernel-mode, not in kernel image).
    //
    //    A permission fault outside the kernel image — e.g., kernel code
    //    wrote to a page mapped RO that isn't kernel image. Currently
    //    only direct-map RO regions could trigger this (P3-Bb-hardening:
    //    direct-map alias of .text is RO+XN). Extincts.
    if (!fi->from_user && fi->is_permission) {
        extinction_with_addr("unhandled kernel permission fault",
                             (uintptr_t)fi->vaddr);
    }

    // 5. Access-flag fault (kernel-mode).
    //
    //    FEAT_HAFDBS hardware access flag. At v1.0 PTE_AF is set eagerly
    //    by the PTE constructors so this shouldn't fire. If it does,
    //    something built a PTE without PTE_AF — bug.
    if (!fi->from_user && fi->is_access_flag) {
        extinction_with_addr("unhandled kernel access-flag fault",
                             (uintptr_t)fi->vaddr);
    }

    // 5.5. Alignment fault (kernel-mode). An unaligned access to Device
    //      memory always takes one, and before the MMU every access is to
    //      Device memory: a misaligned field read in pre-MMU C lands here.
    if (!fi->from_user && fi->is_alignment) {
        extinction_with_addr("unhandled kernel alignment fault",
                             (uintptr_t)fi->vaddr);
    }

    // 6. User-mode fault — demand paging via the VMA tree (P3-Dc).
    //
    //    Routes through `userland_demand_page` which performs vma_lookup,
    //    permission check, BURROW resolution, and PTE install. Returns
    //    FAULT_HANDLED on success → ERET resumes. Returns
    //    FAULT_UNHANDLED_USER if no VMA covers vaddr / permission denied
    //    / sub-table OOM — caller (exception.c) terminates the Proc via
    //    proc_fault_terminate + a snare:* note (ERRORS.md; the v1.0
    //    extinction policy was retired by P6 hardening #3a).
    //
    //    This is the live production demand-page path (every EL0 first
    //    touch lands here); tests additionally drive `userland_demand_page`
    //    directly with a synthetic fault_info + manually-constructed Proc.
    if (fi->from_user) {
        struct Thread *t = current_thread();
        if (!t || t->magic != THREAD_MAGIC) return FAULT_UNHANDLED_USER;
        if (!t->proc || t->proc->magic != PROC_MAGIC) return FAULT_UNHANDLED_USER;
        return userland_demand_page(t->proc, fi);
    }

    // 7. Catch-all.
    extinction_with_addr("unclassified kernel fault (ESR)",
                         (uintptr_t)fi->esr);
}

// =============================================================================
// P3-Dc: userland_demand_page — VMA → BURROW → PTE install pipeline.
// =============================================================================

// REVENANT R-2: the FILE-fault "needs a page-in" request. demand_page_locked
// fills this (under as->lock) on a BURROW_TYPE_FILE miss -- the page is not yet
// resident -- so userland_demand_page can do the BLOCKING dev->read OUTSIDE
// as->lock (a spinlock cannot be held across a 9P round-trip), then re-acquire
// + re-validate + install-once. `burrow` is PINNED via burrow_ref here so it
// (and its SLUB address) cannot be freed/reused while we sleep on the read --
// the slow path drops that ref OUTSIDE as->lock (the last unref's spoor_clunk
// may sleep). This makes the post-read re-validation UAF- and ABA-safe.
struct file_fault_req {
    bool           needed;       // a FILE miss occurred -> run the slow path
    struct Burrow *burrow;       // the FILE Burrow, pinned (burrow_ref) across the read
    struct Spoor  *spoor;        // the pinned backing Chan to dev->read
    u64            file_offset;  // byte offset in the backing file for this page
    u64            page_va;      // page-aligned fault VA (the PTE target)
    size_t         slot;         // page index within the Burrow's pagemap
    bool           exec;         // the Burrow's exec class -> I-cache sync the page-in
    bool           no_page_in;   // in: the faulter holds a counted lock, so a miss refuses
};

// Votes 118 + 119: a space that has become the payer of `v`, vma's Burrow (it
// minted into a lapsed record), gets back what it paid for single leaves of it,
// before another is decided. A no-op for a Burrow without a record, and for a
// space that pays already or does not. Caller holds p->as->lock.
static void payer_adopt_if_due(struct Proc *p, struct Vma *vma, struct Burrow *v) {
    if (!vma_pays(vma) && burrow_payer_is(v, p->as)) vma_payer_adopt_in(p->as, vma);
}

// Locked core. Caller validated p and holds p->as->lock across the whole
// lookup -> burrow-resolve -> PTE-install sequence (see userland_demand_page).
// On a BURROW_TYPE_FILE miss the page is not resident: this fills *freq (a
// caller-zeroed request), pins the Burrow, and returns -- userland_demand_page
// then runs the slow path (read OUTSIDE the lock). freq->needed disambiguates a
// FILE-miss (run the slow path; the returned value is ignored) from a genuine
// failure (FAULT_UNHANDLED_USER) or a non-FILE / FILE-resident-hit fast install
// (FAULT_HANDLED).
// Copy one whole page between two PAGE-ALIGNED kernel addresses, as u64 words --
// the freestanding kernel links no memcpy symbol, and page-base alignment makes
// the word copy safe. PAGE_SIZE (4 KiB) / 8 = 512 stores.
//
// Hoisted above demand_page_locked (and renamed off its original `revenant_`
// prefix) at LINEAGE L-4b, when the copy-on-write break became its second caller:
// it is a plain page copy, not REVENANT's, and a name claiming otherwise would
// read as COW reaching into the file-paging arc for something.
static inline void copy_page_words(void *dst, const void *src) {
    u64 *d = (u64 *)dst;
    const u64 *s = (const u64 *)src;
    for (size_t w = 0; w < PAGE_SIZE / sizeof(u64); w++)
        d[w] = s[w];
}

// A page for a touch, zeroed: charged and allocated here, or with `stock` from a commit's
// (mm/phys.h). `own` and the way back as there; the way back is for one that is still zero.
static struct page *touch_page_new(struct Proc *p, struct user_stock *stock, bool own) {
    if (stock) return user_stock_take(stock, own);
    if (own && !proc_page_charge(p, 1)) return NULL;
    struct page *pg = alloc_user_pages(0, KP_ZERO, proc_resource_exempt(p));
    if (!pg && own) proc_page_uncharge(p, 1);
    return pg;
}

static void touch_page_back(struct Proc *p, struct user_stock *stock, struct page *pg) {
    if (stock) { user_stock_put(stock, pg, true); return; }
    free_pages(pg, 0);
    proc_page_uncharge(p, 1);
}

// The touch `fi` of the mapping it falls in. `stock` is a commit's, or NULL.
static enum fault_result demand_vma_locked(struct Proc *p, struct Vma *vma,
                                           const struct fault_info *fi,
                                           struct file_fault_req *freq,
                                           struct user_stock *stock) {
    // 2. Permission check vs fault type.
    //    - Write fault → VMA must permit WRITE.
    //    - Instruction fault → VMA must permit EXEC.
    //    - Read fault → VMA must permit READ (any of R / RW / RX).
    if (fi->is_write && !(vma->prot & VMA_PROT_WRITE)) {
        return FAULT_UNHANDLED_USER;
    }
    if (fi->is_instruction && !(vma->prot & VMA_PROT_EXEC)) {
        return FAULT_UNHANDLED_USER;
    }
    if (!fi->is_write && !fi->is_instruction &&
        !(vma->prot & VMA_PROT_READ)) {
        return FAULT_UNHANDLED_USER;
    }

    // 2b. Already resolved by a peer. This fault was decoded before as->lock
    //     was taken; a sibling faulter of the same address space may have
    //     installed a leaf that admits the access while it waited. The
    //     idempotent install covers the identical re-install, but not the
    //     read that queued behind a copy-on-write BREAK: the break leaves a
    //     WRITABLE leaf and the read arm asks for a read-only one -- a
    //     mismatch the install refuses, and the Proc was terminated for
    //     reading a page it holds (B-1a' audit F13). Whatever leaf admits the
    //     access IS the answer -- nothing charged, nothing installed, the
    //     instruction retried -- for every arm, so no arm can narrow itself
    //     into a refusal. The replace's break-before-make gap lands here too:
    //     a read that faulted between the invalid write and the new leaf
    //     finds the new leaf.
    if (mmu_user_pte_admits(p->as, fi->vaddr & ~(PAGE_SIZE - 1),
                            fi->is_write, fi->is_instruction))
        return FAULT_HANDLED;

    // 3. Resolve the BURROW offset for the page covering fi->vaddr.
    u64 page_va        = fi->vaddr & ~(PAGE_SIZE - 1);
    u64 in_vma_offset  = page_va - vma->vaddr_start;
    u64 burrow_byte_off   = vma->burrow_offset + in_vma_offset;

    if (!vma->burrow)                       return FAULT_UNHANDLED_USER;
    if (vma->burrow->magic != VMO_MAGIC)    return FAULT_UNHANDLED_USER;
    if (burrow_byte_off >= vma->burrow->size)  return FAULT_UNHANDLED_USER;

    // 4. Resolve to a backing PA. P4-Ic2 + P4-Ic5b1b: dispatch on burrow type.
    //    - BURROW_TYPE_ANON: pages is the head of a contiguous alloc_pages
    //      chunk; page i is at page_to_pa(pages) + i * PAGE_SIZE.
    //      PTE attrs are MAIR_IDX_NORMAL_WB (cacheable RAM).
    //    - BURROW_TYPE_MMIO: pa is the device PA (page-aligned, fixed);
    //      page i is at burrow->pa + i * PAGE_SIZE.
    //      PTE attrs are MAIR_IDX_DEVICE (nGnRnE).
    //    - BURROW_TYPE_DMA (P4-Ic5b1b): the backing is the pinned skein owned
    //      by the underlying KObj_DMA — one contiguous run for plain DMA, N
    //      for a large weave — so page i resolves through kobj_dma_pa_at
    //      rather than off a single burrow->pa (which is 0 for a DMA Burrow
    //      precisely so nothing can read it as a base). PTE attrs are
    //      MAIR_IDX_NORMAL_WB (cacheable RAM) — DMA buffers are
    //      coherent on QEMU virt's VirtIO transports, so the CPU writes
    //      with normal cache attributes and the device sees the same
    //      bytes via snoop. Hardware that requires uncached DMA buffers
    //      (Phase 5+ real platforms) will introduce a flag at create
    //      time to select Device attrs.
    paddr_t page_pa;
    u32     mair_idx;   // MAIR_IDX_* per burrow type; NORMAL_NC for HOSTMEM (V-2)
    // LINEAGE L-4b: what step 5 actually installs. Defaults to the VMA's own prot
    // and is narrowed by exactly one arm -- a read fault on a COW-shared page,
    // which must land READ-ONLY so the next write comes back here to break. The
    // VMA keeps VMA_PROT_WRITE throughout (see vma.h), so it is the PTE alone that
    // carries the copy-on-write restriction.
    u32     install_prot = vma->prot;
    // B-1a' audit F9: the copy-on-write break lands on a VA that is very likely
    // already mapped read-only (the read that preceded the write installed
    // it), and both break outcomes change the leaf -- the copy its PA, the
    // take-in-place its permission bits. The write arm sets this so step 5
    // REPLACES the leaf in place (break-before-make on the entry) instead of
    // the install refusing the mismatch; the tables stay where they are.
    bool    cow_replace  = false;
    // B-1a' audit F12: the page a copy-on-write COPY replaced, whose share is
    // released only after step 5 -- while this space's own read-only leaf can
    // still translate to it, that share is what keeps the other holder from
    // taking the page in place (and writing into what this space still reads,
    // I-44) or from exiting and freeing it under a live leaf (I-13).
    struct page *cow_release = NULL;
    switch (vma->burrow->type) {
    case BURROW_TYPE_ANON:
        if (!vma->burrow->pages)            return FAULT_UNHANDLED_USER;
        page_pa = page_to_pa(vma->burrow->pages) +
                  (burrow_byte_off & ~(u64)(PAGE_SIZE - 1));
        mair_idx = MAIR_IDX_NORMAL_WB;
        break;
    case BURROW_TYPE_MMIO:
        if (!vma->burrow->kobj_mmio)        return FAULT_UNHANDLED_USER;
        page_pa = vma->burrow->pa +
                  (burrow_byte_off & ~(u64)(PAGE_SIZE - 1));
        mair_idx = MAIR_IDX_DEVICE;
        break;
    case BURROW_TYPE_DMA:
        if (!vma->burrow->kobj_dma)         return FAULT_UNHANDLED_USER;
        // WEAVE-SKEIN: the backing is a LIST of contiguous runs, so the page
        // is resolved through the skein rather than by adding an offset to a
        // single base. kobj_dma_pa_at handles nblk == 1 (plain DMA, and any
        // weave that fits one block) as the same division, so there is no
        // separate contiguous arm here that could drift. A 0 return is
        // out-of-range or a malformed skein -- fail the fault rather than
        // install a PTE to a page this object does not own.
        page_pa = kobj_dma_pa_at(vma->burrow->kobj_dma,
                                 burrow_byte_off & ~(u64)(PAGE_SIZE - 1));
        if (page_pa == 0)                   return FAULT_UNHANDLED_USER;
        mair_idx = MAIR_IDX_NORMAL_WB;
        break;
    case BURROW_TYPE_HOSTMEM:
        // V-2: a subrange of a PCI hostmem BAR. Physical backing like MMIO/DMA
        // (pa + page offset), but the attribute is the create-time host-dictated
        // MAIR index (NORMAL_WB for CACHED, NORMAL_NC for WC) rather than a fixed
        // Device/WB choice. kobj_pci non-NULL is the liveness guard.
        if (!vma->burrow->kobj_pci)         return FAULT_UNHANDLED_USER;
        page_pa = vma->burrow->pa +
                  (burrow_byte_off & ~(u64)(PAGE_SIZE - 1));
        mair_idx = vma->burrow->hostmem_mair;
        break;
    case BURROW_TYPE_FILE: {
        // REVENANT R-2 / I-36: the page comes from the sparse pagemap,
        // demand-read from the pinned backing Spoor. Slot index within the
        // segment (burrow_byte_off < size was checked above, so slot is in range).
        struct Burrow *v = vma->burrow;
        size_t slot = (burrow_byte_off & ~(u64)(PAGE_SIZE - 1)) / PAGE_SIZE;
        spin_lock(&v->lock);            // as->lock -> v->lock (the established order)
        struct page *resident = pagemap_get(&v->pm, slot);
        spin_unlock(&v->lock);
        if (resident) {
            // Fast path: resident hit. Each FILE slot is its own order-0 page,
            // so page_pa is the slot page's PA (no contiguous-chunk offset).
            page_pa = page_to_pa(resident);
            mair_idx = MAIR_IDX_NORMAL_WB;
            // The mapping is this space's (audit F8) -- unless it is a payer
            // mapping of a private image, whose mint paid (vote 118).
            payer_adopt_if_due(p, vma, v);
            break;                      // -> step-5 PTE install (R+X for text)
        }
        // A miss sleeps (the read, and the pin's last unref), and nothing past
        // the EXITING commit may sleep (ARCH 7.3.1, seam-exiting-tails-never-
        // sleep): the exit's clear-child-tid store runs after the commit, so a
        // fault it takes here fails the store clean, as an unmapped tidptr
        // does. Refused before the pin, so nothing is left to unref.
        struct Thread *ft = current_thread();
        if (ft && ft->state != THREAD_RUNNING) return FAULT_UNHANDLED_USER;
        // Nor may a kernel access that holds a counted lock wait for the read:
        // sched() refuses it, and EL0 can land a load there with a MAP_FIXED that
        // beats it. The access takes its uaccess fixup, and its caller decides.
        if (freq->no_page_in) return FAULT_UNHANDLED_USER;
        // Miss: pin the Burrow across the lockless read (so freq->burrow cannot
        // be freed/ABA'd while we sleep -- the VMA holds a mapping ref so the
        // Burrow is alive NOW, making burrow_ref safe). file_demand_page_slow
        // drops this ref OUTSIDE as->lock. Lock order as->lock -> v->lock
        // (burrow_ref takes v->lock internally).
        burrow_ref(v);
        freq->needed      = true;
        freq->burrow      = v;
        freq->spoor       = v->spoor;
        freq->file_offset = v->file_offset + (burrow_byte_off & ~(u64)(PAGE_SIZE - 1));
        freq->page_va     = page_va;
        freq->slot        = slot;
        // The Burrow's class, not this mapping's prot: an R piece cut from an
        // RX mapping fills pages the RX piece (or another Proc) executes.
        freq->exec        = v->file_exec;
        return FAULT_UNHANDLED_USER;    // ignored by the caller (freq->needed set)
    }
    case BURROW_TYPE_ANON_LAZY:
    case BURROW_TYPE_CODE: {
        // I-42 (CL-7k, B-2a): a CODE Burrow resolves exactly like ANON_LAZY --
        // same sparse pagemap, same demand-zero commit, same Normal-WB attrs. It
        // shares this arm BECAUSE it must: both aliases of a code region fault
        // through here, the first touch through EITHER commits the page once
        // (charged once), and each alias installs its leaf at its OWN vma->prot
        // (RW for the writer, RX for the exec alias). No PTE is ever W AND X
        // because no VMA is: vma_alloc refuses the pair, and this arm adds no
        // code-specific install that could bypass it (make_user_pte_l3's own
        // check is a backstop that extincts, not the gate). A CODE mapping is
        // never VMA_FLAG_COW (addrspace_clone refuses CODE), so the copy-on-write
        // branch below is ANON_LAZY's alone.
        //
        // Overcommit / I-32 (ARCH §6.5; SYS_BURROW_ATTACH_LAZY): demand-ZERO. The
        // page is allocated, zero-filled, and installed RW/XN on first touch. The
        // structural twin of the FILE arm but SIMPLER -- no backing read, so the
        // whole fill runs under the already-held as->lock (alloc_pages under as->lock
        // is the established order: SYS_BURROW_ATTACH holds as->lock across
        // burrow_create_anon -> alloc_pages). No slow path, no pin, no
        // death-interruptible read.
        struct Burrow *v = vma->burrow;
        size_t slot = (burrow_byte_off & ~(u64)(PAGE_SIZE - 1)) / PAGE_SIZE;

        spin_lock(&v->lock);            // as->lock -> v->lock (the established order)
        struct page *resident = pagemap_get(&v->pm, slot);
        spin_unlock(&v->lock);
        if (resident) {
            // Resident hit (a re-fault, or a sibling faulter filled it): the page was
            // charged when it was allocated -- do NOT charge again.
            mair_idx = MAIR_IDX_NORMAL_WB;

            // LINEAGE L-4b: the copy-on-write break. Reached only through a VMA
            // addrspace_clone flagged, so a mapping that never forked runs the
            // original path below byte-for-byte.
            if (vma->flags & VMA_FLAG_COW) {
                if (!fi->is_write) {
                    // A READ of a possibly-shared page. Map it, but READ-ONLY, so
                    // the write that follows faults back here instead of landing
                    // in a page the other address space can see. (Mapping it
                    // writable "because the VMA says writable" is precisely the
                    // I-44 violation.)
                    page_pa      = page_to_pa(resident);
                    install_prot = vma->prot & ~VMA_PROT_WRITE;
                    break;              // -> step-5 PTE install, read-only
                }

                // A WRITE. Either break outcome changes the leaf the read
                // installed -- the copy its PA, the take-in-place its
                // permission bits -- so step 5 REPLACES it in place instead of
                // the install refusing the mismatch (B-1a' audit F9: the
                // uninstall that used to run here freed the leaf's tables and
                // the re-install re-allocated them, a pool-edge kill for a
                // page the space already held). Nothing is mapped on the
                // first touch (addrspace_clone's clear took the leaf and kept
                // its table); the replace is then a plain install.
                cow_replace = true;

                // cow_page_break_is_sole is the whole decision, taken as one step
                // under the global COW lock -- splitting it is what
                // cow.tla::BUGGY_BREAK_UNLOCKED models, where two sharers each
                // observe themselves alone.
                if (!cow_page_break_is_sole(resident)) {
                    // Someone else still holds this page: copy it.
                    //
                    // Our own share stays HELD across the alloc and the copy, and
                    // that retained share IS the pin -- it is what stops a
                    // concurrent exit in the other address space from driving the
                    // count to zero and freeing the page we are reading from
                    // (cow.tla::BUGGY_TEARDOWN_NO_PIN).
struct page *priv = touch_page_new(p, stock, false);
                    if (!priv) return FAULT_UNHANDLED_USER;  // graceful per-Proc OOM

                    copy_page_words((void *)pa_to_kva(page_to_pa(priv)),
                                       (void *)pa_to_kva(page_to_pa(resident)));

                    // ESTABLISH before the page is reachable (entry site 3 of 3 --
                    // page.h's contract; a page fresh from the buddy carries its
                    // last owner's count).
                    cow_page_set_sole(priv);

if (!burrow_lazy_swap_slot(v, slot, resident, priv)) {
                        // The slot changed under us. Unreachable at v1.0: an
                        // ANON_LAZY Burrow has exactly one mapping in exactly one
                        // address space (burrow.h), and we hold that address
                        // space's lock. Bail the same way the arm's other
                        // impossible-shape-change does -- a per-Proc terminate,
                        // never a box extinction. `priv` never reached a slot, so
                        // it is freed directly rather than through a put.
                        free_pages(priv, 0);
                        return FAULT_UNHANDLED_USER;
                    }

                    // The copy is done and `priv` holds the slot, but the pin is
                    // NOT done: until step 5 replaces it, this space's own
                    // read-only leaf (the read that preceded the write installed
                    // it) still translates to the original, and a sibling thread
                    // reads through it without faulting. Released here, the
                    // other holder would be sole -- free to take the page in
                    // place and write into what this space can still see, or to
                    // exit and free it under a live leaf. The share is put after
                    // the replace (B-1a' audit F12; the old flow's uninstall
                    // before the decide was what made an early put safe).
                    cow_release = resident;

                    // No I-32 charge: one mapped page became one mapped page. The
                    // child was charged for this page at fork (addrspace_clone),
                    // which is what makes the break itself unable to fail on the
                    // cap -- the accounting was done where it could still be
                    // reported.
                    page_pa = page_to_pa(priv);
                    break;              // -> step-5 install, writable (vma->prot)
                }
                // Sole holder: take the page in place. No copy, no count change --
                // the count already says exactly one holder, and taking it leaves
                // exactly one holder. Safe against a concurrent fork because only
                // a HOLDER can fork this mapping, we are the only holder, and we
                // are here. Falls through to a writable install, so the repeated
                // write does not fault again.
            }

            page_pa = page_to_pa(resident);
            break;                      // -> step-5 PTE install
        }

        // Miss: charge the I-32 page_count BEFORE the alloc so page_count == true RSS
        // and a cap-hit frees nothing. An over-budget commit on a non-TCB Proc
        // fails the fault here -> the caller proc_fault_terminates (graceful OOM,
        // never a box extinction -- I-32; the same backstop the eager attach gives at
        // attach time, moved to fault time for the free reservation).
        // The page itself is the user pool's charge (alloc_user_pages): the
        // machine-wide bound is decided at the allocation and returns at the free.
        // A commit's page has both charges already.
        struct page *newpg = touch_page_new(p, stock, true);
        if (!newpg) return FAULT_UNHANDLED_USER;
        // LINEAGE L-4b: entry site 2 of 3. ESTABLISH the COW share while newpg
        // is still private to this fault -- a page fresh from the buddy carries
        // its previous owner's count, and the two paths below that free newpg
        // do so WITHOUT a cow_page_put precisely because it never reached a
        // slot. (page.h states the contract; cow.h says why it is not inherited.)
        cow_page_set_sole(newpg);

        // I-42 (CL-7k-3 audit F1, moved to the commit by B-2a): invalidate the
        // I-cache over a CODE page BEFORE any leaf can name it. KP_ZERO zeroes
        // memory, not the I-cache, and nothing on the free path does any cache
        // maintenance, so a recycled page can still hold I-cache lines of a
        // previous owner's instructions; an exec-alias fetch of a page the Proc
        // never published would run them instead of the UDF #0 that zeroes
        // promise. Here, while the page is private to this fault, is the one
        // point both aliases' installs come after.
        if (v->type == BURROW_TYPE_CODE)
            arch_icache_sync_range(pa_to_kva(page_to_pa(newpg)), PAGE_SIZE);

        // Install-once into the slot. Under as->lock (held by the caller across
        // the whole demand_page_locked) no sibling faulter of this address space
        // can touch the map -- they serialize on as->lock -- so the slot is still
        // empty here. The install's own re-check + loser-free is the audited
        // FILE-arm install-once shape, defensive here: the loser branch is
        // unreachable for a Burrow one address space maps (shared anonymous
        // memory has its own arm below, where it is live). B-1a': the install
        // also allocates the map's missing nodes -- outside v->lock, charged to
        // this address space BEFORE they are allocated -- so a cap hit or a
        // node OOM installs nothing and takes the same graceful per-Proc
        // terminate as a refused page.
        struct page *winner = NULL;
        int irc = stock
            ? pagemap_install_from(&v->pm, &v->lock, slot, newpg, stock, &winner)
            : pagemap_install(&v->pm, &v->lock, slot, newpg, p->as,
                              proc_resource_exempt(p), &winner);
        if (irc < 0) {
            touch_page_back(p, stock, newpg);
            return FAULT_UNHANDLED_USER;    // node OOM / cap hit -> graceful per-Proc terminate
        }
        if (irc == 1) {
            touch_page_back(p, stock, newpg);   // a sibling won: back, with its charge, outside v->lock
        } else {
            winner = newpg;                 // we win -- the Burrow owns newpg now
        }
        page_pa = page_to_pa(winner);
        mair_idx = MAIR_IDX_NORMAL_WB;
        break;                              // -> step-5 PTE install at vma->prot
    }
    case BURROW_TYPE_ANON_SHARED: {
        // Votes 117 + 119 (ARCH 28 I-44 + I-32; specs/payer.tla): the
        // anonymous memory a fork shares. Demand-zero like ANON_LAZY, entirely
        // under the held as->lock (no slow path), but with three differences.
        // (1) It is never COW: a fork maps this Burrow itself, so a write lands
        // in the page every sharer sees, and the COW branch above is never
        // reached (no shared VMA carries VMA_FLAG_COW). (2) The page, and any
        // node its slot's path lacks, is paid by the Burrow's payer record,
        // not by the faulter: the mint is charged to the payer (the creating
        // space; after its death, the next minting faulter, which takes the
        // residency over), and a leaf costs
        // one page only in a space that is not the payer (step 5). (3) Sharers
        // in OTHER address spaces fault the same slot under their OWN
        // as->lock, so the install's loser branch is live here: the loser
        // frees its page and refunds its mint to whoever pays now.
        struct Burrow *v = vma->burrow;
        size_t slot = (burrow_byte_off & ~(u64)(PAGE_SIZE - 1)) / PAGE_SIZE;
        bool exempt = proc_resource_exempt(p);

        spin_lock(&v->lock);            // as->lock -> v->lock (the established order)
        struct page *resident = pagemap_get(&v->pm, slot);
        spin_unlock(&v->lock);
        if (resident) {
            // A page lives until the Burrow does (I-7: no path releases one
            // while any space maps the Burrow), so the hit may use it outside
            // v->lock. A space that took the record over turns its mappings
            // into payer mappings before this leaf is decided.
            payer_adopt_if_due(p, vma, v);
        } else {
            // The charge BEFORE the page, so a cap hit allocates nothing; a
            // hand-over this charge made is adopted before anything below can
            // bail (the FILE fill's order).
            if (!burrow_mint_charge(v, p->as, exempt, 1))
                return FAULT_UNHANDLED_USER;    // the payer has no headroom
            payer_adopt_if_due(p, vma, v);
            // The pool charge is the requesting account's (alloc_user_pages;
            // SHARED-MEMORY-ACCOUNTING 3), whoever the record charges.
            struct page *newpg = alloc_user_pages(0, KP_ZERO, exempt);
            if (!newpg) {
                burrow_mint_refund(v, 1);
                return FAULT_UNHANDLED_USER;    // OOM -> graceful per-Proc terminate
            }
#ifdef KERNEL_TESTS
            if (g_shared_mint_probe_for_test)
                g_shared_mint_probe_for_test(p, v, slot);
#endif
            // The nodes the slot's path lacks are charged through the record
            // like the page (vote 121): the map outlives any one sharer, so
            // it is the payer that holds them.
            int irc = burrow_record_install(v, p->as, slot, newpg, exempt, &resident);
            // That charge can make the hand-over too: the payer's space died
            // on another CPU after the mint's charge. Adopt before any exit,
            // as after the mint's.
            payer_adopt_if_due(p, vma, v);
            if (irc < 0) {
                free_pages(newpg, 0);
                burrow_mint_refund(v, 1);
                return FAULT_UNHANDLED_USER;    // node OOM -> graceful per-Proc terminate
            }
            if (irc == 1) {
                // Another sharer won the slot: its page is the one every
                // sharer sees; ours never reached a slot, so a plain free.
                free_pages(newpg, 0);
                burrow_mint_refund(v, 1);
            } else {
                resident = newpg;
            }
        }
        page_pa       = page_to_pa(resident);
        mair_idx      = MAIR_IDX_NORMAL_WB;
        break;                              // -> step-5 PTE install at vma->prot
    }
    case BURROW_TYPE_WATERHOLE: {
        // Every leaf is there when the call that maps it returns (burrow_fill_waterhole),
        // and step 2b answers an access that finds it. An unmap takes them out ahead of its
        // hold, but for one in each table (leaves_go_in): so one that is touched in between
        // comes back into a table that is there, and needs no memory.
        struct Burrow *v = vma->burrow;
        spin_lock(&v->lock);
        struct page *there = pagemap_get(&v->pm, (size_t)(burrow_byte_off / PAGE_SIZE));
        spin_unlock(&v->lock);
        if (!there) extinction("a waterhole with a page missing");
        page_pa  = page_to_pa(there);
        mair_idx = MAIR_IDX_NORMAL_WB;
        break;
    }
    case BURROW_TYPE_INVALID:
    default:
        return FAULT_UNHANDLED_USER;
    }

    // 5. Install the leaf PTE in the per-Proc TTBR0 tree. The asid arg is
    // vestigial (the install does an all-ASID `tlbi vaae1is`); pass 0 -- the
    // Proc's rolling ASID is resolved at context switch, not here (RW-1 B-F1).
    // B-1a' audit F8, votes 117 + 119: a FILE or shared anonymous mapping is
    // charged to its holder per leaf (vma_leaf_charge_in); a leaf already there
    // (rc 1: a sibling thread's) was paid for by its install, so this charge goes
    // back. Audit F9: the copy-on-write break replaces in place.
    if (!vma_leaf_charge_in(p->as, vma, proc_resource_exempt(p)))
        return FAULT_UNHANDLED_USER;
#ifdef KERNEL_TESTS
    // The F12 witness fires at the last instant the original's share must
    // still be held: the leaf write is next (audit F20).
    if (cow_release && g_cow_copy_probe_for_test)
        g_cow_copy_probe_for_test(p, cow_release);
#endif
    int rc = cow_replace
           ? mmu_replace_user_pte_attr(p->as, stock, proc_resource_exempt(p),
                                       page_va, page_pa, install_prot, mair_idx)
           : mmu_install_user_pte_attr(p->as, stock, proc_resource_exempt(p),
                                       page_va, page_pa, install_prot, mair_idx);
    if (rc != 0) vma_leaves_refund_in(p->as, vma, 1);
    // B-1a' audit F12: the copy's original is released only now, when no leaf
    // of this space can translate to it (on a failed replace too: the Proc
    // dies, and the share must not leak). If that was the last share (the
    // other holder exited mid-break) the page is ours to free.
    if (cow_release && cow_page_put(cow_release))
        free_pages(cow_release, 0);
    if (rc < 0)                          return FAULT_UNHANDLED_USER;

    return FAULT_HANDLED;
}

static enum fault_result demand_page_locked(struct Proc *p,
                                            const struct fault_info *fi,
                                            struct file_fault_req *freq) {
    // 1. VMA lookup.
    struct Vma *vma = vma_lookup(p, fi->vaddr);
    return vma ? demand_vma_locked(p, vma, fi, freq, NULL) : FAULT_UNHANDLED_USER;
}

bool userland_put_in(struct Proc *p, struct Vma *vma, u64 vaddr, struct user_stock *stock) {
    const struct fault_info fi = { .vaddr = vaddr, .is_write = true };
    struct file_fault_req none = { 0 };     // for a file's page, which `vma` has not
    return demand_vma_locked(p, vma, &fi, &none, stock) == FAULT_HANDLED;
}

// P3-Dc: userland_demand_page — VMA → BURROW → PTE install pipeline.
//
// P6 #713 root-cause fix (multi-thread-Proc SMP safety): serialize the whole
// lookup -> burrow-resolve -> PTE-install under p->as->lock. This completes
// the as->lock coverage the proc.h comment explicitly defers to "the
// pouch-threads sub-chunk ... the page-fault vma_lookup reader" -- which the
// threads lift never wired up. Pre-fix, the unlocked reader raced a sibling
// thread's SYS_BURROW_DETACH (vma_remove_in + free_pages, under as->lock): the
// walker could follow a half-unlinked list to a freed VMA and install a leaf
// PTE aliasing a buddy page already recycled into kernel (or another Proc's)
// memory -> a wild/kernel pointer in the faulting Proc's address space (the
// observed 0xffff.. fault). The same lock also serializes two concurrent
// faults that would otherwise race the intermediate page-table construction
// in mmu_install_user_pte (a table linked twice, or reclaimed under a peer's
// walk). Uncontended for
// single-thread Procs (the v1.0 common case). Lock order as->lock ->
// buddy_lock matches SYS_BURROW_ATTACH (as->lock held across
// burrow_create_anon -> alloc_pages), so no inversion.
// B-1a audit F1 (P1): the FILE slow path is the ONE fault arm whose admission
// (step 2 of demand_page_locked, against vma->prot) and whose install are
// separated by an unlock -- the page-in sleeps on the 9P read. A sibling
// thread's SYS_BURROW_PROTECT may lower the mapping in that window (the
// precheck admits FILE; a protect to none, sealed or not, is a guard), and the
// re-lookup below proves only that the GEOMETRY still matches: the same
// Burrow at the same slot answers yes for a piece protected to none.
// Installing at the CURRENT vma->prot would then put a leaf where a guard
// stands (before B-2b the encoder even read none as a user-READABLE RO
// leaf), and a fetch from a page lowered to R would get one it may not use,
// so no fault would ever run step 2 for it again. Re-run
// the admission for the recorded fault type against the prot as it reads NOW;
// a refusal installs nothing and returns FAULT_UNHANDLED_USER, exactly what
// the retry would answer (a read of a none page; an instruction fetch from a
// page lowered to R). The page-in itself is KEPT: the bytes are the Burrow's,
// prot-independent, and the geometry check already proved they belong in
// that slot. Both install paths carry their own call, as they carry their
// own copies of the geometry check.
static bool file_fault_still_admitted(const struct Vma *vma,
                                      const struct fault_info *fi) {
    if (fi->is_write)       return (vma->prot & VMA_PROT_WRITE) != 0;  // never for FILE
    if (fi->is_instruction) return (vma->prot & VMA_PROT_EXEC)  != 0;
    return (vma->prot & VMA_PROT_READ) != 0;
}

// REVENANT R-2 / I-36: file_install_locked -- the FILE slow-path tail, run
// under the RE-ACQUIRED p->as->lock. The Burrow is pinned (freq->burrow's
// burrow_ref, taken in demand_page_locked), so it cannot have been freed (nor
// its SLUB address reused) while we slept on the read; but the VMA itself may
// have been torn down (a sibling thread's SYS_BURROW_DETACH) or replaced, so
// re-lookup + re-validate it still maps the SAME pinned FILE Burrow. Then
// install-once under v->lock (a sibling faulter may have filled the slot during
// our read -- benign double-read; the loser frees its page) and install the R+X
// PTE. Does NOT drop the Burrow ref (the caller does, OUTSIDE as->lock). `newpg`
// is consumed on every path (stored into the slot, or freed).
static enum fault_result file_install_locked(struct Proc *p,
                                             const struct fault_info *fi,
                                             struct file_fault_req *freq,
                                             struct page *newpg) {
    struct Vma *vma = vma_lookup(p, fi->vaddr);
    if (!vma || vma->burrow != freq->burrow ||
        vma->burrow->magic != VMO_MAGIC ||
        vma->burrow->type != BURROW_TYPE_FILE) {
        // Raced a VMA teardown / remap while we read. The pinned Burrow is still
        // alive (our ref); it just no longer maps this VA. Drop our page; the
        // caller drops the pin. A re-fault re-resolves against the new state.
        free_pages(newpg, 0);
        return FAULT_UNHANDLED_USER;
    }
    struct Burrow *v = vma->burrow;
    // VERIFY the pre-sleep geometry still holds. The R-5 audit F2 filed this
    // cached-slot re-use as unreachable "unless a future path maps a FILE Burrow
    // at a chosen offset/VA" -- and DISTRO D-3's userspace file mmap IS that
    // path, on every count: it creates FILE Burrows from EL0, its MAP_FIXED
    // replacement SPLITS a FILE VMA (so a tail piece carries a non-zero
    // burrow_offset), and one Image-cached Burrow is reachable from several
    // address spaces at once. So the premise is retired, not merely re-argued.
    //
    // The re-validation above cannot substitute: it asks whether this VA still
    // maps the SAME Burrow, and a split VMA over that same Burrow answers yes.
    //
    // NOTE F2 prescribed "recompute slot from vma->burrow_offset ...", and that
    // remedy is WRONG -- it fixes the half of the problem that is visible from
    // here and silently worsens the other half. freq->file_offset was ALSO
    // derived from the pre-sleep geometry, and `newpg` already holds the bytes
    // read at it; recomputing only the index would file those stale bytes under
    // a FRESH slot number -- a correctly-indexed slot holding the wrong page,
    // which is the same corruption wearing a tidier address.
    //
    // The bytes and the index have to agree, and the only thing that guarantees
    // that is the mapping which produced them still being in place. So verify
    // and BAIL: a re-fault re-resolves everything against the new geometry,
    // which is exactly what the raced-teardown arm above already does.
    if (freq->page_va < vma->vaddr_start || freq->page_va >= vma->vaddr_end) {
        free_pages(newpg, 0);
        return FAULT_UNHANDLED_USER;     // the VA left this VMA while we slept
    }
    size_t slot_now = (size_t)((vma->burrow_offset +
                                (freq->page_va - vma->vaddr_start)) / PAGE_SIZE);
    if (slot_now != freq->slot) {
        free_pages(newpg, 0);
        return FAULT_UNHANDLED_USER;     // geometry moved -> our bytes are stale
    }

    // B-1a': the install-once takes v->lock itself and allocates the map's
    // missing nodes outside it, counted in the user pool like every user page;
    // a node OOM or a pool refusal installs nothing and the fault is refused
    // under the same per-Proc OOM policy as a page. A cached image's pages and
    // nodes are the system cache's, shared by every space that maps the file.
    // A private image's page is its payer's (vote 118): charged before the
    // slot can take it, and refunded if it does not end resident; and so are
    // the nodes its slot's path lacks (vote 124), all of them or none, through
    // the same record, so a payer short of them is refused as for the page.
    u32 minted = 0;
    if (v->payer_record) {
        minted = burrow_mint_charge(v, p->as, proc_resource_exempt(p), 1);
        if (!minted) {
            free_pages(newpg, 0);
            return FAULT_UNHANDLED_USER; // the payer has no headroom: refused as a leaf is
        }
#ifdef KERNEL_TESTS
        if (g_file_mint_probe_for_test) g_file_mint_probe_for_test(p, v);
#endif
    }
    struct page *resident = NULL;
    int irc = v->payer_record
        ? burrow_record_install(v, p->as, freq->slot, newpg, proc_resource_exempt(p), &resident)
        : pagemap_install(&v->pm, &v->lock, freq->slot, newpg, NULL,
                          proc_resource_exempt(p), &resident);
    // Either charge can make the hand-over: the page's, or the nodes' when the
    // payer's space died on another CPU after the page's. One adoption after
    // both, before any exit, turns this space's mappings into payer mappings
    // before any leaf of theirs is decided.
    if (v->payer_record) payer_adopt_if_due(p, vma, v);
    if (irc < 0) {
        free_pages(newpg, 0);
        burrow_mint_refund(v, minted);
        return FAULT_UNHANDLED_USER;     // the payer cannot cover the nodes, a node OOM, or a shape change
    }
    if (irc == 1) {
        free_pages(newpg, 0);            // a sibling faulter won: discard the loser's freshly-read page
        burrow_mint_refund(v, minted);
    } else {
        resident = newpg;                // we win -- the Burrow owns newpg now
    }

    // B-1a audit F1: the prot may have moved while we slept. The slot keeps
    // its page; no PTE is installed under a prot that never admitted this
    // fault (see file_fault_still_admitted).
    if (!file_fault_still_admitted(vma, fi)) return FAULT_UNHANDLED_USER;

    // Install the leaf PTE at vma->prot (R+X for text, never writable -- W^X
    // I-12 holds by construction). Each FILE slot is its own order-0 page, so
    // the PA is the slot page's PA (no contiguous-chunk offset). The asid arg
    // is vestigial (all-ASID tlbi); pass 0 (RW-1 B-F1).
    // B-1a' audit F8: the page is the system cache's, but the MAPPING is this
    // space's -- charged to the holder per leaf installed, like a COW-shared
    // page, and refunded per leaf cleared (vma_uninstall_range_in). A refused
    // charge installs nothing; a leaf a sibling already installed (rc 1) was
    // paid for by the sibling, so this charge goes back. A payer mapping of a
    // private image pays no leaf: its mint did (vote 118).
    if (!vma_leaf_charge_in(p->as, vma, proc_resource_exempt(p))) return FAULT_UNHANDLED_USER;
    int rc = mmu_install_user_pte(p->as, proc_resource_exempt(p), freq->page_va,
                                  page_to_pa(resident), vma->prot, /*device=*/false);
    if (rc != 0) {
        vma_leaves_refund_in(p->as, vma, 1);
        if (rc < 0) return FAULT_UNHANDLED_USER;
    }
    return FAULT_HANDLED;
}

// REVENANT R-2 / I-36: file_demand_page_single -- the proven single-page
// BURROW_TYPE_FILE fill, run with NO lock held (as->lock was released by
// userland_demand_page after demand_page_locked signalled the miss). Allocates a
// fresh zeroed page, reads ONE page from the pinned backing Spoor (BLOCKS on the
// 9P round-trip; #811-death-interruptible BY INHERITANCE from the dev9p read -- the
// read returns < 0, userland_demand_page answers FAULT_USER_DYING, and the dying
// thread ends at el0_return_die_check; no new wait/wake code), then re-acquires
// as->lock to install. Fail-closed: a read
// error -> FAULT_USER_BUS (snare:bus, I-36 condition 6), NEVER a silent zero-fill
// of executable text. This is ALSO the read-ahead FALLBACK -- file_demand_page_
// cluster degrades here on any staging/page alloc shortfall or a degenerate
// 1-page cluster. Does NOT drop the Burrow pin: the file_demand_page_slow entry
// drops it exactly once, OUTSIDE as->lock, after the fill returns.
static enum fault_result file_demand_page_single(struct Proc *p,
                                               const struct fault_info *fi,
                                               struct file_fault_req *freq) {
    enum fault_result r;

    struct page *newpg = alloc_user_pages_for(account_system_cache(), 0, KP_ZERO,
                                              proc_resource_exempt(p));
    if (!newpg) {
        r = FAULT_UNHANDLED_USER;        // OOM / pool refusal -> graceful per-Proc terminate
        goto out;
    }

    // Fill the page from the backing file. dev->read may legitimately short-return
    // for an interior page (a conforming 9P server's choice -- dev9p_read issues
    // ONE p9_client_read = ONE Tread and returns its count), so a SINGLE read could
    // leave the page tail KP_ZERO with file bytes MISSING -> a corrupt interior
    // text page. Loop until the page is full OR n == 0 (true EOF: the file's final
    // partial page, where the tail legitimately stays zero = the .bss-style fill).
    // This mirrors map_eager_from_file + exec_read_header, which loop for the same
    // reason. (R-5 audit SA-F1: the single-read version corrupted a Stratum-backed
    // binary's interior text on a partial Rread; devramfs reads full-count, so the
    // boot's /bin-bound binaries never tripped it.)
    void *kva = pa_to_kva(page_to_pa(newpg));
    if (!freq->spoor || !freq->spoor->dev || !freq->spoor->dev->read) {
        free_pages(newpg, 0);
        r = FAULT_USER_BUS;              // no backing read -> fail closed, never zero-fill
        goto out;
    }
    size_t got = 0;
    while (got < PAGE_SIZE) {
        long n = freq->spoor->dev->read(freq->spoor, (u8 *)kva + got,
                                        (long)(PAGE_SIZE - got),
                                        (s64)(freq->file_offset + got));
        if (n < 0) {
            free_pages(newpg, 0);
            r = FAULT_USER_BUS;          // page-in I/O error -> snare:bus (a death: FAULT_USER_DYING at the entry)
            goto out;
        }
        if (n == 0) break;               // EOF -> the tail stays zero (KP_ZERO)
        got += (size_t)n;
    }

    // REVENANT R-4 / I-36: the page was filled via the data path (dev->read);
    // an executable mapping (text) fetches it via the I-cache, which is not
    // coherent with the D-cache for instruction fetch on ARMv8. Clean to PoU +
    // invalidate the I-cache BEFORE the PTE is installed (the install below is
    // EL0's only reach to the page), or EL0 could fetch a stale line from a
    // prior occupant of this recycled PA -> wrong-instruction execution. The
    // race-loser's page (a sibling faulter won the slot) is discarded in
    // file_install_locked; whichever page backs the PTE was synced by ITS
    // creator, so every installed text page is coherent. A page of a Burrow
    // outside the exec class (R-only rodata since #45) skips the sync -- sound
    // because vma_args_ok refuses an executable mapping of such a Burrow and a
    // protect never adds X. The class, not the faulting mapping's prot, decides:
    // a protect can cut an exec-class mapping down to R, and a page that piece
    // fills is one the RX piece then executes (EXEC-LOAD-DESIGN, rodata).
    if (freq->exec)
        file_fill_sync(kva);

    spin_lock(&p->as->lock);
    r = file_install_locked(p, fi, freq, newpg);
    spin_unlock(&p->as->lock);

out:
    return r;
}

// REVENANT read-ahead (#343). A FILE page-in demand-reads 4 KiB per fault, and
// each 4 KiB 9P Tread lands in an 8 MiB Stratum extent that Stratum decrypts +
// Merkle-verifies WHOLE (the ~1000x amplification documented in stratum-fs
// run.c::cmd_read). Paging the toolchain (compile/asm/link ~28 MiB) that way is
// thousands of round-trips x per-extent decrypts -- ~400x slower than the host.
// Read-ahead batches the READ across a page cluster into one dev->read (one 9P
// round-trip, and -- with a window a good fraction of the extent -- far fewer
// decrypts), while the cheap PTE install stays per-fault: a cluster-mate's later
// touch hits the resident fast path (demand_page_locked FILE resident-hit) and
// installs its own PTE with no read. The Linux page-cache readahead model.
//
// The pagemap's slot semantics are UNCHANGED (each slot an independent order-0 page), so
// the free arm / decommit / install-once / resident-check are untouched -- the
// cluster path only batches the FILL. It is byte-identical to N sequential
// single-page reads (same offsets, same EOF-tail-stays-zero), preserves W^X (R+X
// install via vma->prot), I-cache-syncs each text page BEFORE any PTE backs it,
// is death-interruptible + fail-closed (a read error/death -> snare:bus, never a
// zero-filled text page), and is BEST-EFFORT: any alloc shortfall or a degenerate
// 1-page cluster degrades to file_demand_page_single -- read-ahead never fails a
// fault. The Burrow pin is held across the whole batched read (freq->burrow), and
// dropped once by the file_demand_page_slow entry.
#define REVENANT_READAHEAD_PAGES 64u    // 256 KiB cluster (vs a 4 KiB single page)
// Vote 124: a cluster never spans two pagemap leaves, so its read-ahead slots
// need no node the faulting slot's path did not (file_cluster_install_slot).
_Static_assert(PAGEMAP_NODE_ENTRIES % REVENANT_READAHEAD_PAGES == 0,
               "a read-ahead cluster lies inside one pagemap leaf");

// Install a filled cluster under the RE-ACQUIRED as->lock: re-validate the VMA
// still maps the SAME pinned FILE Burrow, install-once each cluster slot into
// the pagemap (a sibling faulter may have won a slot -- benign; the loser page is
// freed), then install ONLY the faulting slot's PTE (cluster-mates install on
// their own resident-hit faults). clpages[i] is NULL'd when the Burrow adopts it
// (winner) and left set when WE still own it (loser, or an early bail) so the
// caller frees exactly the un-adopted pages, OUTSIDE v->lock (mirrors the
// single-page loser-free discipline). Consumes every clpages[] entry on every
// path (adopted into a slot, or freed by the caller).
//
// The pre-sleep [cstart, cstart+ncluster) slot RANGE, and the file bytes read
// for it, are verified against the re-looked-up VMA by the SAME check the single
// path uses (see file_install_locked for why the premise that once made this
// free -- "a FILE Burrow has ONE fixed VMA at burrow_offset 0" -- is retired by
// DISTRO D-3, and why VERIFYING beats the recompute F2 prescribed).
//
// This path leans HARDER on the check than the single one: cstart determined
// which FILE BYTES were read as well as which slots receive them, so a moved
// geometry invalidates the cluster's whole contents at once. Since cstart is
// derived from freq->slot, re-proving freq->slot re-proves the range.
// One slot of a cluster: install `*pg` at slot `s` unless it is resident.
// Returns the slot's resident page (ours or a sibling's), or NULL on a node
// OOM or when the payer of a private image cannot take the page or the nodes
// its path lacks (then *spent, and the caller mints no more). An adopted page
// is taken from *pg; anything else stays there for the caller to free. Caller
// holds p->as->lock.
static struct page *file_cluster_install_slot(struct Proc *p, struct Burrow *v, size_t s,
                                              struct page **pg, bool *spent) {
    bool exempt = proc_resource_exempt(p);
    if (v->payer_record) {
        // A resident slot mints nothing, so it is charged nothing.
        spin_lock(&v->lock);
        struct page *have = pagemap_get(&v->pm, s);
        spin_unlock(&v->lock);
        if (have) return have;
        if (!burrow_mint_charge(v, p->as, exempt, 1)) { *spent = true; return NULL; }
#ifdef KERNEL_TESTS
        if (g_file_mint_probe_for_test) g_file_mint_probe_for_test(p, v);
#endif
    }
    // Vote 124: a private image's nodes go through its record like its pages.
    // Only the faulting slot can lack any: the window lies inside one aligned
    // REVENANT_READAHEAD_PAGES cluster, which divides a leaf's 512 slots, and
    // the faulting slot installs first, so a read-ahead slot finds its whole
    // path built. A refusal there would still end the read-ahead, never the
    // fault.
    struct page *winner = NULL;
    int irc = v->payer_record
        ? burrow_record_install(v, p->as, s, *pg, exempt, &winner)
        : pagemap_install(&v->pm, &v->lock, s, *pg, NULL, exempt, &winner);
    if (irc == 0) {
        winner = *pg;                    // we win -- the Burrow owns it now
        *pg = NULL;                      // adopted: the caller must not free it
        return winner;
    }
    if (v->payer_record) {
        burrow_mint_refund(v, 1);        // not minted after all
        if (irc < 0) *spent = true;      // the payer cannot cover the path, or a node OOM
    }
    return irc < 0 ? NULL : winner;      // irc 1: a sibling won; *pg stays a loser
}

static enum fault_result file_install_cluster_locked(struct Proc *p,
                                                     const struct fault_info *fi,
                                                     struct file_fault_req *freq,
                                                     size_t cstart, size_t ncluster,
                                                     struct page **clpages) {
    struct Vma *vma = vma_lookup(p, fi->vaddr);
    if (!vma || vma->burrow != freq->burrow ||
        vma->burrow->magic != VMO_MAGIC ||
        vma->burrow->type != BURROW_TYPE_FILE) {
        return FAULT_UNHANDLED_USER;     // raced teardown/remap; caller frees clpages
    }
    if (freq->page_va < vma->vaddr_start || freq->page_va >= vma->vaddr_end)
        return FAULT_UNHANDLED_USER;     // the VA left this VMA while we slept
    if ((size_t)((vma->burrow_offset +
                  (freq->page_va - vma->vaddr_start)) / PAGE_SIZE) != freq->slot)
        return FAULT_UNHANDLED_USER;     // geometry moved -> the cluster is stale
    struct Burrow *v = vma->burrow;

    if (!pagemap_live(&v->pm) || cstart + ncluster > v->page_count)
        return FAULT_UNHANDLED_USER;     // impossible shape change; caller frees clpages
    // freq->slot is in [cstart, cstart+ncluster) by construction; the
    // defensive bail keeps the invariant local.
    if (freq->slot < cstart || freq->slot >= cstart + ncluster)
        return FAULT_UNHANDLED_USER;
    // B-1a': one install-once per slot, each taking v->lock itself and
    // allocating the map's missing nodes outside it (a cached image's charged
    // to no address space; a private image's through its record, vote 124,
    // and only the faulting slot's path can lack any). A node OOM midway leaves the earlier slots
    // adopted -- the bytes are the Burrow's -- and the rest in clpages for the
    // caller to free. Vote 118: a private image's page is charged to its payer
    // here, slot by slot under this lock, never across the read (round 34
    // F1); the faulting slot goes first, so a payer short of headroom refuses
    // the fault rather than a read-ahead page, and the read-ahead stops at the
    // first page it cannot pay for.
    size_t fi0 = freq->slot - cstart;
    bool spent = false;
    struct page *fault_pg = file_cluster_install_slot(p, v, freq->slot, &clpages[fi0], &spent);
    // A hand-over this fault made turns its mappings into payer mappings
    // before any leaf of theirs is decided -- even if the fault fails below.
    payer_adopt_if_due(p, vma, v);
    if (!fault_pg) return FAULT_UNHANDLED_USER;     // refused, lost to an OOM, or no headroom
#ifdef KERNEL_TESTS
    if (g_cluster_readahead_probe_for_test)
        g_cluster_readahead_probe_for_test(p, v);
#endif
    for (size_t i = 0; i < ncluster && !spent; i++) {
        if (i == fi0) continue;
        (void)file_cluster_install_slot(p, v, cstart + i, &clpages[i], &spent);
    }
    // A read-ahead charge can make the hand-over too: the payer's space may
    // die (on another CPU) between the faulting slot and its read-ahead, and
    // the first read-ahead mint then makes this space the payer. Adopt again
    // before the faulting leaf is decided (round 35 F2).
    payer_adopt_if_due(p, vma, v);

    // B-1a audit F1: the cluster is adopted (the bytes are the Burrow's), but
    // the faulting page's PTE goes in only under a prot that still admits it.
    if (!file_fault_still_admitted(vma, fi)) return FAULT_UNHANDLED_USER;

    // Install the leaf PTE at vma->prot (R+X for text, never writable -- W^X /
    // I-12). The asid arg is vestigial (all-ASID tlbi); pass 0.
    // B-1a' audit F8: the faulting page's mapping is charged to the holder
    // (a cached image's read-ahead pages are the system cache's until a fault
    // maps them; a private image's were charged to its payer as they were
    // minted, vote 118); see the single-page tail, payer mappings included.
    if (!vma_leaf_charge_in(p->as, vma, proc_resource_exempt(p))) return FAULT_UNHANDLED_USER;
    int rc = mmu_install_user_pte(p->as, proc_resource_exempt(p), freq->page_va,
                                  page_to_pa(fault_pg), vma->prot, /*device=*/false);
    if (rc != 0) {
        vma_leaves_refund_in(p->as, vma, 1);
        if (rc < 0) return FAULT_UNHANDLED_USER;
    }
    return FAULT_HANDLED;
}

// REVENANT read-ahead: the cluster FILL (NO lock held). Batches ONE dev->read of
// up to REVENANT_READAHEAD_PAGES pages into the pagemap around the faulting slot.
// Degrades to file_demand_page_single on any alloc shortfall / degenerate cluster
// so a fault always makes progress. Does NOT drop the Burrow pin (the entry does).
static enum fault_result file_demand_page_cluster(struct Proc *p,
                                                  const struct fault_info *fi,
                                                  struct file_fault_req *freq) {
    struct Burrow *v = freq->burrow;     // pinned; geometry scalars are immutable
                                         // post-create (size/page_count/file_offset).
    // Cluster [cstart, cend) of slots, aligned down from the faulting slot and
    // clamped to page_count. ncluster >= 1 (freq->slot is in range).
    size_t cstart = freq->slot & ~(size_t)(REVENANT_READAHEAD_PAGES - 1u);
    size_t cend   = cstart + REVENANT_READAHEAD_PAGES;
    if (cend > v->page_count) cend = v->page_count;
    // #194: never PRE-READ a slot wholly past the file's last data page. The
    // faulting slot itself was admitted by the entry check, but a past-limit
    // NEIGHBOR filled here would become a resident zero page that the fast
    // path (demand_page_locked's FILE resident-hit) later installs with no
    // check -- the uncharged mint sneaking back in through read-ahead. slot s
    // holds file bytes iff file_offset + s*PAGE < file_limit, so the first
    // inadmissible slot is ceil((file_limit - file_offset) / PAGE).
    if (burrow_file_limit_known(v->file_limit)) {
        u64 slot_lim = (v->file_limit > v->file_offset)
            ? (v->file_limit - v->file_offset + (PAGE_SIZE - 1)) / PAGE_SIZE
            : 0;
        if (slot_lim < (u64)cend) cend = (size_t)slot_lim;
        if (cend <= cstart) cend = cstart + 1;   // entry-admitted slot always served
    }
    size_t ncluster = cend - cstart;
    if (ncluster <= 1)
        return file_demand_page_single(p, fi, freq);

    if (!freq->spoor || !freq->spoor->dev || !freq->spoor->dev->read)
        return FAULT_USER_BUS;           // no backing read -> fail closed (never zero-fill)

    // Vote 118: a private image's read-ahead is its payer's. The payer's
    // headroom SIZES the window here, charging nothing: the pages are charged
    // one by one as the install adopts them (file_cluster_install_slot), so no
    // charge is held across the read below. A window cut short restarts at the
    // faulting slot and keeps what the payer could take; with no headroom at
    // all the fault is refused, as a refused leaf is.
    if (v->payer_record) {
        u32 room = burrow_mint_headroom(v, p->as, proc_resource_exempt(p), (u32)ncluster);
        if (!room) return FAULT_UNHANDLED_USER;
        if (room < ncluster) {
            cstart = freq->slot;
            if (cend > cstart + room) cend = cstart + room;
            ncluster = cend - cstart;
            if (ncluster <= 1) return file_demand_page_single(p, fi, freq);
        }
    }

    // Staging buffer for ONE batched read of the whole cluster. KP_ZERO so a short
    // final read (EOF) leaves the tail zero (.bss-style fill), matching the single
    // path. order = smallest power-of-two >= ncluster. alloc failure -> degrade.
    unsigned sorder = 0;
    while ((size_t)(1u << sorder) < ncluster) sorder++;
    struct page *stage = alloc_pages(sorder, KP_ZERO | KP_NOWAIT);
    if (!stage)
        return file_demand_page_single(p, fi, freq);
    u8 *sbuf = (u8 *)pa_to_kva(page_to_pa(stage));

    u64    cl_file_off = v->file_offset + (u64)cstart * PAGE_SIZE;
    size_t cl_bytes    = ncluster * PAGE_SIZE;

    // Read the cluster: looped on short reads, death-interruptible + fail-closed,
    // exactly as the single-page path. Byte-identical to ncluster sequential
    // single-page reads (same offsets; the trailing EOF region stays KP_ZERO).
    size_t got = 0;
    while (got < cl_bytes) {
        long n = freq->spoor->dev->read(freq->spoor, sbuf + got,
                                        (long)(cl_bytes - got),
                                        (s64)(cl_file_off + got));
        if (n < 0) {
            free_pages(stage, sorder);
            return FAULT_USER_BUS;
        }
        if (n == 0) break;               // EOF -> remaining tail stays zero
        got += (size_t)n;
    }

    // One independent order-0 page per slot, filled from the staging buffer, with
    // the I-cache sync per text page BEFORE any PTE can back it. On ANY page-alloc
    // shortfall: free what we have + the staging, and degrade to single-page for
    // the faulting slot. (REVENANT_READAHEAD_PAGES pointers = 0.5 KiB of kstack.)
    struct page *clpages[REVENANT_READAHEAD_PAGES];
    for (size_t i = 0; i < ncluster; i++) clpages[i] = NULL;
    bool alloc_ok = true;
    for (size_t i = 0; i < ncluster; i++) {
        struct page *pg = alloc_user_pages_for(account_system_cache(), 0, 0,
                                               proc_resource_exempt(p));  // fully memcpy'd below; no KP_ZERO
        if (!pg) { alloc_ok = false; break; }
        void *pkva = pa_to_kva(page_to_pa(pg));
        copy_page_words(pkva, sbuf + i * PAGE_SIZE);
        if (freq->exec)
            file_fill_sync(pkva);
        clpages[i] = pg;
    }
    free_pages(stage, sorder);           // staging consumed (memcpy'd out)
    if (!alloc_ok) {
        for (size_t i = 0; i < ncluster; i++)
            if (clpages[i]) free_pages(clpages[i], 0);
        return file_demand_page_single(p, fi, freq);
    }

    // Install under the re-acquired as->lock; free any un-adopted (loser/bail)
    // pages OUTSIDE v->lock (file_install_cluster_locked NULL'd the adopted ones).
    spin_lock(&p->as->lock);
    enum fault_result r =
        file_install_cluster_locked(p, fi, freq, cstart, ncluster, clpages);
    spin_unlock(&p->as->lock);
    for (size_t i = 0; i < ncluster; i++)
        if (clpages[i]) free_pages(clpages[i], 0);
    return r;
}

// REVENANT R-2 / I-36: the BURROW_TYPE_FILE slow-path ENTRY. Runs the read-ahead
// cluster fill (which degrades to the single-page path as needed), then drops the
// Burrow pin exactly once, OUTSIDE as->lock (the last unref's burrow_free_internal
// -> spoor_clunk may sleep -- leaf-lock discipline).
static enum fault_result file_demand_page_slow(struct Proc *p,
                                               const struct fault_info *fi,
                                               struct file_fault_req *freq) {
    enum fault_result r;
    // #194 / Linux fidelity: a page WHOLLY past the backing file's last page is
    // SIGBUS on Linux, and demand-zeroing it here would mint real memory the
    // I-32 page axis never sees (anonymous in effect, accounted as FILE, i.e.
    // not at all -- the R-5 uncharged posture is justified by FILE BYTES, shared
    // or, for a private image, bounded by the mapping that holds them; these
    // pages are neither). Refuse BEFORE any allocation: nothing is
    // minted, so nothing needs charging. The file's final PARTIAL page still
    // zero-fills past EOF (the read-short path), matching Linux. file_limit is
    // creation-time (close-to-open posture); UNKNOWN -- only the immutable
    // baked ramfs, argued at the image.c stamp -- keeps the pre-#194 behavior.
    // The faulting offset is page-floored at the fill site, so >= round_up(lim)
    // is exactly "no byte of this page is a file byte".
    if (burrow_file_limit_known(freq->burrow->file_limit) &&
        freq->file_offset >=
            ((freq->burrow->file_limit + (u64)(PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1)))
        r = FAULT_USER_BUS;
    else
        r = file_demand_page_cluster(p, fi, freq);
    // The last drop, if a sibling unmapped the image during the read: it frees every page
    // of it, and a fault from EL0 runs with interrupts masked.
    const struct sched_body drop = sched_body_begin();
    burrow_unref(freq->burrow);
    sched_body_end(drop);
    return r;
}

static enum fault_result demand_page_one(struct Proc *p,
                                         const struct fault_info *fi);

// ARCH 8.8.3 (signal(7)'s list): a page-in waits killable, as Linux's
// filemap_fault does, so the ONE entry clears note_interruptible around it. A
// caught note must not cut a file page-in short: at EL0 that is a SIGBUS, and
// inside an interruptible read's copy-out it turns the read into an EFAULT.
// Death still unwinds the page-in. Restored, not cleared, because the fault may
// sit inside a syscall that is itself interruptible.
//
// I-24: a fault left unresolved while the thread's death is pending answers
// FAULT_USER_DYING, never a snare:* of its own -- the death that abandoned the
// page-in's read is the cause, and a snare:bus here would print a false user
// fault and race the group's claimed status. Pending is read once, after the
// page-in: a read that gave up for a terminate latch committed the death where
// it read it (ARCH 8.8.2), so a handler a peer installed since cannot make the
// abandoned read look like an I/O error.
enum fault_result userland_demand_page(struct Proc *p,
                                       const struct fault_info *fi) {
    struct Thread *t = current_thread();
    bool own = t && t->proc == p;
    bool intr = t && t->note_interruptible;
    if (t) t->note_interruptible = false;
    enum fault_result r = demand_page_one(p, fi);
    if (t) t->note_interruptible = intr;
    if ((r == FAULT_UNHANDLED_USER || r == FAULT_USER_BUS) && own && thread_die_pending(t))
        r = FAULT_USER_DYING;
    return r;
}

static enum fault_result demand_page_one(struct Proc *p,
                                         const struct fault_info *fi) {
    if (!p || !fi)                       return FAULT_UNHANDLED_USER;
    if (p->magic != PROC_MAGIC)          return FAULT_UNHANDLED_USER;
    if (!p->as)                          return FAULT_UNHANDLED_USER;

    // The pager resolves what a page install can resolve: a missing leaf
    // (translation), a leaf the hardware has not marked (access flag), a leaf
    // whose permission the VMA has outgrown (permission). An ALIGNMENT fault
    // (an exclusive, an acquire/release or a Device access at an address the
    // instruction cannot take) or a synchronous EXTERNAL abort is raised on a
    // MAPPED page by the instruction itself: answered HANDLED, the ERET
    // re-executes it into the same abort, forever -- a livelock where the
    // Proc owes a snare:bus death (Linux: SIGBUS from do_alignment_fault /
    // do_sea). Decided on the fault's class alone, before any lookup, so no
    // arm can answer it (B-1a' audit F17). The kernel-mode uaccess entry
    // (exception.c) sends the three classes here and a bus error on the
    // access straight to its fixup.
    if (!fi->is_translation && !fi->is_access_flag && !fi->is_permission)
        return FAULT_USER_BUS;

    // Fast path under as->lock: resolve + install (ANON/MMIO/DMA + a FILE
    // resident-hit). On a BURROW_TYPE_FILE miss, demand_page_locked sets
    // freq.needed + pins the Burrow; the slow path then runs OUTSIDE the lock
    // (the blocking dev->read cannot run under a spinlock -- the I-36 condition-5
    // death-interruptible page-in).
    struct file_fault_req freq = {0};
    struct Thread *ft = current_thread();
    freq.no_page_in = ft && ft->preempt_count != 0u;   // before as->lock adds to it
    // The space stands still while a fork copies it (ARCH 6.5): a leaf put back in the
    // middle would let every thread store to a page the child has already. A faulter that
    // may not sleep is refused, as for a page-in, and one that is to die does not wait.
    bool waited = false;
    spin_lock(&p->as->lock);
    if (p->as->copying) {
        if (freq.no_page_in) {
            spin_unlock(&p->as->lock);
            return FAULT_UNHANDLED_USER;
        }
        if (!addrspace_await_copy(p->as)) return FAULT_UNHANDLED_USER;
        waited = true;
    }
    enum fault_result r = demand_page_locked(p, fi, &freq);
    if (waited) addrspace_rest_from_copies(p->as);
    spin_unlock(&p->as->lock);

    if (freq.needed)
        return file_demand_page_slow(p, fi, &freq);
    return r;
}

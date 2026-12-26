// ARM64 MMU — page table setup + enable.
//
// At P1-C-extras Part B, the kernel is linked at high VA
// KASLR_LINK_VA (0xFFFFA00000080000) and randomized at boot by a
// window-aligned offset. mmu.c builds TWO mappings sharing
// KERNEL_L3_TABLES contiguous L3 page-grain tables (the kernel's
// window, which holds the image):
//
//   - TTBR0 identity for the low 4 GiB. Required for early boot
//     (PC = load PA pre-branch), DTB access (DTB at PA 0x48000000),
//     and MMIO (PL011 et al). Will retire to user-space once Phase 2
//     introduces process address spaces.
//
//   - TTBR1 kernel high-half at KASLR_LINK_VA + slide. The boot stub
//     long-branches into this VA after mmu_enable() returns. From
//     then on, kernel code runs through TTBR1.
//
// Per-section permissions (W^X invariant I-12) live in the shared L3
// tables — same memory under either translation. The boot-stack guard
// page is non-present in the L3, so a stack overflow faults via
// either translation root.
//
// Memory layout for 48-bit VA / 4 KiB granule / 4-level page tables:
//
//   VA[47:39]  L0 index (each entry covers 512 GiB)
//   VA[38:30]  L1 index (each entry covers 1 GiB)
//   VA[29:21]  L2 index (each entry covers 2 MiB; 2 MiB blocks at this level)
//   VA[20:12]  L3 index (each entry covers 4 KiB; 4 KiB pages at this level)
//   VA[11:0]   page offset
//
// TTBR0 layout (low 4 GiB identity):
//   - L0[0] -> l0_ttbr0_l1.
//   - l0_ttbr0_l1[0..3] -> l2_ttbr0[0..3], one L2 per GiB.
//   - L2 entries default to 2 MiB Normal-WB RW blocks.
//   - L2 entry covering PL011 (0x09000000) -> Device-nGnRnE block.
//   - L2 entry covering kernel image -> table descriptor pointing at
//     l3_kernel (page-grain perms).
//
// TTBR1 layout (kernel high-half):
//   - L0[KASLR_L0_IDX] -> l1_ttbr1.
//   - L1[L1_idx_for(slide)] -> l2_ttbr1.
//   - L2[L2_idx_for(slide)] -> l3_kernel (the same L3 used by TTBR0).
//
// Per ARCHITECTURE.md §5.3 + §6 + §24.

#include "mmu.h"
#include "kaslr.h"
#include "asid.h"             // asid_hw_bits (TCR_EL1.AS sizing, RW-1 B-F1)
#include "hwfeat.h"           // hw_icache_aliasing (arch_icache_sync_range)
#include "sections.h"         // kernel.ld: the image, section and boot-stack bounds

#include <stddef.h>           // size_t (P3-Bb mmu_map_mmio)
#include <stdint.h>
#include <thylacine/extinction.h>   // extinction (P3-Bb mmu_map_mmio guards)
#include <thylacine/sched.h>        // sched_loop_offer (the table teardown)
#include <thylacine/fault_test.h>   // fault_test_unaligned_load (the vbar_pre_mmu variant)
#include <thylacine/smp.h>          // g_secondary_boot_stacks (P5-secondary-stack-guard)
#include <thylacine/spinlock.h>     // spin_lock_irqsave(NULL): bare IRQ mask (#806 BBM window)
#include <thylacine/types.h>
#include <thylacine/visibility.h>

// ---------------------------------------------------------------------------
// Page table memory.
//
// All BSS-allocated and 4 KiB-aligned. Cleared by start.S's BSS clear
// before mmu_enable() runs.
//
// Sizing:
//   TTBR0 (low 4 GiB identity):
//     - 1 L0 table (only entry 0 used).
//     - 1 L1 table (entries 0-3 used; one per GiB).
//     - 4 L2 tables (one per GiB; 1 GiB each via 512 × 2 MiB blocks).
//   TTBR1 (kernel high-half):
//     - 1 L0 table (only one entry used — KASLR_L0_IDX).
//     - 1 L1 table (one entry used — L1 index of slide).
//     - 1 L2 table (KERNEL_L3_TABLES consecutive entries used, from the
//       L2 index of slide on; they point at the SHARED l3_kernel tables).
//   Shared:
//     - KERNEL_L3_TABLES L3 tables for the kernel's window (fine-grained
//       perms; serve both TTBR0 and TTBR1 mappings).
//
// Memory cost: 9 tables and the shared ones, 52 KiB with a window of 8 MiB.
// ---------------------------------------------------------------------------

#define ENTRIES_PER_TABLE 512
#define PAGE_SHIFT        12
#define PAGE_SIZE         (1ull << PAGE_SHIFT)
#define BLOCK_SHIFT_L2    21
#define BLOCK_SIZE_L2     (1ull << BLOCK_SHIFT_L2)   // 2 MiB
#define BLOCK_SHIFT_L1    30
#define BLOCK_SIZE_L1     (1ull << BLOCK_SHIFT_L1)   // 1 GiB
#define BLOCK_SHIFT_L0    39

// TTBR0 tables (low 4 GiB identity).
static u64 l0_ttbr0[ENTRIES_PER_TABLE]    __attribute__((aligned(PAGE_SIZE)));
static u64 l1_ttbr0[ENTRIES_PER_TABLE]    __attribute__((aligned(PAGE_SIZE)));
static u64 l2_ttbr0[4][ENTRIES_PER_TABLE] __attribute__((aligned(PAGE_SIZE)));

// TTBR1 tables (kernel high-half). Sparse — only one entry populated
// at each level.
static u64 l0_ttbr1[ENTRIES_PER_TABLE]    __attribute__((aligned(PAGE_SIZE)));
static u64 l1_ttbr1[ENTRIES_PER_TABLE]    __attribute__((aligned(PAGE_SIZE)));
static u64 l2_ttbr1[ENTRIES_PER_TABLE]    __attribute__((aligned(PAGE_SIZE)));

// Shared L3 tables for the kernel-image region — KERNEL_L3_TABLES
// contiguous 512-entry L3 tables (2 MiB each): l3_kernel[0..511] maps the
// first 2 MiB, l3_kernel[512..1023] the second, and so on. Both TTBR0 and
// TTBR1 walks land here for kernel-image accesses. The span is the kernel's
// window: 8 MiB, and 16 MiB in a sanitizer's kernel, whose image outgrows
// that. kernel/CMakeLists.txt sets it, for kernel.ld's ASSERTs too.
#define KERNEL_L3_TABLES (1 << (KERNEL_WINDOW_BITS - BLOCK_SHIFT_L2))
#define KERNEL_L3_SPAN   ((u64)KERNEL_L3_TABLES * BLOCK_SIZE_L2)
static u64 l3_kernel[ENTRIES_PER_TABLE * KERNEL_L3_TABLES]
    __attribute__((aligned(PAGE_SIZE)));

// The window occupies KERNEL_L3_TABLES consecutive 2 MiB L2 entries. The
// TTBR1 high-VA wiring relies on those entries living in one l2_ttbr1
// table — i.e. on the KASLR slide being aligned to the window, so that it
// never straddles a 1 GiB (L2-table) boundary. Pin the kaslr.h constant
// the wiring depends on.
_Static_assert((1ull << KASLR_ALIGN_BITS) >= KERNEL_L3_SPAN,
               "the KASLR slide must be aligned to the kernel's window, so that "
               "it maps to KERNEL_L3_TABLES consecutive same-table L2 entries "
               "(build_page_tables TTBR1 wiring)");

// =============================================================================
// P3-Bb: Direct map + vmalloc tables (TTBR1 high half).
// =============================================================================
//
// Direct map (linear PA→KVA at base 0xFFFF_0000_0000_0000):
//   - l0_ttbr1[0] -> l1_directmap.
//   - l1_directmap[1..8] -> 1 GiB blocks at PA 1 GiB..9 GiB (RAM range).
//   - l1_directmap[0] = invalid (PA 0..1 GiB is MMIO on QEMU virt; not
//     part of direct map).
//
// vmalloc range (page-grain MMIO at base 0xFFFF_8000_0000_0000):
//   - l0_ttbr1[256] -> l1_vmalloc.
//   - l1_vmalloc[0] -> l2_vmalloc.
//   - l2_vmalloc[0] -> l3_vmalloc  (first 2 MiB; 512 × 4 KiB pages).
//   - l2_vmalloc[1] -> l3_vmalloc2 (next 2 MiB; VA-contiguous).
//   - both populated by mmu_map_mmio at runtime (4 MiB MMIO window).
//
// All direct-map PTEs unconditionally R/W + XN (PTE_KERN_RW_BLOCK has
// PTE_PXN | PTE_UXN built in). All vmalloc-MMIO PTEs are
// PTE_DEVICE_RW (Device-nGnRnE + PXN + UXN). W^X invariant I-12 holds
// at the alias level.

static u64 l1_directmap[ENTRIES_PER_TABLE] __attribute__((aligned(PAGE_SIZE)));
static u64 l1_vmalloc[ENTRIES_PER_TABLE]   __attribute__((aligned(PAGE_SIZE)));
static u64 l2_vmalloc[ENTRIES_PER_TABLE]   __attribute__((aligned(PAGE_SIZE)));
static u64 l3_vmalloc[ENTRIES_PER_TABLE]   __attribute__((aligned(PAGE_SIZE)));
// P5-mmio-pool-8cpu: a SECOND contiguous L3 table extends the MMIO vmalloc
// window from 2 MiB to 4 MiB (1024 4-KiB pages). One table sufficed for <=4
// CPUs, but the per-CPU GIC redistributor mapping (cpu_count contiguous
// 0x20000 frames = 32 pages/CPU) scales with CPU count: at DTB_MAX_CPUS=8 the
// redist alone is 256 pages, which -- with the 1 MiB ECAM (256) + GIC dist
// (16) + virtio/uart -- overruns a single 512-entry table (the smp8 boot ELE
// "l3_vmalloc exhausted"). l2_vmalloc[0]->l3_vmalloc maps the first 2 MiB;
// l2_vmalloc[1]->l3_vmalloc2 the VA-contiguous second 2 MiB.
static u64 l3_vmalloc2[ENTRIES_PER_TABLE]  __attribute__((aligned(PAGE_SIZE)));

// The kernel stack range (mmu.h): l0_ttbr1[KSTACK_L0_INDEX] -> l1_kstack ->
// l2_kstack, every entry down to here set at boot, so no path adds to a table a
// peer may be walking except at the L3 level, invalid to valid.
#define KSTACK_L0_INDEX 288u
_Static_assert(((KSTACK_RANGE_BASE >> 39) & 0x1ffu) == KSTACK_L0_INDEX,
               "the range's L0 slot, which vmalloc's 256 and the image's 320 do not share");
_Static_assert((KSTACK_RANGE_BASE & ((1ull << 39) - 1u)) == 0, "the range starts its L1 table");
_Static_assert(KSTACK_L2_TABLES <= ENTRIES_PER_TABLE, "one L1 table holds them");
static u64 l1_kstack[ENTRIES_PER_TABLE]                  __attribute__((aligned(PAGE_SIZE)));
static u64 l2_kstack[KSTACK_L2_TABLES][ENTRIES_PER_TABLE] __attribute__((aligned(PAGE_SIZE)));

// Total MMIO vmalloc capacity in 4-KiB pages -- the bump allocator's bound.
#define VMALLOC_MMIO_ENTRIES  (2u * ENTRIES_PER_TABLE)

// Compile-time guard: the pool MUST back the declared CPU max. Worst-case
// boot MMIO = ECAM(1 MiB=256) + GIC dist(64 KiB=16) + GIC redist(32 pages/CPU
// * DTB_MAX_CPUS) + virtio/uart slack(64) + 1 permanently-reserved W1.5
// patch-scratch slot (patch_scratch_init bumps the cursor once + never
// returns it). If DTB_MAX_CPUS is ever raised past what the pool backs, this
// fires -- add another l3_vmalloc L3 table.
_Static_assert(VMALLOC_MMIO_ENTRIES >=
                   256u + 16u + 32u * (unsigned)DTB_MAX_CPUS + 64u + 1u,
               "MMIO vmalloc pool too small to map all GIC redistributors at "
               "DTB_MAX_CPUS (+ the W1.5 patch-scratch slot); add another "
               "l3_vmalloc L3 table");

// P3-Bb-hardening: direct-map demotion for the kernel image's 1 GiB.
//
// Without these tables, `l1_directmap[gib_for_kernel]` is a 1 GiB R/W +
// XN block. Every byte of physical RAM in that GiB is writable via
// direct map — INCLUDING the kernel image's `.text` pages. An attacker
// with an arbitrary-write primitive could rewrite kernel `.text` via
// the direct-map alias even though `.text` is R/X-only via its kernel-
// image VA mapping. W^X invariant I-12 is satisfied per-translation but
// VIOLATED at the physical-page-aliasing level.
//
// Mitigation: demote the GiB to a 2-MiB-block L2; further demote the
// 2 MiB block containing the kernel image to a page-grain L3
// (`l3_directmap_kernel`). The L3 mirrors `l3_kernel`'s per-section
// perms but FORCES `PTE_PXN | PTE_UXN` on every entry (no execution
// via direct map → preserves KASLR for executable jumps; .text becomes
// RO + XN; .rodata becomes RO + XN; .data + .bss become RW + XN).
//
// Other 2 MiB blocks within the kernel's GiB remain default R/W + XN
// (struct_pages, free RAM for buddy/SLUB).
static u64 l2_directmap_kernel[ENTRIES_PER_TABLE]   __attribute__((aligned(PAGE_SIZE)));
// KERNEL_L3_TABLES contiguous L3 tables — the direct-map alias of the
// kernel's window, matching l3_kernel's span in lockstep (the
// RO/XN demotion must cover every PA the image can occupy, or .text bytes
// past the alias span stay writable via the direct map).
static u64 l3_directmap_kernel[ENTRIES_PER_TABLE * KERNEL_L3_TABLES]
    __attribute__((aligned(PAGE_SIZE)));

// vmalloc bump-allocator cursor. Tracks the next free L3 entry index across
// the two MMIO L3 tables (l3_vmalloc, then l3_vmalloc2). Each mmu_map_mmio
// call advances by ceil(size / PAGE_SIZE). Bounded by VMALLOC_MMIO_ENTRIES
// (1024 = 4 MiB). At -smp 4 boot uses ~407 entries (ECAM 256 + GIC redist
// 128 + dist 16 + virtio/uart); at the DTB_MAX_CPUS=8 max ~535 (redist 256).
static u32 g_vmalloc_next_idx;

// P3-Bdb: PA of l0_ttbr0 captured at build_page_tables. Used as the
// "kernel-only" TTBR0 root for kproc threads. Captured pre-MMU when
// PC = load PA so `(uintptr_t)l0_ttbr0` resolves to load PA via PIC.
//
// `volatile` is load-bearing, as for kaslr.c's g_kernel_pa_start: clang sees one
// store of one link-time constant, shrinks this to a "was it set?" byte, and
// answers a read by computing the address again at the reader's PC, which after
// the long branch is a high VA. In a TTBR0 that reads as ASID 0xffff.
static volatile paddr_t g_l0_ttbr0_pa;

paddr_t mmu_kernel_ttbr0_pa(void) {
    return g_l0_ttbr0_pa;
}

// ---------------------------------------------------------------------------
// PTE constructors and inspectors.
// ---------------------------------------------------------------------------

// Build a table descriptor pointing at a next-level table (L0/L1/L2 -> next).
// In PIE/PIC mode, (uintptr_t)table is PC-relative — gives the runtime
// PA when build_page_tables() runs with MMU off and PC = load PA.
static inline u64 make_table_pte(const void *table) {
    return ((u64)(uintptr_t)table) | PTE_VALID | PTE_TYPE_TABLE;
}

VISIBLE_IF_KERNEL_TESTS
bool pte_violates_wxe(u64 pte) {
    if (!(pte & PTE_VALID)) return false;
    bool writable = !(pte & PTE_AP_RO_EL1);          // AP[2:1] != RO_EL1 / RO_ANY
    // (PTE_AP_RO_EL1 sets bit 7; PTE_AP_RO_ANY sets bits 7+6. Bit 7 is the
    // "RO" indicator — if it's clear, AP[2:1] is 0b00 (RW EL1) or 0b01
    // (RW any), which means writable.)
    // RW-1 F5: W^X is violated by writable + executable at EITHER EL. The
    // EL0 leg (UXN clear) matters for any future caller that validates a
    // user PTE: user PTEs always set PXN, so an EL1-only check would miss a
    // writable + user-executable page. Checking both keeps the function
    // true to its name (a full W^X check, not EL1-only).
    bool exec_el1 = !(pte & PTE_PXN);
    bool exec_el0 = !(pte & PTE_UXN);
    return writable && (exec_el1 || exec_el0);
}

// I-12 at the encoders. Every leaf descriptor this file builds -- kernel or
// user, page or block -- comes from make_block_pte_l1, make_block_pte_l2,
// make_page_pte_l3 or make_user_pte_l3, and each hands its value through here
// before any table can hold it. A leaf composed by hand would bypass the check,
// so none is. Every kernel caller passes a constant composite, so the compiler
// decides a kernel leaf's check: a W^X composite (the static asserts below)
// folds it away, and one edited past the asserts folds to an unconditional
// extinction wherever it is used. The user encoder's prot is a run-time value,
// so its check runs on every user leaf.
static inline u64 pte_wxe_checked(u64 pte, const char *msg) {
    if (pte_violates_wxe(pte)) extinction(msg);
    return pte;
}

// Build a 1 GiB block descriptor at L1 with the given attribute mask.
static inline u64 make_block_pte_l1(paddr_t pa, u64 attrs) {
    return pte_wxe_checked((pa & ~(BLOCK_SIZE_L1 - 1)) | attrs,
                           "PTE violates W^X at install (kernel L1 block)");
}

// Build a 2 MiB block descriptor at L2 with the given attribute mask.
static inline u64 make_block_pte_l2(paddr_t pa, u64 attrs) {
    return pte_wxe_checked((pa & ~(BLOCK_SIZE_L2 - 1)) | attrs,
                           "PTE violates W^X at install (kernel L2 block)");
}

// Build a 4 KiB page descriptor at L3 with the given attribute mask.
static inline u64 make_page_pte_l3(paddr_t pa, u64 attrs) {
    return pte_wxe_checked((pa & ~(PAGE_SIZE - 1)) | attrs,
                           "PTE violates W^X at install (kernel page)");
}

// ---------------------------------------------------------------------------
// Static assertions on the PTE bit constants.
//
// W^X invariant I-12 is enforced at construction time by the PTE_KERN_*
// helpers, and pte_wxe_checked repeats the check in every encoder (decided at
// compile time for these constants). The asserts below would catch a
// regression where someone changes the helpers and accidentally allows W+X.
// ---------------------------------------------------------------------------

_Static_assert((PTE_KERN_TEXT & PTE_AP_RO_EL1) != 0,
               "PTE_KERN_TEXT must be RO at EL1");
_Static_assert((PTE_KERN_TEXT & PTE_PXN) == 0,
               "PTE_KERN_TEXT must allow EL1 execution");
_Static_assert((PTE_KERN_RW & PTE_AP_RO_EL1) == 0,
               "PTE_KERN_RW must be RW at EL1");
_Static_assert((PTE_KERN_RW & PTE_PXN) != 0,
               "PTE_KERN_RW must NOT allow EL1 execution");
_Static_assert((PTE_KERN_RO & PTE_AP_RO_EL1) != 0,
               "PTE_KERN_RO must be RO at EL1");
_Static_assert((PTE_KERN_RO & PTE_PXN) != 0,
               "PTE_KERN_RO must NOT allow EL1 execution");
_Static_assert((PTE_KERN_RW_BLOCK & PTE_PXN) != 0,
               "PTE_KERN_RW_BLOCK must NOT allow EL1 execution");
_Static_assert((PTE_KERN_RO_BLOCK & PTE_AP_RO_EL1) != 0,
               "PTE_KERN_RO_BLOCK must be RO at EL1");
_Static_assert((PTE_DEVICE_RW & PTE_PXN) != 0 && (PTE_DEVICE_RW_BLOCK & PTE_PXN) != 0,
               "Device PTEs must NOT allow EL1 execution");
// The EL0 leg: UXN clear makes a page executable at EL0 whatever its AP bits
// say about EL0 data access, so every kernel attribute sets it -- the writable
// ones for W^X, the text and read-only ones so EL0 never executes kernel memory.
_Static_assert((PTE_KERN_RW & PTE_UXN) != 0,
               "PTE_KERN_RW must NOT allow EL0 execution");
_Static_assert((PTE_KERN_RW_BLOCK & PTE_UXN) != 0,
               "PTE_KERN_RW_BLOCK must NOT allow EL0 execution");
_Static_assert((PTE_DEVICE_RW & PTE_UXN) != 0 && (PTE_DEVICE_RW_BLOCK & PTE_UXN) != 0,
               "Device PTEs must NOT allow EL0 execution");
_Static_assert((PTE_KERN_TEXT & PTE_UXN) != 0,
               "PTE_KERN_TEXT must NOT allow EL0 execution");
_Static_assert((PTE_KERN_RO & PTE_UXN) != 0,
               "PTE_KERN_RO must NOT allow EL0 execution");
_Static_assert((PTE_KERN_RO_BLOCK & PTE_UXN) != 0,
               "PTE_KERN_RO_BLOCK must NOT allow EL0 execution");

// P1-H BTI guard-page invariant. A future PTE-bit refactor that moves
// PTE_GP without updating PTE_KERN_TEXT would silently disable BTI on
// kernel text on FEAT_BTI hardware. These asserts pin both the bit
// position and PTE_KERN_TEXT's adoption.
_Static_assert(PTE_GP == (1ull << 50),
               "PTE_GP must be bit 50 per ARM ARM (FEAT_BTI Stage 1 EL1 PTE)");
_Static_assert((PTE_KERN_TEXT & PTE_GP) != 0,
               "PTE_KERN_TEXT must be BTI-guarded (GP=1) so the compiler's "
               "bti markers take effect on FEAT_BTI hardware");

// ---------------------------------------------------------------------------
// Build the page tables (TTBR0 identity + TTBR1 kernel high-half).
// ---------------------------------------------------------------------------

#define PL011_BASE_FALLBACK 0x09000000ull

static void build_page_tables(u64 slide) {
#ifdef THYLACINE_FAULT_TEST_vbar_pre_mmu
    fault_test_unaligned_load();
#endif
#ifdef THYLACINE_FAULT_TEST_extinction_mmu_off
    // A W+X leaf encoded with stage 1 still off: its extinction must reach the
    // wire through extinction()'s MMU-off path (tools/test-fault.sh).
    {
        volatile u64 pte = make_page_pte_l3(0, PTE_KERN_RW & ~PTE_PXN);
        (void)pte;
    }
#endif
    // PA of kernel start. In PIC mode this is PC-relative — gives the
    // runtime load PA when called pre-MMU-on with PC = load PA.
    u64 pa_kernel_start = (u64)(uintptr_t)_kernel_start;
    // The 2 MiB-aligned PA below the load PA. It is also the base of the
    // kernel's L3-mapped window [kernel_2mib_pa, +KERNEL_L3_SPAN): the load PA
    // is fixed (0x40080000 on QEMU virt) so this is aligned to the window, and
    // per-page L3 overrides index off it linearly.
    u64 kernel_2mib_pa  = pa_kernel_start & ~(BLOCK_SIZE_L2 - 1);

    // P3-Bdb: capture the PA of l0_ttbr0 — used as the kernel-only
    // TTBR0 root for kproc threads after mmu_retire_ttbr0_identity.
    // Pre-MMU with PC = load PA, `(uintptr_t)l0_ttbr0` resolves to load
    // PA via PIC adrp+add.
    g_l0_ttbr0_pa = (paddr_t)(uintptr_t)l0_ttbr0;

    // TTBR0 identity: L0[0] -> L1; L1[0..3] -> L2[0..3].
    l0_ttbr0[0] = make_table_pte(l1_ttbr0);
    for (int i = 0; i < 4; i++) {
        l1_ttbr0[i] = make_table_pte(l2_ttbr0[i]);
    }

    // TTBR0 L2 entries: default 2 MiB Normal-WB RW blocks across 4 GiB.
    for (int gib = 0; gib < 4; gib++) {
        for (int j = 0; j < ENTRIES_PER_TABLE; j++) {
            paddr_t pa = ((paddr_t)gib << BLOCK_SHIFT_L1) +
                         ((paddr_t)j << BLOCK_SHIFT_L2);
            l2_ttbr0[gib][j] = make_block_pte_l2(pa, PTE_KERN_RW_BLOCK);
        }
    }

    // TTBR0 override: PL011 region (covers 0x09000000) -> Device block.
    {
        u32 gib = (u32)(PL011_BASE_FALLBACK >> BLOCK_SHIFT_L1);
        u32 idx = (u32)((PL011_BASE_FALLBACK >> BLOCK_SHIFT_L2) & 0x1ff);
        paddr_t pa = (PL011_BASE_FALLBACK & ~(BLOCK_SIZE_L2 - 1));
        l2_ttbr0[gib][idx] = make_block_pte_l2(pa, PTE_DEVICE_RW_BLOCK);
    }

    // Build the SHARED kernel L3 tables — KERNEL_L3_TABLES contiguous
    // 512-entry L3 tables covering the window that contains the kernel
    // image. Same content under TTBR0 (low VA) and TTBR1 (high VA): page
    // descriptors mapping to PA. Per-section perm overrides below index
    // l3_kernel[] linearly by page offset from kernel_2mib_pa, so an offset
    // in a later 2 MiB lands in the corresponding table with no special-
    // casing.
    for (int j = 0; j < ENTRIES_PER_TABLE * KERNEL_L3_TABLES; j++) {
        paddr_t pa = kernel_2mib_pa + ((paddr_t)j << PAGE_SHIFT);
        l3_kernel[j] = make_page_pte_l3(pa, PTE_KERN_RW);
    }

    // Per-section overrides on l3_kernel.
    {
        u64 ks   = (u64)(uintptr_t)_kernel_start;
        u64 te   = (u64)(uintptr_t)_text_end;
        u64 re   = (u64)(uintptr_t)_rodata_end;
        u64 de   = (u64)(uintptr_t)_data_end;
        u64 bs   = (u64)(uintptr_t)_bss_start;
        u64 ke   = (u64)(uintptr_t)_kernel_end;

        // R6-B F114: firmware-area pages [kernel_2mib_pa, _kernel_start)
        // → invalid. These are pages 0..(_kernel_start - kernel_2mib_pa)
        // / PAGE_SIZE of the 2 MiB block — typically PA [0x40000000,
        // 0x40080000) on QEMU virt (the 512 KiB UEFI / firmware
        // reservation per phys.c res[0]). Phys_init reserves them so
        // nothing else allocates them, but their content is firmware-
        // residue of unknown provenance. Marking them invalid in the
        // kernel-image L3 makes any access fault rather than silently
        // read/write post-kernel-boot residue.
        for (u64 p = kernel_2mib_pa; p < ks; p += PAGE_SIZE) {
            u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);
            l3_kernel[i] = 0;
        }

        // .text — RX
        for (u64 p = ks; p < te; p += PAGE_SIZE) {
            u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);
            l3_kernel[i] = make_page_pte_l3(p, PTE_KERN_TEXT);
        }
        // .rodata + .rela.dyn + .dynamic-family — R
        // (.rela.dyn / .dynamic etc. live between .rodata and .bss in
        // the linker layout; treating them as R is conservative and
        // correct.)
        for (u64 p = te; p < re; p += PAGE_SIZE) {
            u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);
            l3_kernel[i] = make_page_pte_l3(p, PTE_KERN_RO);
        }
        // .data + .bss + .dynamic-family writable bits — RW
        for (u64 p = de; p < ke; p += PAGE_SIZE) {
            u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);
            l3_kernel[i] = make_page_pte_l3(p, PTE_KERN_RW);
        }
        (void)bs;       // keep symbol referenced for future use

        // Boot-stack guard page → non-present (PTE_VALID=0).
        u64 guard_pa = (u64)(uintptr_t)_boot_stack_guard;
        u32 guard_idx = (u32)((guard_pa - kernel_2mib_pa) >> PAGE_SHIFT);
        l3_kernel[guard_idx] = 0;

        // P5-secondary-stack-guard: the leading guard page of every
        // secondary boot-stack slot → non-present, mirroring the boot
        // CPU's _boot_stack_guard above. g_secondary_boot_stacks is a
        // page-aligned BSS array inside this 2 MiB kernel block; slot c's
        // guard is its first page. A secondary CPU's stack overflow
        // lands here and faults instead of corrupting the adjacent slot
        // or BSS (fault.c stack_guard_overflow_msg → "kernel stack overflow").
        for (unsigned c = 0; c < DTB_MAX_CPUS - 1; c++) {
            u64 sg_pa  = (u64)(uintptr_t)&g_secondary_boot_stacks[c].guard[0];
            u32 sg_idx = (u32)((sg_pa - kernel_2mib_pa) >> PAGE_SHIFT);
            l3_kernel[sg_idx] = 0;
        }

        // #867: cpu0's idle stack guard (g_bootcpu_idle_stack, a struct
        // secondary_stack co-located with g_secondary_boot_stacks above in this
        // image). Bounds-checked: the guard page MUST index inside the
        // l3_kernel table (ENTRIES_PER_TABLE * KERNEL_L3_TABLES = the kernel's
        // window) -- extinct loudly if a future BSS layout ever
        // moves it out, rather than an out-of-bounds l3_kernel[] write that
        // would corrupt the page tables. (The secondary loop above shares this
        // co-location assumption unchecked; it holds today.)
        {
            u64 ig_pa = (u64)(uintptr_t)&g_bootcpu_idle_stack.guard[0];
            if (ig_pa < kernel_2mib_pa ||
                ((ig_pa - kernel_2mib_pa) >> PAGE_SHIFT) >=
                    (u64)(ENTRIES_PER_TABLE * KERNEL_L3_TABLES))
                extinction("g_bootcpu_idle_stack guard outside the kernel's window");
            u32 ig_idx = (u32)((ig_pa - kernel_2mib_pa) >> PAGE_SHIFT);
            l3_kernel[ig_idx] = 0;
        }

        // The overflow stacks' guards (smp.h), bounds-checked the same way.
        for (unsigned c = 0; c < DTB_MAX_CPUS; c++) {
            u64 og_pa = (u64)(uintptr_t)&g_overflow_stacks[c].guard[0];
            if (og_pa < kernel_2mib_pa ||
                ((og_pa - kernel_2mib_pa) >> PAGE_SHIFT) >=
                    (u64)(ENTRIES_PER_TABLE * KERNEL_L3_TABLES))
                extinction("g_overflow_stacks guard outside the kernel's window");
            l3_kernel[(og_pa - kernel_2mib_pa) >> PAGE_SHIFT] = 0;
        }
    }

    // TTBR0: link the shared kernel L3 tables into the identity map (so the
    // kernel image is reachable at PA pre-branch). The image lies in the
    // window = KERNEL_L3_TABLES contiguous 2 MiB L2 entries; wire each to its
    // L3 slice. kernel_2mib_pa derives from the fixed KERNEL_LOAD_PA, so
    // the KERNEL_L3_TABLES consecutive `idx` values stay inside one
    // per-GiB l2_ttbr0 table — that the window does not straddle a
    // 1 GiB (L2-table) boundary is pinned at link time by kernel.ld's
    // "window within a single 1 GiB L2 table" ASSERT. (The TTBR1 path
    // below is guarded at runtime instead — its index derives from the
    // KASLR slide, a runtime value, not a link-time constant.)
    for (int slice = 0; slice < KERNEL_L3_TABLES; slice++) {
        u64 sub_pa = kernel_2mib_pa + (u64)slice * BLOCK_SIZE_L2;
        u32 gib = (u32)(sub_pa >> BLOCK_SHIFT_L1);
        u32 idx = (u32)((sub_pa >> BLOCK_SHIFT_L2) & 0x1ff);
        l2_ttbr0[gib][idx] =
            make_table_pte(&l3_kernel[slice * ENTRIES_PER_TABLE]);
    }

    // TTBR1: kernel high-half mapping at KASLR_LINK_VA + slide.
    //
    // The high VA we want to land at is KASLR_LINK_VA + slide. Compute
    // the L0 / L1 / L2 indices for that VA. Slide is window-aligned
    // (kaslr.h KASLR_ALIGN_BITS) and bounded so L0 stays fixed inside the
    // kernel-modules KASLR region (per ARCH §6.2: 0xFFFF_A000_*).
    //
    // The 2 MiB block containing KASLR_LINK_VA + slide is always
    // kernel_2mib_va_base + slide (where kernel_2mib_va_base is
    // KASLR_LINK_VA & ~(2 MiB - 1) = 0xFFFFA00000000000), because slide
    // is itself window-aligned (hence 2 MiB-aligned). Equivalently:
    // high_va & ~(2 MiB - 1).
    {
        u64 kernel_high_va = KASLR_LINK_VA + slide;
        u64 high_va_2mib   = kernel_high_va & ~(BLOCK_SIZE_L2 - 1);

        u32 l0_idx = (u32)((high_va_2mib >> BLOCK_SHIFT_L0) & 0x1ff);
        u32 l1_idx = (u32)((high_va_2mib >> BLOCK_SHIFT_L1) & 0x1ff);
        u32 l2_idx = (u32)((high_va_2mib >> BLOCK_SHIFT_L2) & 0x1ff);

        // The kernel's window is KERNEL_L3_TABLES contiguous 2 MiB L2
        // entries. The KASLR slide is aligned to it (kaslr.h
        // KASLR_ALIGN_BITS), so high_va_2mib is too,
        // l2_idx is a multiple of KERNEL_L3_TABLES, and the run
        // stays inside this same l2_ttbr1 table — it never straddles a
        // 1 GiB (L2-table) boundary.
        if ((l2_idx & (KERNEL_L3_TABLES - 1)) != 0 ||
            l2_idx + (KERNEL_L3_TABLES - 1) >= ENTRIES_PER_TABLE)
            extinction("the kernel's window is misaligned in the L2 table "
                       "(KASLR slide not aligned to it — kaslr.h drift)");

        l0_ttbr1[l0_idx] = make_table_pte(l1_ttbr1);
        l1_ttbr1[l1_idx] = make_table_pte(l2_ttbr1);
        for (u32 s = 0; s < KERNEL_L3_TABLES; s++)
            l2_ttbr1[l2_idx + s] =
                make_table_pte(&l3_kernel[s * ENTRIES_PER_TABLE]);
    }

    // P3-Bb: TTBR1 direct map at base KERNEL_DIRECT_MAP_BASE
    // (0xFFFF_0000_0000_0000). Linear PA→KVA for physical RAM.
    //
    // VA decode for 0xFFFF_0000_0000_0000:
    //   bits 47:39 = 0 → l0_ttbr1[0].
    //   bits 38:30 = 0..N → l1_directmap[gib] (1 GiB block per entry).
    //
    // Map PA 1 GiB..9 GiB (l1_directmap[1..8]). PA < 1 GiB is conventionally
    // MMIO and is not part of direct map (l1_directmap[0] left invalid).
    // PA ≥ 9 GiB (l1_directmap[9..]) left invalid; v1.0 caps at 8 GiB.
    //
    // R6-B F122: BSS zero-initialization guarantees l1_directmap[0] AND
    // l1_directmap[9..511] = 0 (PTE_VALID=0 ⇒ invalid translation).
    // The loop below populates only the in-range slots; do NOT modify
    // unset entries — the BSS-init invariant makes them inaccessible.
    //
    // P3-Bb-hardening: the GiB containing the kernel image is demoted
    // to 2-MiB-block L2 + page-grain L3 for the kernel's window.
    // The L3 enforces PTE_PXN | PTE_UXN on every entry — .text accessed
    // via direct map is RO + XN (vs R/X via kernel image VA), .rodata
    // is RO + XN, .data + .bss are R/W + XN. Closes the W^X alias-
    // level violation that an unhardened direct map would otherwise
    // introduce.
    {
        l0_ttbr1[0] = make_table_pte(l1_directmap);

        u32 kernel_gib = (u32)(kernel_2mib_pa >> BLOCK_SHIFT_L1);
        u32 kernel_l2_idx = (u32)((kernel_2mib_pa >> BLOCK_SHIFT_L2) & 0x1ff);

        for (u32 gib = 1; gib <= 8; gib++) {
            paddr_t pa = (paddr_t)gib << BLOCK_SHIFT_L1;

            if (gib == kernel_gib) {
                // Demote to L2: populate l2_directmap_kernel with default
                // 2 MiB R/W + XN blocks for this GiB; the kernel's
                // window is overridden with page-grain tables.
                for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
                    paddr_t block_pa = pa + ((paddr_t)i << BLOCK_SHIFT_L2);
                    l2_directmap_kernel[i] = make_block_pte_l2(block_pa, PTE_KERN_RW_BLOCK);
                }

                // Build l3_directmap_kernel: mirror l3_kernel's per-
                // section perms but force PTE_PXN | PTE_UXN. Default
                // R/W + XN; sections override below. KERNEL_L3_TABLES
                // contiguous L3 tables span the kernel's window.
                for (u32 j = 0; j < ENTRIES_PER_TABLE * KERNEL_L3_TABLES; j++) {
                    paddr_t page_pa = kernel_2mib_pa + ((paddr_t)j << PAGE_SHIFT);
                    l3_directmap_kernel[j] = make_page_pte_l3(page_pa, PTE_KERN_RW);
                }

                u64 ks = (u64)(uintptr_t)_kernel_start;
                u64 te = (u64)(uintptr_t)_text_end;
                u64 re = (u64)(uintptr_t)_rodata_end;

                // R6-B F114: firmware-area pages → invalid in the
                // direct-map L3 too. Same rationale as l3_kernel above.
                for (u64 p = kernel_2mib_pa; p < ks; p += PAGE_SIZE) {
                    u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);
                    l3_directmap_kernel[i] = 0;
                }

                // .text mirror: RO + XN (PTE_KERN_RO has both bits).
                for (u64 p = ks; p < te; p += PAGE_SIZE) {
                    u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);
                    l3_directmap_kernel[i] = make_page_pte_l3(p, PTE_KERN_RO);
                }
                // .rodata mirror: RO + XN.
                for (u64 p = te; p < re; p += PAGE_SIZE) {
                    u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);
                    l3_directmap_kernel[i] = make_page_pte_l3(p, PTE_KERN_RO);
                }
                // .data + .bss + tail: RW + XN — already set by the
                // default loop. No-op.

                // Boot-stack guard page: invalid in l3_kernel; keep
                // invalid in l3_directmap_kernel to prevent direct-map
                // probes from sidestepping the guard.
                u64 guard_pa = (u64)(uintptr_t)_boot_stack_guard;
                u32 guard_idx = (u32)((guard_pa - kernel_2mib_pa) >> PAGE_SHIFT);
                l3_directmap_kernel[guard_idx] = 0;

                // P5-secondary-stack-guard: secondary boot-stack guard
                // pages — invalid in the direct-map alias too, so a
                // direct-map probe cannot sidestep the guard.
                for (unsigned c = 0; c < DTB_MAX_CPUS - 1; c++) {
                    u64 sg_pa  = (u64)(uintptr_t)&g_secondary_boot_stacks[c].guard[0];
                    u32 sg_idx = (u32)((sg_pa - kernel_2mib_pa) >> PAGE_SHIFT);
                    l3_directmap_kernel[sg_idx] = 0;
                }

                // #867: cpu0's idle stack guard -- invalid in the direct-map
                // alias too, so a direct-map probe cannot sidestep it. Same
                // bounds check as the l3_kernel path above.
                {
                    u64 ig_pa = (u64)(uintptr_t)&g_bootcpu_idle_stack.guard[0];
                    if (ig_pa < kernel_2mib_pa ||
                        ((ig_pa - kernel_2mib_pa) >> PAGE_SHIFT) >=
                            (u64)(ENTRIES_PER_TABLE * KERNEL_L3_TABLES))
                        extinction("g_bootcpu_idle_stack guard outside the kernel's window (directmap)");
                    u32 ig_idx = (u32)((ig_pa - kernel_2mib_pa) >> PAGE_SHIFT);
                    l3_directmap_kernel[ig_idx] = 0;
                }

                // The overflow stacks' guards: the l3_kernel pass above checked
                // the same bounds.
                for (unsigned c = 0; c < DTB_MAX_CPUS; c++) {
                    u64 og_pa = (u64)(uintptr_t)&g_overflow_stacks[c].guard[0];
                    l3_directmap_kernel[(og_pa - kernel_2mib_pa) >> PAGE_SHIFT] = 0;
                }

                // Wire the kernel's window → l3_directmap_kernel's
                // KERNEL_L3_TABLES L3 tables (consecutive L2 entries).
                // kernel_l2_idx derives from the fixed KERNEL_LOAD_PA, so
                // the run stays inside this per-GiB l2_directmap_kernel
                // table — that the window does not straddle a 1 GiB
                // boundary is pinned at link time by kernel.ld's "window
                // within a single 1 GiB L2 table" ASSERT (the same pin
                // as the TTBR0 path).
                for (u32 s = 0; s < KERNEL_L3_TABLES; s++)
                    l2_directmap_kernel[kernel_l2_idx + s] =
                        make_table_pte(&l3_directmap_kernel[s * ENTRIES_PER_TABLE]);

                l1_directmap[gib] = make_table_pte(l2_directmap_kernel);
            } else {
                // Other GiBs: 1 GiB R/W + XN block.
                l1_directmap[gib] = make_block_pte_l1(pa, PTE_KERN_RW_BLOCK);
            }
        }
    }

    // P3-Bb: TTBR1 vmalloc range at base VMALLOC_BASE
    // (0xFFFF_8000_0000_0000). Page-grain MMIO mappings populated by
    // mmu_map_mmio at runtime.
    //
    // VA decode for 0xFFFF_8000_0000_0000:
    //   bits 47:39 = 256 → l0_ttbr1[256].
    //   bits 38:30 = 0   → l1_vmalloc[0].
    //   bits 29:21 = 0 or 1 → l2_vmalloc[0 or 1] (2 MiB each).
    //   bits 20:12 = 0..511 → l3_vmalloc[idx] / l3_vmalloc2[idx] (4 KiB).
    //
    // Two L3 tables cover the first 4 MiB of vmalloc (1024 × 4 KiB). Their
    // entries are zero (invalid) until populated by mmu_map_mmio.
    {
        l0_ttbr1[256] = make_table_pte(l1_vmalloc);
        l1_vmalloc[0] = make_table_pte(l2_vmalloc);
        l2_vmalloc[0] = make_table_pte(l3_vmalloc);
        l2_vmalloc[1] = make_table_pte(l3_vmalloc2);
        // l3 entries left zero — populated by mmu_map_mmio post-boot.
        g_vmalloc_next_idx = 0;
    }

    // The kernel stack range: the L3 tables come with the first stack in each.
    {
        l0_ttbr1[KSTACK_L0_INDEX] = make_table_pte(l1_kstack);
        for (u32 i = 0; i < KSTACK_L2_TABLES; i++)
            l1_kstack[i] = make_table_pte(l2_kstack[i]);
    }
}

// ---------------------------------------------------------------------------
// MMU enable. Sets MAIR / TCR / TTBR / SCTLR in the canonical order:
//
//   1. MAIR_EL1 (memory attributes). Must be set before any cacheable
//      mapping is enabled.
//   2. TCR_EL1 (translation control). 48-bit VA (T0SZ=T1SZ=16),
//      4 KiB granule for both halves, IPS=40-bit PA, inner+outer WB
//      cacheable table walks for both halves.
//   3. TTBR0_EL1 = l0_ttbr0 (identity). TTBR1_EL1 = l0_ttbr1 (kernel
//      high half).
//   4. ISB (instruction sync barrier).
//   5. SCTLR_EL1 |= M (MMU on) | C (data cache) | I (instruction cache).
//   6. ISB.
//
// Once SCTLR.M=1, all addresses are translated. We keep PC = load PA
// through the transition (TTBR0 identity covers the kernel image),
// then the boot stub long-branches to the high VA via TTBR1.
// ---------------------------------------------------------------------------

#define TCR_T0SZ_48BIT   (16ull << 0)         // VA size = 64 - 16 = 48
#define TCR_TG0_4K       (0ull  << 14)
#define TCR_SH0_INNER    (3ull  << 12)
#define TCR_ORGN0_WB     (1ull  << 10)
#define TCR_IRGN0_WB     (1ull  << 8)
#define TCR_T1SZ_48BIT   (16ull << 16)
#define TCR_TG1_4K       (2ull  << 30)        // 4 KiB granule (TG1 encoding: 2 = 4K)
#define TCR_SH1_INNER    (3ull  << 28)
#define TCR_ORGN1_WB     (1ull  << 26)
#define TCR_IRGN1_WB     (1ull  << 24)
#define TCR_IPS_36BIT    (1ull  << 32)        // 64 GiB physical max (sufficient)
#define TCR_IPS_40BIT    (2ull  << 32)        // 1 TiB physical max
#define TCR_IPS_VALUE    TCR_IPS_40BIT
#define TCR_AS_16BIT     (1ull  << 36)        // ASID size: 1 = 16-bit (else 8-bit)

#define TCR_VALUE \
    (TCR_T0SZ_48BIT | TCR_TG0_4K | TCR_SH0_INNER | TCR_ORGN0_WB | TCR_IRGN0_WB | \
     TCR_T1SZ_48BIT | TCR_TG1_4K | TCR_SH1_INNER | TCR_ORGN1_WB | TCR_IRGN1_WB | \
     TCR_IPS_VALUE)

#define SCTLR_M  (1ull << 0)
#define SCTLR_C  (1ull << 2)
#define SCTLR_I  (1ull << 12)

// mmu_program_this_cpu — program the MMU registers on the calling CPU
// using the already-built page tables (l0_ttbr0 / l0_ttbr1). Idempotent
// modulo SCTLR.M (the OR-in is harmless when already set).
//
// Called from:
//   1. mmu_enable (primary CPU at boot, after build_page_tables).
//   2. secondary CPUs from start.S after PSCI brings them up — they
//      re-use the primary's tables (the kernel image is shared, the
//      user-VA TTBR0 identity map covers the same low 4 GiB).
//
// SMP coherence: TTBR0 / TTBR1 point at tables the primary builds and
// mutates through CACHEABLE mappings, with NO clean-to-PoC anywhere —
// and that is sound for every walker, because TCR programs the walks
// themselves cacheable + inner-shareable (IRGN/ORGN=WB, SH=Inner
// above): a secondary's table walker participates in coherency and
// observes the primary's dirty table lines directly. (#214: an earlier
// revision of this comment claimed build_page_tables cleans the tables
// "to PoC ... with dc cvau" — false twice over: no such clean exists,
// and CVAU targets PoU, not PoC. Nothing was broken because the WBWA-IS
// walker never needed it.) The genuinely non-coherent accesses on the
// secondary bring-up path are its own MMU-off Device writes in the
// trampoline — confined to the g_cpu_online / g_cpu_stage mailbox
// lines, protocol in thylacine/smp.h.
//
// #214 leaf-ness constraint: this function runs on secondaries with the
// MMU OFF and returns with it ON — a call frame would be PUSHED as a
// non-coherent Device write and POPPED as a cacheable read of possibly
// stale lines. It must remain a frameless register-only leaf: no calls
// (asid_hw_bits below is a static-inline mrs — keep it that way), no
// locals that spill. Verified by disassembly at #214; re-check if this
// function grows.
void mmu_program_this_cpu(void) {
    u64 tcr = (u64)TCR_VALUE | (asid_hw_bits() == 16u ? TCR_AS_16BIT : 0ull);
    __asm__ __volatile__(
        "msr mair_el1, %0\n"
        "msr tcr_el1, %1\n"
        "msr ttbr0_el1, %2\n"
        "msr ttbr1_el1, %3\n"
        "isb\n"
        // R6-B F120: invalidate any stale TLB entries before SCTLR.M=1.
        // Cold-boot TLB contents are architecturally UNKNOWN per ARM ARM
        // D5.7; firmware/EL3 SHOULD have flushed before EL2/EL1 entry
        // but this is an assumption. Pre-P3-Bb the same omission was
        // tolerable because TTBR0 identity covered all addresses; P3-Bb
        // introduces NEW page tables (l1_directmap, l3_vmalloc) whose
        // surface a poisoned TLB could corrupt. tlbi vmalle1is +
        // dsb ish + isb removes the firmware-trust assumption.
        //
        // #214: ic iallu extends F120's no-firmware-trust to the I-side.
        // Cold bring-up I-cache content is the same class of assumption
        // on PSCI/KVM/EL3 as the TLB, and the v8.0 floor (A72 — no
        // FEAT_DIC/IDC) makes a stale I-line a real hazard no emulated
        // substrate (no cache model) could ever surface. The dsb ish +
        // isb below complete both invalidates before SCTLR turns
        // M|C|I on.
        "tlbi vmalle1is\n"
        "ic iallu\n"
        "dsb ish\n"
        "isb\n"
        "mrs x9, sctlr_el1\n"
        "orr x9, x9, %4\n"
        "msr sctlr_el1, x9\n"
        "isb\n"
        // RW-1 B-F1 (the tcr local above): TCR_EL1.AS = 1 (16-bit ASIDs)
        // when the CPU reports ID_AA64MMFR0_EL1.ASIDBits == 0b0010, else
        // 0 (8-bit). Each CPU reads its own register; ARM requires a
        // uniform ASID width system-wide.
        :: "r" ((u64)MAIR_VALUE),
           "r" (tcr),
           "r" ((u64)(uintptr_t)l0_ttbr0),
           "r" ((u64)(uintptr_t)l0_ttbr1),
           "r" ((u64)(SCTLR_M | SCTLR_C | SCTLR_I))
        : "x9", "memory"
    );
}

void mmu_enable(u64 slide) {
    build_page_tables(slide);
    mmu_program_this_cpu();

    // After this point, all loads/stores go through the page tables.
    // PC is still load PA via TTBR0; the boot stub now long-branches
    // to the high VA via TTBR1 and continues from there.
}

static inline void dsb_ish(void)   { __asm__ __volatile__("dsb ish"   ::: "memory"); }
static inline void dsb_ishst(void) { __asm__ __volatile__("dsb ishst" ::: "memory"); }
static inline void isb(void)       { __asm__ __volatile__("isb"       ::: "memory"); }
static inline void tlbi_vmalle1is(void) {
    __asm__ __volatile__("tlbi vmalle1is" ::: "memory");
}

// =============================================================================
// P3-Bda: retire TTBR0 identity map.
// =============================================================================

void mmu_retire_ttbr0_identity(void) {
    // Zero every L2 entry across all 4 L2 tables (l2_ttbr0[0..3] each
    // holds 512 entries covering 1 GiB). After this, the TTBR0 walk for
    // any low VA reaches l2_ttbr0[gib][idx] = 0 and faults (translation
    // fault at L2). The L0 + L1 tables stay populated so TTBR0_EL1 can
    // continue pointing at l0_ttbr0 — the walk goes one level deeper
    // before hitting the invalid entry.
    //
    // Per ARM ARM B2.7.1 break-before-make: zero the entries, drain the
    // stores, broadcast TLB invalidate (inner-shareable, all CPUs),
    // wait for completion, ISB to discard speculative translations on
    // this CPU.
    for (int gib = 0; gib < 4; gib++) {
        for (int j = 0; j < ENTRIES_PER_TABLE; j++) {
            l2_ttbr0[gib][j] = 0;
        }
    }
    dsb_ishst();
    tlbi_vmalle1is();
    dsb_ish();
    isb();
}

// ---------------------------------------------------------------------------
// P3-Bb: mmu_map_mmio — page-grain MMIO mapping in vmalloc range.
// ---------------------------------------------------------------------------
//
// Allocates `n_pages = ceil(size / PAGE_SIZE)` consecutive entries in
// l3_vmalloc starting at g_vmalloc_next_idx. Each entry maps the
// corresponding 4 KiB chunk of `[pa..pa+size)` with Device-nGnRnE
// attributes (PTE_DEVICE_RW). Returns the kernel VA of the first byte.
//
// `pa` must be 4 KiB-aligned (extincts otherwise). `size` is rounded
// up to PAGE_SIZE. Returns NULL if the vmalloc l3 table runs out of
// entries (logged but not fatal — the caller decides).
//
// Threading: at v1.0 P3-Bb mmu_map_mmio is called only from boot_main
// (single-threaded). The bump cursor is not lock-protected. Phase 3+
// callers from other contexts (driver init, exec) need to acquire a
// vmalloc lock before calling. Documented as a trip-hazard.
//
// R6-B F121: TLB flush issued post-PTE-write. Some ARMv8 implementations
// cache invalid PTEs in the TLB (per ARM ARM D5.7 implementation-defined);
// secondary CPUs that already walked TTBR1 may TLB-cache the prior-zero
// entry. After populating real PTEs, broadcast `tlbi vmalle1is` removes
// any stale invalid entry. Cost is one flush per call (rare; boot-time
// only at v1.0).

void *mmu_map_mmio(paddr_t pa, size_t size) {
    if (size == 0) return NULL;
    if (pa & (PAGE_SIZE - 1)) {
        extinction("mmu_map_mmio: pa not page-aligned");
    }
    if (pa + size < pa) {
        extinction("mmu_map_mmio: pa + size overflow");
    }
    // R6-B F118: the PA must fit what a translation may output; a leaf past
    // it takes an address size fault on first use.
    if ((pa + size - 1) >> mmu_pa_bits()) {
        extinction("mmu_map_mmio: PA exceeds the physical address size");
    }
    // RW-1 F4: the page-round below wraps for size within PAGE_SIZE-1 of
    // SIZE_MAX (aligned_size -> tiny, n_pages -> tiny), mapping far fewer
    // pages than asked. The pa+size guard above catches only the pa+size
    // wrap, not this one. Mirror burrow_create_anon's guard. Dormant
    // (callers are boot-time DTB-derived sizes) but a real wrap.
    if (size > SIZE_MAX - (PAGE_SIZE - 1)) {
        extinction("mmu_map_mmio: size overflow");
    }

    size_t aligned_size = (size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    u32 n_pages = (u32)(aligned_size >> PAGE_SHIFT);

    // R6-B F117: subtraction-form bound. Cannot wrap; safe even if
    // ENTRIES_PER_TABLE were reduced or g_vmalloc_next_idx grew.
    if (n_pages > VMALLOC_MMIO_ENTRIES - g_vmalloc_next_idx) {
        // Out of vmalloc space. v1.0 doesn't expand; extinct loudly so
        // the bound is visible (rather than silent NULL return that a
        // caller might dereference).
        extinction("mmu_map_mmio: vmalloc MMIO pool exhausted (>1024 4-KiB pages)");
    }

    u32 start_idx = g_vmalloc_next_idx;
    for (u32 i = 0; i < n_pages; i++) {
        u32 idx = start_idx + i;
        paddr_t page_pa = pa + ((paddr_t)i << PAGE_SHIFT);
        // Two contiguous L3 tables back the window: [0,512) -> l3_vmalloc,
        // [512,1024) -> l3_vmalloc2. A single mapping may straddle the
        // boundary; each page is placed by its own global index. The
        // returned VA stays contiguous because l2_vmalloc[0]/[1] map
        // adjacent 2 MiB windows.
        u64 *tbl = (idx < ENTRIES_PER_TABLE) ? l3_vmalloc : l3_vmalloc2;
        tbl[idx % ENTRIES_PER_TABLE] = make_page_pte_l3(page_pa, PTE_DEVICE_RW);
    }
    g_vmalloc_next_idx += n_pages;

    // R6-B F121: drain stores then flush TLB to remove any cached invalid
    // entries on secondary CPUs that walked TTBR1 prior to this call.
    dsb_ishst();
    __asm__ __volatile__("tlbi vmalle1is" ::: "memory");
    __asm__ __volatile__("dsb ish"        ::: "memory");
    __asm__ __volatile__("isb"            ::: "memory");

    return (void *)(uintptr_t)(VMALLOC_BASE + ((u64)start_idx << PAGE_SHIFT));
}

// ---------------------------------------------------------------------------
// W1.5: boot-time .text patching for the alternatives framework.
//
// mmu_patch_text writes `n` bytes from `src` over kernel .text at `dst` (a
// canonical RO+X high VA) WITHOUT ever making an executable page writable.
// It maps a transient RW-not-X alias of the target page at a dedicated
// scratch VA, writes through the alias, does the ARM-ARM-B2 instruction-
// cache maintenance, and tears the alias down. The canonical RO+X mapping
// and the RO+XN direct-map alias are untouched throughout, so no page is
// ever writable AND executable -- I-12 holds at mapping granularity
// (PORTABILITY.md 4.5).
//
// Boot-only, single-CPU, DAIF-masked (apply_alternatives holds the mask), so
// no other agent executes `dst` during the [write .. isb] window and the
// dedicated scratch slot needs no lock. A region spanning a page boundary
// is handled by looping per page. extincts on an AT translation failure
// (dst not mapped) -- a patch entry not pointing into mapped .text is a
// build/link bug, not a runtime condition.
//
// Coverage note: at W1.5 every routed site is 4-aligned and <= 16 bytes,
// none within 16 bytes of a page end, so the cross-page chunk loop is
// correct-by-construction but UNEXERCISED. A future replacement that
// straddles a page (a multi-instruction LSE form) is its first live use and
// owes a targeted unit test.
// ---------------------------------------------------------------------------

// One reserved L3 vmalloc entry, used only by the patch pass. Lazily
// claimed on first use (a single bump of the boot-time cursor) and reused
// for every page, so the whole pass consumes exactly one vmalloc slot.
static u64 *g_patch_l3_slot;
static u64  g_patch_scratch_va;

static void patch_scratch_init(void) {
    if (g_patch_scratch_va) return;
    if (g_vmalloc_next_idx >= VMALLOC_MMIO_ENTRIES)
        extinction("mmu_patch: vmalloc pool exhausted reserving patch scratch");
    u32 idx = g_vmalloc_next_idx++;
    u64 *tbl = (idx < ENTRIES_PER_TABLE) ? l3_vmalloc : l3_vmalloc2;
    g_patch_l3_slot    = &tbl[idx % ENTRIES_PER_TABLE];
    g_patch_scratch_va = VMALLOC_BASE + ((u64)idx << PAGE_SHIFT);
}

// VA -> PA via the hardware stage-1 EL1-read translation. Works for any
// alias and any KASLR slide (no assumption about the link-VA -> load-PA
// delta). .text is readable (RX), so s1e1r succeeds.
static paddr_t patch_kva_to_pa(uintptr_t va) {
    u64 par;
    __asm__ __volatile__(
        "at s1e1r, %1\n"
        "isb\n"
        "mrs %0, par_el1\n"
        : "=r"(par) : "r"(va) : "memory");
    if (par & 1ull)                       // PAR_EL1.F = 1 -> translation fault
        extinction("mmu_patch: AT s1e1r translation fault on .text VA");
    return (paddr_t)((par & 0x0000FFFFFFFFF000ull) | (va & 0xFFFull));
}

// Map the 4 KiB page containing `page_pa` RW+PXN+UXN at the scratch VA. The
// slot was invalidated (+ TLB-flushed) by the prior patch_unmap, so this
// invalid->valid transition needs no break-before-make.
static u8 *patch_map(paddr_t page_pa) {
    patch_scratch_init();
    *g_patch_l3_slot = make_page_pte_l3(page_pa, PTE_KERN_RW);
    dsb_ishst();
    __asm__ __volatile__("isb" ::: "memory");
    return (u8 *)(uintptr_t)g_patch_scratch_va;
}

static void patch_unmap(void) {
    *g_patch_l3_slot = 0;
    // Break: invalidate the PTE then drop any cached translation for the
    // scratch VA so the next patch_map's fresh PA is not shadowed by the
    // stale entry. vmalle1is matches the codebase idiom (inner-shareable
    // broadcast); cost is irrelevant at boot.
    dsb_ishst();
    __asm__ __volatile__("tlbi vmalle1is" ::: "memory");
    dsb_ish();
    __asm__ __volatile__("isb" ::: "memory");
}

// Instruction-cache maintenance to PoU for the modified range (ARM ARM
// B2.4). The write landed in the D-cache via `scratch`; clean it to the
// point-of-unification (data caches behave as PIPT, so cleaning through
// `scratch` cleans the line), then invalidate the I-cache by the canonical VA
// -- the VA the kernel fetches through, which is right whatever the I-cache's
// indexing. Stride by the implemented line sizes from CTR_EL0.
static void patch_sync_icache(const void *scratch, const void *canon, u32 len) {
    u64 ctr;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    u32 dline = 4u << ((u32)(ctr >> 16) & 0xF);   // DminLine (words -> bytes)
    u32 iline = 4u << ((u32)ctr & 0xF);           // IminLine
    uintptr_t s = (uintptr_t)scratch, send = s + len;
    for (uintptr_t p = s & ~(uintptr_t)(dline - 1); p < send; p += dline)
        __asm__ __volatile__("dc cvau, %0" :: "r"(p) : "memory");
    dsb_ish();
    uintptr_t c = (uintptr_t)canon, cend = c + len;
    for (uintptr_t p = c & ~(uintptr_t)(iline - 1); p < cend; p += iline)
        __asm__ __volatile__("ic ivau, %0" :: "r"(p) : "memory");
    dsb_ish();
    __asm__ __volatile__("isb" ::: "memory");
}

// Instruction-cache sync of a range written through `addr` (page.h contract).
// `addr` is usually the DIRECT-MAP alias of a page that EL0 will fetch through
// a different VA. The clean is right through any alias (data caches behave as
// PIPT). The invalidate by `addr` is right only on a PIPT I-cache: a VIPT one
// indexes its lines by the VA they were fetched through, so an invalidate by the
// direct-map VA can miss the user's exec-VA lines. On such a part the whole
// I-cache is invalidated instead, broadcast to the Inner Shareable domain
// (Linux's sync_icache_aliases).
void arch_icache_sync_range(const void *addr, size_t len) {
    if (len == 0) return;
    u64 ctr;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    u32 dline = 4u << ((u32)(ctr >> 16) & 0xF);   // DminLine (words -> bytes)
    u32 iline = 4u << ((u32)ctr & 0xF);           // IminLine
    uintptr_t s = (uintptr_t)addr, end = s + len;
    for (uintptr_t p = s & ~(uintptr_t)(dline - 1); p < end; p += dline)
        __asm__ __volatile__("dc cvau, %0" :: "r"(p) : "memory");
    dsb_ish();
#ifdef KERNEL_TESTS
    __atomic_add_fetch(&g_icache_sync_calls_for_test, 1, __ATOMIC_RELAXED);
#endif
    if (hw_icache_aliasing()) {
#ifdef KERNEL_TESTS
        __atomic_add_fetch(&g_icache_sync_all_for_test, 1, __ATOMIC_RELAXED);
#endif
        __asm__ __volatile__("ic ialluis" ::: "memory");
    } else {
        for (uintptr_t p = s & ~(uintptr_t)(iline - 1); p < end; p += iline)
            __asm__ __volatile__("ic ivau, %0" :: "r"(p) : "memory");
    }
    dsb_ish();
    __asm__ __volatile__("isb" ::: "memory");
}

void mmu_patch_text(void *dst, const void *src, u32 n) {
    const u8 *s = (const u8 *)src;
    u8 *d = (u8 *)dst;
    while (n) {
        uintptr_t va = (uintptr_t)d;
        u32 page_off = (u32)(va & (PAGE_SIZE - 1));
        u32 chunk = (u32)(PAGE_SIZE - page_off);
        if (chunk > n) chunk = n;
        paddr_t pa = patch_kva_to_pa(va);
        u8 *scratch = patch_map(pa & ~(paddr_t)(PAGE_SIZE - 1));
        u8 *wp = scratch + page_off;
        for (u32 i = 0; i < chunk; i++) wp[i] = s[i];
        patch_sync_icache(wp, d, chunk);
        patch_unmap();
        d += chunk; s += chunk; n -= chunk;
    }
}

#include <thylacine/page.h>

#include "../../mm/phys.h"

// Build a table descriptor from an explicit PA. The `make_table_pte`
// helper above takes a pointer (used at boot when PC == load PA so
// pointer arithmetic IS the PA); this variant takes a PA directly,
// which is what runtime-allocated tables produce via page_to_pa.
static inline u64 make_table_pte_pa(paddr_t pa) {
    return pa | PTE_VALID | PTE_TYPE_TABLE;
}

// The operand of an invalidate by VA of one kernel page: VA[55:12] in bits [43:0]
// with every bit above zero. A TTBR1 VA shifted right by 12 carries ones into
// [47:44], the FEAT_TTL level hint, and a wrong hint lets the invalidate miss the
// entry.
static inline u64 kernel_tlbi_operand(u64 va) {
    return (va >> 12) & ((1ull << 44) - 1);
}

#ifdef KERNEL_TESTS
// Test hooks: the invalidate operand for a page, and what a privileged read or write
// of `kva` translates to right now -- AT S1E1R or S1E1W, whose answer in PAR_EL1 has
// the fault in bit 0. IRQs are masked across the pair so no handler can replace
// PAR_EL1 between them.
u64 mmu_kernel_tlbi_operand_for_test(u64 va) {
    return kernel_tlbi_operand(va);
}
u64 mmu_translate_for_test(const void *kva, bool write) {
    u64 par;
    irq_state_t s = spin_lock_irqsave(NULL);
    if (write)
        __asm__ __volatile__("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(kva) : "memory");
    else
        __asm__ __volatile__("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(kva) : "memory");
    spin_unlock_irqrestore(NULL, s);
    return par;
}
bool mmu_kva_readable_for_test(const void *kva) {
    return (mmu_translate_for_test(kva, false) & 1ull) == 0;
}
#endif

// =============================================================================
// The kernel stack range (mmu.h).
// =============================================================================
//
// A table, once made, stays. A stack is 1/64 of one, so the most a burst of
// threads can leave behind is 1/256 of the pages those stacks held; freeing one
// would mean invalidating walk caches for a table a peer may be about to fill.
// Linux's vmalloc keeps its page tables for the same reason. They come out of the
// reserve (mm/phys.h), bounded by the pool's own bound on threads.
//
// Mapping is invalid to valid, so it invalidates nothing (a translation fault is
// never cached). The new stack's first user may be a peer, and it got there
// through a publish that the dsb below is ordered before.

static spin_lock_t g_kstack_table_lock = SPIN_LOCK_INIT;   // a leaf
#ifdef KERNEL_TESTS
static u64 g_kstack_changes_for_test;
static u32 g_kstack_tables_for_test;
u64 mmu_kstack_changes_for_test(void) {
    return __atomic_load_n(&g_kstack_changes_for_test, __ATOMIC_RELAXED);
}
u32 mmu_kstack_tables_for_test(void) {
    return __atomic_load_n(&g_kstack_tables_for_test, __ATOMIC_RELAXED);
}
#endif

static u64 *kstack_l2_entry(u64 va) {
    u64 off = va - KSTACK_RANGE_BASE;
    if (va < KSTACK_RANGE_BASE || off >= KSTACK_RANGE_SIZE)
        extinction_with_addr("an address outside the kernel stack range", (uintptr_t)va);
    return &l2_kstack[off >> 30][(off >> BLOCK_SHIFT_L2) & (ENTRIES_PER_TABLE - 1u)];
}

static u64 *kstack_table_of(u64 l2e) {
    return (u64 *)pa_to_kva((paddr_t)(l2e & 0x0000FFFFFFFFF000ull));
}

static u64 *kstack_l3_make(u64 va) {
    u64 *slot = kstack_l2_entry(va);
    u64 e = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (e) return kstack_table_of(e);

    struct page *pg = alloc_pages(0, KP_ZERO);
    if (!pg) return NULL;
    paddr_t pa = page_to_pa(pg);
    dsb_ishst();    // a walker that finds the table finds it zeroed

    irq_state_t s = spin_lock_irqsave(&g_kstack_table_lock);
    e = *slot;
    if (!e) {
        e = make_table_pte_pa(pa);
        __atomic_store_n(slot, e, __ATOMIC_RELEASE);
        dsb_ishst();
        pg = NULL;
#ifdef KERNEL_TESTS
        __atomic_add_fetch(&g_kstack_tables_for_test, 1u, __ATOMIC_RELAXED);
#endif
    }
    spin_unlock_irqrestore(&g_kstack_table_lock, s);
    if (pg) free_pages(pg, 0);      // a peer's creator got there first
    return kstack_table_of(e);
}

bool mmu_kstack_map(u64 va, const paddr_t *pa, unsigned n) {
    u64 *l3 = kstack_l3_make(va);
    if (!l3) return false;
    u32 idx = (u32)((va >> PAGE_SHIFT) & (ENTRIES_PER_TABLE - 1u));
    for (unsigned i = 0; i < n; i++) {
        if (__atomic_load_n(&l3[idx + i], __ATOMIC_RELAXED) & PTE_VALID)
            extinction_with_addr("kstack map over a page already mapped",
                                 (uintptr_t)(va + (u64)i * PAGE_SIZE));
        __atomic_store_n(&l3[idx + i], make_page_pte_l3(pa[i], PTE_KERN_RW), __ATOMIC_RELAXED);
    }
    dsb_ishst();
    isb();
#ifdef KERNEL_TESTS
    __atomic_add_fetch(&g_kstack_changes_for_test, 1u, __ATOMIC_RELAXED);
#endif
    return true;
}

void mmu_kstack_unmap(u64 va, paddr_t *pa, unsigned n) {
    u64 e = __atomic_load_n(kstack_l2_entry(va), __ATOMIC_ACQUIRE);
    if (!e) extinction_with_addr("kstack unmap with no table", (uintptr_t)va);
    u64 *l3 = kstack_table_of(e);
    u32 idx = (u32)((va >> PAGE_SHIFT) & (ENTRIES_PER_TABLE - 1u));
    for (unsigned i = 0; i < n; i++) {
        u64 pte = __atomic_load_n(&l3[idx + i], __ATOMIC_RELAXED);
        if (!(pte & PTE_VALID))
            extinction_with_addr("kstack unmap of a page that is not mapped", (uintptr_t)va);
        pa[i] = (paddr_t)(pte & 0x0000FFFFFFFFF000ull);
        __atomic_store_n(&l3[idx + i], 0ull, __ATOMIC_RELAXED);
    }
    dsb_ishst();
    for (unsigned i = 0; i < n; i++)
        __asm__ __volatile__("tlbi vaae1is, %0"
                             :: "r" (kernel_tlbi_operand(va + (u64)i * PAGE_SIZE))
                             : "memory");
    dsb_ish();
    isb();
#ifdef KERNEL_TESTS
    __atomic_add_fetch(&g_kstack_changes_for_test, 1u, __ATOMIC_RELAXED);
#endif
}

#ifdef KERNEL_TESTS
// Whether the 2 MiB of the direct map holding `pa` is page-mapped: l1_directmap[gib]
// and the covering L2 entry are both table descriptors. False for PAs outside the
// direct map. Nothing writes a direct-map leaf at runtime, so this is true only of
// the kernel's window, and everything else keeps the blocks build_page_tables gave it.
bool mmu_directmap_is_pagemapped(paddr_t pa) {
    u32 gib = (u32)(pa >> BLOCK_SHIFT_L1);
    if (gib < 1 || gib > 8) return false;

    u64 l1e = l1_directmap[gib];
    if (!(l1e & PTE_VALID) || !(l1e & PTE_TYPE_TABLE)) return false;

    u64 *l2 = (u64 *)pa_to_kva(l1e & ~0xFFFull);
    u32 l2_idx = (u32)((pa >> BLOCK_SHIFT_L2) & 0x1ff);
    u64 l2e = l2[l2_idx];
    return (l2e & PTE_VALID) && (l2e & PTE_TYPE_TABLE);
}
#endif // KERNEL_TESTS

// =============================================================================
// P3-Bcb / P3-Db: per-Proc translation table allocator + recursive teardown.
// =============================================================================
//
// proc_pgtable_create:
//   Allocate one 4 KiB page from buddy (KP_ZERO so all 512 L0 entries
//   are invalid — no user mappings yet). Return its PA, which caller
//   writes into struct Proc.pgtable_root. The PA is also what's loaded
//   into TTBR0_EL1 at context switch (P3-Bd).
//
// proc_pgtable_destroy (P3-Db extension closing trip-hazard #116):
//   Walk the L0 → L1 → L2 → L3 tree, freeing every sub-table reachable
//   from a table descriptor. L3 entries are LEAF page descriptors that
//   point at BURROW-backed user pages — those pages are owned by the VMA
//   layer (their lifecycle is the BURROW refcount, freed at vma_drain →
//   burrow_release_mapping). The pgtable walk does NOT free leaf pages;
//   it frees only the table pages themselves (L1, L2, L3 sub-tables
//   plus the L0 root).
//
//   Pre-P3-Db (P3-Bcb baseline) only freed the L0 page. That was sound
//   because no path populated user-half PTEs (vma_alloc didn't install
//   PTEs — it only refcounted the BURROW). At P3-Db burrow_map still doesn't
//   install PTEs (demand paging via P3-Dc does), so today's tree
//   continues to have no sub-tables; the walk is no-op-on-empty. The
//   walk is wired in advance of P3-Dc so the lifecycle is correct
//   from the moment PTE installation arrives.
//
// Address-space coverage (TTBR0 user-half, 48-bit VA, 4-KiB granule):
//   - L0 covers VA[47:39]: 512 entries, each 512 GiB.
//   - L1 covers VA[38:30]: 512 entries, each 1 GiB.
//   - L2 covers VA[29:21]: 512 entries, each 2 MiB. Block descriptors
//     allowed at L2 (2-MiB user mappings); v1.0 P3-Db doesn't issue
//     them — vma_alloc / demand-paging produce L3 pages — but the walk
//     handles a future block-at-L2 by NOT recursing into a block
//     descriptor (block has PTE_TYPE_BLOCK = 0; table has PTE_TYPE_TABLE
//     = 1).
//   - L3 covers VA[20:12]: 512 entries, each 4 KiB. ALL valid L3 entries
//     are page descriptors (leaves) — the walk never recurses past L3.
//
// Free order: bottom-up (L3 → L2 → L1 → L0). Each level walks its 512
// entries; for any table descriptor, recurses into the next level then
// frees the page. Block / leaf / invalid entries are skipped (no walk,
// no free).
//
// Idempotent on root == 0 (kproc never allocates a page table; its
// pgtable_root is 0 forever).
//
// Cost: bounded by the number of sub-tables that were installed. An
// empty tree (no user pages ever mapped) has only the L0 itself.
// A fully-populated 4-GiB user space has ~4 L1 sub-tables + ~4096 L2
// + ~2 million L3 — but realistic v1.0 userspace processes touch a
// few segments + a stack, so a handful of L3 sub-tables. The walk is
// O(walked entries); the cap on iterations is 512^4 ≈ 64 billion,
// reached only by an exhaustive map. The walker DOES short-circuit
// past invalid entries within each level, so the practical cost is
// proportional to populated-only entries.
//
// Per ARM ARM D5.7: a freed translation table whose old PA was
// referenced by a (now-being-torn-down) translation regime should not
// be reused for a different mapping until any cached translations are
// invalidated. The Proc lifecycle handles this independently of the
// pgtable walker (RW-1 B-F1, the rolling-ASID model):
//   - proc.c::wait_pid spun on `ct->on_cpu == 0` before reaping, so no
//     CPU is mid-walk against this Proc's TTBR0 at proc_free time -- and
//     no live CPU holds this dead Proc's TTBR0 at all, so no CPU
//     translates under its ASID or walks its (now-freed) tables.
//   - stale leaf entries are harmless rather than absent. Nothing
//     invalidates them at teardown -- the drain frees Vma structs and
//     drops Burrow mapping refs and issues NO TLBI (measured at L-2;
//     an earlier version of this comment claimed an all-ASID
//     `tlbi vaae1is` that does not exist). What makes them
//     unreachable is that every user PTE is non-global (PTE_NG), so
//     each is tagged with this address space's own ASID.
//   - the Proc's hardware ASID value stays RESERVED in the current
//     generation until the next rollover; any eventual reuse is gated by
//     the rollover's per-CPU flush_pending local flush. So a recycled
//     ASID never goes live over stale entries for this Proc.
// The walker may therefore free table pages without per-walk TLB ops.
// (There is no per-Proc asid_free in the rolling model -- the old F4
// asid_free-before-destroy ordering is moot; see proc.c::proc_free.)

// F4 (audit-r-memory-model, P2): before each table page goes back to
// the buddy, zero its contents. L3 entries are LEAF page descriptors
// holding PAs of user pages (owned by the VMA layer; we do NOT free
// those PAs here — only the table page itself). Were we to free the
// L3 page with the leaf PTE bit-pattern intact, the recycled page
// would carry PA_user values; if buddy hands the page out as a slab
// or a non-zeroed user mapping, those PAs become an info-leak vector
// (Spectre-class speculative reads through the freed slot's bytes).
// Same logic at L2/L1 for table-pointer bytes. Zeroing PAGE_SIZE
// bytes per freed table page is microseconds; the bound is the number
// of installed tables (a few hundred for typical Procs).
static inline void clear_page_then_free(paddr_t pa) {
    u64 *p = (u64 *)pa_to_kva(pa);
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) p[i] = 0;
    // F5-style barrier: drain the clearing stores into the inner-
    // shareable domain before the page goes back to the buddy
    // free-list (so the next allocator sees zeroes regardless of CPU).
    __asm__ __volatile__("dsb ish" ::: "memory");
    free_pages(pa_to_page(pa), 0);
}

// `n` counts the L3 tables that went. A space has as many as its budget allows, one for
// each page of a program that touches one page in 2 MiB, so they offer the CPU.
static void l3_walk_and_free(paddr_t l3_pa, size_t *n) {
    // L3 entries are LEAF page descriptors. We do NOT free the pages
    // they point at — those belong to the VMA layer (BURROW refcount).
    // We zero + free only the L3 table page itself (F4 hardening).
    clear_page_then_free(l3_pa);
    sched_loop_offer((*n)++);
}

static void l2_walk_and_free(paddr_t l2_pa, size_t *n) {
    u64 *l2 = (u64 *)pa_to_kva(l2_pa);
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        u64 e = l2[i];
        if (!(e & PTE_VALID)) continue;
        // Block descriptor at L2 (2 MiB block) — leaf, no sub-table.
        // Skip the recurse but no free needed (block points at user
        // pages owned by VMA layer, same as L3 leaf pages).
        if (!(e & PTE_TYPE_TABLE)) continue;
        paddr_t l3_pa = e & ~0xFFFull;
        l3_walk_and_free(l3_pa, n);
    }
    clear_page_then_free(l2_pa);
}

static void l1_walk_and_free(paddr_t l1_pa, size_t *n) {
    u64 *l1 = (u64 *)pa_to_kva(l1_pa);
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        u64 e = l1[i];
        if (!(e & PTE_VALID)) continue;
        if (!(e & PTE_TYPE_TABLE)) continue;     // 1 GiB block → leaf
        paddr_t l2_pa = e & ~0xFFFull;
        l2_walk_and_free(l2_pa, n);
    }
    clear_page_then_free(l1_pa);
}

paddr_t proc_pgtable_create(void) {
    struct page *l0_pg = alloc_pages(0, KP_ZERO);
    if (!l0_pg) return 0;
    return page_to_pa(l0_pg);
}

// =============================================================================
// P3-Dc: user-mode leaf PTE installer + helpers.
// =============================================================================

#include <thylacine/vma.h>          // VMA_PROT_* bits
#include <thylacine/addrspace.h>    // B-1a' audit F1: the table charge (addrspace_charge_table)
#ifdef KERNEL_TESTS
#include <thylacine/thread.h>       // the test counter keys on current_thread()
#endif

// Build a user-mode L3 page descriptor from a PA + VMA prot bits.
// Encoding (ARM ARM D5.4.1):
//   - VALID + TYPE_PAGE: leaf at L3.
//   - SH_INNER + ATTR_IDX_NORMAL_WB + AF + nG: standard cacheable user.
//   - PXN: kernel never executes user pages (defense-in-depth across
//     ARCH §28 I-12 layers).
//   - AP / UXN derived from prot:
//
//        prot              AP[2:1]      PXN  UXN  meaning
//        ------------      ----------   ---  ---  -----------------
//        VMA_PROT_R        AP_RO_ANY    1    1    user-readonly, no exec
//        VMA_PROT_RW       AP_RW_ANY    1    1    user-RW, no exec
//        VMA_PROT_RX       AP_RO_ANY    1    0    user-readonly, user exec
//        VMA_PROT_EXEC     AP_RO_EL1    1    0    user execute-only (no EL0
//                                                 read or write; B-2b)
//        VMA_PROT_W only   (rejected at vma_alloc; W without R is invalid)
//        VMA_PROT_W|X      (rejected at vma_alloc; W^X invariant)
//
// W^X (I-12) holds by construction: only RX and X have UXN clear, and neither
// is writable at EL0. RW + EXEC is rejected at the VMA layer. Execute-only
// exists only over a code Burrow (vma_alloc promotes any other X to RX), and
// it hides the page from EL0 only because every kernel read on EL0's behalf
// is unprivileged (uaccess.S) or refuses a leaf EL0 cannot read
// (cross_proc_resolve): AP_RO_EL1 still lets an ordinary EL1 load through.
static inline u64 make_user_pte_l3(paddr_t pa, u32 prot, u32 mair_idx) {
    // Defense-in-depth (SF1): mair_idx names the 3-bit AttrIndx field and must
    // be a DEFINED MAIR byte (0..3). Every caller passes a validated index --
    // the bool wrapper yields WB/Device, burrow_create_hostmem rejects anything
    // but WB/NC, the fault arm reads a create-time-validated hostmem_mair -- but
    // a future caller passing more would select an unimplemented attribute
    // (4..7) or overflow the field (>=8). Reject loudly at the encoder rather
    // than emit a corrupt PTE.
    if (mair_idx > MAIR_IDX_NORMAL_WT) {
        extinction("make_user_pte_l3: mair_idx out of the defined MAIR range");
    }
    // W^X / I-12 defense-in-depth at the PTE encoder: an executable
    // mapping is only ever legitimate on cacheable Normal-WB RAM (a code
    // page). EXEC on Device-nGnRnE is architecturally meaningless (ARM ARM
    // B2.7.2: instruction fetch from device memory is implementation-
    // defined), and EXEC on Normal-NC (the write-combining host-visible
    // index, V-2) is never wanted -- both indicate a caller that bypassed
    // the VMA/share layer (which reject W^X and reject X on shares). The
    // syscall layer already limits MMIO/HOSTMEM prot to R|W; this is the
    // encoder-level backstop -- hard-reject rather than emit a UB or
    // unintended-exec PTE. Widened from the old bool device-flag so the
    // guard now confines EXEC to NORMAL_WB rather than just excluding
    // Device.
    if ((prot & VMA_PROT_EXEC) && mair_idx != MAIR_IDX_NORMAL_WB) {
        extinction("make_user_pte_l3: EXEC requires Normal-WB (cacheable); "
                   "Device/NC exec rejected (W^X/I-12; ARM ARM B2.7.2)");
    }
    // P4-Ic2 (widened at V-2): the caller passes the MAIR attribute index
    // directly (mmu.h MAIR_IDX_*):
    //   NORMAL_WB  — cacheable RAM (BURROW_TYPE_ANON/CODE/DMA; the default).
    //   DEVICE     — device-nGnRnE (non-Gathering, non-Reordering, non-Early-
    //                write-ack) for MMIO registers so the CPU never merges /
    //                reorders / coalesces accesses (BURROW_TYPE_MMIO).
    //   NORMAL_NC  — Normal non-cacheable / write-combining for host-visible
    //                shared memory (BURROW_TYPE_HOSTMEM, V-2), so the guest can
    //                request the host-dictated attribute exactly.
    // For Device memory the SH (shareability) bits are architecturally
    // ignored by the MMU (ARM ARM D5.2.5) but we still set SH_INNER for
    // consistency with the rest of our PTE encoding. Executable PTEs are
    // confined to NORMAL_WB by the EXEC guard above.
    u32 attr_idx = mair_idx;
    u64 pte = (pa & ~(PAGE_SIZE - 1)) |
              PTE_VALID | PTE_TYPE_PAGE |
              PTE_ATTR_IDX(attr_idx) |
              PTE_SH_INNER |
              PTE_AF |
              PTE_NG |
              PTE_PXN;
    if (prot & VMA_PROT_WRITE) {
        pte |= PTE_AP_RW_ANY;        // RW EL0+EL1
    } else if (prot & VMA_PROT_READ) {
        pte |= PTE_AP_RO_ANY;        // RO EL0+EL1
    } else {
        pte |= PTE_AP_RO_EL1;        // no EL0 data access: X-only, or none
    }
    if (!(prot & VMA_PROT_EXEC)) {
        pte |= PTE_UXN;              // user cannot execute
    }
    return pte_wxe_checked(pte, "PTE violates W^X at install (user page)");
}

#if defined(THYLACINE_FAULT_TEST_wxe_install_kernel) || \
    defined(THYLACINE_FAULT_TEST_wxe_install_block) || \
    defined(THYLACINE_FAULT_TEST_wxe_install_gib) || \
    defined(THYLACINE_FAULT_TEST_wxe_install_user)
void mmu_fault_test_wxe_install(void) {
    // One encoder per variant, each handed a writable attribute with an
    // execute-never bit cleared. The user leg asks for prot W|X, which both
    // install entries refuse before they encode: a regression that reached the
    // encoder is what it stands in for.
#if defined(THYLACINE_FAULT_TEST_wxe_install_user)
    volatile u64 pte = make_user_pte_l3(0, VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC,
                                        MAIR_IDX_NORMAL_WB);
#elif defined(THYLACINE_FAULT_TEST_wxe_install_block)
    volatile u64 pte = make_block_pte_l2(0, PTE_KERN_RW_BLOCK & ~PTE_UXN);
#elif defined(THYLACINE_FAULT_TEST_wxe_install_gib)
    volatile u64 pte = make_block_pte_l1(0, PTE_KERN_RW_BLOCK & ~PTE_PXN);
#else
    volatile u64 pte = make_page_pte_l3(0, PTE_KERN_RW & ~PTE_PXN);
#endif
    (void)pte;
}
#endif

// Convenience wrapper preserving the original bool device-flag API: false ->
// Normal-WB (cacheable RAM), true -> Device-nGnRnE (MMIO registers). Kept as
// the common entry so the bool->index mapping lives in ONE place and no caller
// can fat-finger MAIR_IDX_DEVICE -- which is 0, the same bit pattern a bare
// `false` would supply to an index parameter. The index-aware entry below
// (mmu_install_user_pte_attr) is for the V-2 host-visible / write-combining
// (NORMAL_NC) path, which the bool cannot express.
// =============================================================================
// B-1a' audit F1: user page-table pages are CHARGED and RECLAIMED.
// =============================================================================
//
// Every L1 / L2 / L3 table under a user L0 is one page the address space
// caused to exist, so it is charged to that space (addrspace_charge_table:
// page_count under the I-32 cap, plus the pgtable_pages telemetry) and taken
// from the user pool (alloc_user_pages) BEFORE it is linked, exactly as a
// pagemap node is; a refused charge or an empty buddy installs nothing, and
// a table this call linked but could not fill goes back. Uncharged,
// death-reclaimed tables were the hole the round-1 audit named: with the
// reservation cap lifted to the window, one page per 2 MiB touched and
// decommitted left one uncharged, unreclaimable table page per iteration --
// the buddy empty at a charged count of three, the reserve a fiction.
//
// OCCUPANCY lives in the table page's own descriptor, page->refcount --
// ESTABLISHED at 0 when the table is allocated (the buddy hands the head page
// over holding 1), never inherited (the pagemap's rule; page.h's cow_share
// contract): an L3 counts its valid leaves, an L2 its L3 tables, an L1 its L2
// tables. The L0 is not counted and never reclaimed here: one page per
// address space, bounded by the Proc axes like a kernel stack, freed by
// proc_pgtable_destroy. A clear that brings a table to 0 unlinks it from its
// parent, invalidates, frees it (free_pages returns the pool's charge) and
// uncharges it, then asks the same of the parent (user_tables_reclaim). That
// is what turns "emptiness needs a 512-entry scan" -- the reason this file
// used to keep every table until death -- into O(1).
//
// The unlink is a break-before-make on a TABLE descriptor: the parent entry
// is written invalid, `dsb ishst` orders that write before the invalidate,
// `tlbi vaae1is` on one VA under the table drops any translation-walk cache
// entry holding the old descriptor (a by-VA invalidate reaches every cached
// entry that could translate that VA, the intermediate levels included, ARM
// ARM D5.10.1 -- and every leaf beneath was invalidated the same way as it
// was cleared, so nothing under the table is cached), and `dsb ish` waits
// for every CPU before the page can be reused. A table freed while an entry
// in it is still valid would be a translation walk through recycled memory,
// so the free re-reads the 512 entries and extincts on a live one: the
// occupancy count is load-bearing and the scan is its witness, at the cost
// of one page read per table freed.
//
// SERIALISATION: the caller holds the address space's lock across every
// install and uninstall of its tree (the fault path, the detach, the
// decommit, the protect, the clone's phase 1), so the counts are plain
// increments and a parent-entry write never races a peer's walk-and-grow.

static inline struct page *table_page(paddr_t pa) { return pa_to_page(pa); }

// Beside the count, which cache lines of the table hold a valid entry: 8 entries to a line,
// a bit for each of the 64 in page->table_lines. A program can keep one leaf in each of
// many tables, and a walk then reads a line of each and not 512 entries. The root has
// neither count nor lines.
#define TABLE_LINE 8u
_Static_assert(ENTRIES_PER_TABLE == 64u * TABLE_LINE, "page->table_lines has a bit for each line");

static inline void table_entry_put(struct page *pg, u32 i) {
    pg->refcount++;
    pg->table_lines |= 1ull << (i / TABLE_LINE);
}

// `n` entries of the line that entry i is in have been cleared. 0 -> -1 is a miscount that
// would free a live table later.
static void table_entries_gone(struct page *pg, const u64 *table, u32 i, u32 n) {
    if (pg->refcount < n) extinction("user page table occupancy underflow");
    pg->refcount -= n;
    const u64 *line = &table[i & ~(TABLE_LINE - 1u)];
    for (u32 k = 0; k < TABLE_LINE; k++) if (line[k] & PTE_VALID) return;
    pg->table_lines &= ~(1ull << (i / TABLE_LINE));
}

// The first valid entry in [i, stop), or `stop`. An entry read that is not valid is a step;
// when *steps is 0 the next one that would be read is returned, not valid.
static u32 table_next(const u64 *table, u64 lines, u32 i, u32 stop, u32 *steps) {
    while (i < stop) {
        const u64 from = lines >> (i / TABLE_LINE);
        if (!from) break;
        if (!(from & 1u)) {
            i = (i / TABLE_LINE + (u32)__builtin_ctzll(from)) * TABLE_LINE;
            continue;
        }
        do {
            if ((table[i] & PTE_VALID) || *steps == 0) return i;
            (*steps)--;
        } while (++i < stop && i % TABLE_LINE);
    }
    return stop;
}

// One fresh, charged, empty table page, or 0 with nothing changed.
static paddr_t user_table_alloc(struct AddrSpace *as, struct user_stock *stock, bool exempt) {
    struct page *pg;
    if (stock) {
        pg = user_stock_take(stock, true);
        if (!pg) return 0;
        addrspace_table_from_stock(as);
    } else {
        if (!addrspace_charge_table(as, exempt)) return 0;
        pg = alloc_user_pages(0, KP_ZERO, exempt);
        if (!pg) { addrspace_uncharge_table(as); return 0; }
    }
    pg->refcount    = 0;                 // occupancy: ESTABLISHED, never inherited
    pg->table_lines = 0;
    return page_to_pa(pg);
}

#ifdef KERNEL_TESTS
u64            g_user_tlbi_waits_for_test;
struct Thread *g_user_tlbi_owner_for_test;
static void user_tlbi_counted(void) {
    if (g_user_tlbi_owner_for_test == current_thread()) g_user_tlbi_waits_for_test++;
}
#else
static inline void user_tlbi_counted(void) {}
#endif

// Drain a descriptor write, then invalidate by VA (all ASIDs, inner-shareable)
// and wait for it everywhere: the tail every leaf install and clear has
// always had, shared with the table unlink. R7 F129: ARM ARM D5.7.6 permits
// caching INVALID descriptors, so an install needs it as much as a clear.
static inline void user_tlbi_va(u64 vaddr) {
    user_tlbi_counted();
    dsb_ishst();
    __asm__ __volatile__(
        "tlbi vaae1is, %0\n"
        "dsb ish\n"
        "isb\n"
        :: "r" ((u64)vaddr >> 12)        // tlbi VA encoding: bits[55:12] of VA
        : "memory"
    );
}

// The leaves of one L3 table, a bit each.
struct l3_set { u64 word[ENTRIES_PER_TABLE / 64]; };
static inline void l3_set_add(struct l3_set *s, u32 idx3) {
    s->word[idx3 >> 6] |= 1ull << (idx3 & 63u);
}

// user_tlbi_va for every leaf of `s`, in the table that maps `vaddr`, with one drain
// before them and one wait after. A TLBI needs its descriptor write to have been
// observed, and is itself complete only at the DSB that follows it, so the writes may
// share the first barrier and the invalidates the second. The wait is the dear part:
// it is for every CPU in the inner-shareable domain. Nothing may rely on a leaf of `s`
// being gone, or seen, before this returns.
static bool user_tlbi_issue(u64 vaddr, const struct l3_set *s) {
    u64 page0 = (vaddr >> BLOCK_SHIFT_L2) << (BLOCK_SHIFT_L2 - PAGE_SHIFT);
    bool any = false;
    for (u32 w = 0; w < ENTRIES_PER_TABLE / 64; w++) {
        for (u64 left = s->word[w]; left; left &= left - 1) {
            if (!any) dsb_ishst();
            any = true;
            __asm__ __volatile__("tlbi vaae1is, %0"
                                 :: "r" (page0 + w * 64u + (u64)__builtin_ctzll(left))
                                 : "memory");
        }
    }
    return any;
}
static void user_tlbi_wait(void) {
    user_tlbi_counted();
    __asm__ __volatile__("dsb ish\nisb\n" ::: "memory");
}
static void user_tlbi_set(u64 vaddr, const struct l3_set *s) {
    if (user_tlbi_issue(vaddr, s)) user_tlbi_wait();
}

// Unlink the empty table at `pa` from `*parent_entry`, invalidate, prove it
// empty, free it (the pool takes the page back) and uncharge it.
static void user_table_free(struct AddrSpace *as, u64 *parent_entry, paddr_t pa,
                            u64 vaddr) {
    *parent_entry = 0;
    user_tlbi_va(vaddr);
    const u64 *t = (const u64 *)pa_to_kva(pa);
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++)
        if (t[i] & PTE_VALID)
            extinction("user page table freed while an entry in it is still valid");
    free_pages(pa_to_page(pa), 0);
    addrspace_uncharge_table(as);
}

// Free every empty table on vaddr's path, leaf upward, stopping at the first
// occupied one (its ancestors are then occupied too). Called by a clear that
// emptied an L3, and by an install that linked a table it could not finish
// under.
static void user_tables_reclaim(struct AddrSpace *as, u64 vaddr) {
    u32 idx0 = (u32)((vaddr >> BLOCK_SHIFT_L0) & 0x1ff);
    u32 idx1 = (u32)((vaddr >> BLOCK_SHIFT_L1) & 0x1ff);
    u32 idx2 = (u32)((vaddr >> BLOCK_SHIFT_L2) & 0x1ff);
    u64 *l0 = (u64 *)pa_to_kva(as->pgtable_root);
    u64 e0 = l0[idx0];
    if (!(e0 & PTE_VALID) || !(e0 & PTE_TYPE_TABLE)) return;
    paddr_t l1_pa = e0 & ~0xFFFull;
    u64 *l1 = (u64 *)pa_to_kva(l1_pa);
    u64 e1 = l1[idx1];
    if ((e1 & PTE_VALID) && (e1 & PTE_TYPE_TABLE)) {
        paddr_t l2_pa = e1 & ~0xFFFull;
        u64 *l2 = (u64 *)pa_to_kva(l2_pa);
        u64 e2 = l2[idx2];
        if ((e2 & PTE_VALID) && (e2 & PTE_TYPE_TABLE)) {
            paddr_t l3_pa = e2 & ~0xFFFull;
            if (table_page(l3_pa)->refcount != 0) return;
            user_table_free(as, &l2[idx2], l3_pa, vaddr);
            table_entries_gone(table_page(l2_pa), l2, idx2, 1);
        }
        if (table_page(l2_pa)->refcount != 0) return;
        user_table_free(as, &l1[idx1], l2_pa, vaddr);
        table_entries_gone(table_page(l1_pa), l1, idx1, 1);
    }
    if (table_page(l1_pa)->refcount != 0) return;
    user_table_free(as, &l0[idx0], l1_pa, vaddr);
}

int mmu_install_user_pte(struct AddrSpace *as, bool exempt,
                         u64 vaddr, paddr_t pa, u32 prot, bool device_memory) {
    return mmu_install_user_pte_attr(as, NULL, exempt, vaddr, pa, prot,
                                     device_memory ? MAIR_IDX_DEVICE
                                                   : MAIR_IDX_NORMAL_WB);
}

// The L3 table that maps `vaddr`, with the path to it grown where it is missing, or
// 0: a refused table, with every table this call linked given back, or a malformed
// entry. A table returned may be empty; its caller fills it or reclaims it.
static paddr_t user_l3_grow(struct AddrSpace *as, struct user_stock *stock, bool exempt,
                            u64 vaddr) {
    u32 idx0 = (u32)((vaddr >> BLOCK_SHIFT_L0) & 0x1ff);
    u32 idx1 = (u32)((vaddr >> BLOCK_SHIFT_L1) & 0x1ff);
    u32 idx2 = (u32)((vaddr >> BLOCK_SHIFT_L2) & 0x1ff);

    // L0 -> L1 walk + grow.
    u64 *l0 = (u64 *)pa_to_kva(as->pgtable_root);
    u64 e = l0[idx0];
    paddr_t l1_pa;
    if (!(e & PTE_VALID)) {
        l1_pa = user_table_alloc(as, stock, exempt);
        if (!l1_pa) return 0;
        l0[idx0] = make_table_pte_pa(l1_pa);
    } else {
        // L0 has no block-descriptor form on AArch64 with 4-KiB granule
        // (ARM ARM D5.2.6). An entry without TYPE_TABLE is malformed.
        if (!(e & PTE_TYPE_TABLE)) return 0;
        l1_pa = e & ~0xFFFull;
    }

    // L1 -> L2 walk + grow.
    u64 *l1 = (u64 *)pa_to_kva(l1_pa);
    e = l1[idx1];
    paddr_t l2_pa;
    if (!(e & PTE_VALID)) {
        l2_pa = user_table_alloc(as, stock, exempt);
        if (!l2_pa) { user_tables_reclaim(as, vaddr); return 0; }   // an L1 this call linked goes back
        l1[idx1] = make_table_pte_pa(l2_pa);
        table_entry_put(table_page(l1_pa), idx1);
    } else {
        // 1-GiB block at L1 not expected for v1.0 user mappings.
        if (!(e & PTE_TYPE_TABLE)) return 0;
        l2_pa = e & ~0xFFFull;
    }

    // L2 -> L3 walk + grow.
    u64 *l2 = (u64 *)pa_to_kva(l2_pa);
    e = l2[idx2];
    if (e & PTE_VALID) {
        // 2-MiB block at L2 not expected for v1.0 user mappings.
        return (e & PTE_TYPE_TABLE) ? e & ~0xFFFull : 0;
    }
    paddr_t l3_pa = user_table_alloc(as, stock, exempt);
    if (!l3_pa) { user_tables_reclaim(as, vaddr); return 0; }   // the L2, and the L1 if this call linked it
    l2[idx2] = make_table_pte_pa(l3_pa);
    table_entry_put(table_page(l2_pa), idx2);
    return l3_pa;
}

// The leaf for `vaddr` in its table: 0 written, and the caller owes the invalidate; 1
// already there; -1 another one is.
static int user_leaf_put(paddr_t l3_pa, u64 vaddr, u64 want) {
    u64 *l3 = (u64 *)pa_to_kva(l3_pa);
    u32 idx3 = (u32)((vaddr >> PAGE_SHIFT) & 0x1ff);
    u64 existing = l3[idx3];
    if (existing & PTE_VALID) {
        // Already mapped. If matching, the install is idempotent -- nothing
        // written, and the 1 tells a caller that paid for the leaf that
        // someone else already did (a sibling faulter of a multi-thread Proc,
        // or a same-Proc replay during fault unwinding). If mismatching,
        // that's a bug in the caller -- return -1 so the demand-paging path
        // can refuse loudly rather than silently overwriting the prior
        // mapping. The demand-page path never asks for a mismatch: a leaf
        // that already admits the access is answered by mmu_user_pte_admits
        // before any arm runs (B-1a' audit F13 -- the read arm's read-only
        // install over the writable leaf a sibling's copy-on-write break left
        // was exactly such a mismatch), and the break's own rewrite is
        // mmu_replace_user_pte_attr. A valid leaf means the whole path
        // predates this call, so there is nothing to unwind either way.
        return existing == want ? 1 : -1;
    }
    l3[idx3] = want;
    table_entry_put(table_page(l3_pa), idx3);
    return 0;
}

int mmu_install_user_run(struct AddrSpace *as, bool exempt, u64 vaddr,
                         const paddr_t *pa, u32 n, u32 prot, u32 mair_idx) {
    if (!as || as->pgtable_root == 0 || !pa || n == 0) return -1;
    if (vaddr & (PAGE_SIZE - 1))                       return -1;
    if (vaddr >> 47 || n > ((1ull << 47) - vaddr) >> PAGE_SHIFT) return -1;
    if ((prot & VMA_PROT_WRITE) && (prot & VMA_PROT_EXEC)) return -1;
    for (u32 i = 0; i < n; i++)
        if ((pa[i] & (PAGE_SIZE - 1)) || pa[i] >> mmu_pa_bits()) return -1;

    for (u32 i = 0; i < n; ) {
        u64 blk = vaddr + (u64)i * PAGE_SIZE;
        paddr_t l3_pa = user_l3_grow(as, NULL, exempt, blk);
        if (!l3_pa) return -1;
        struct l3_set fresh = {{0}};
        int rc = 0;
        u64 v = blk;
        do {
            rc = user_leaf_put(l3_pa, v, make_user_pte_l3(pa[i], prot, mair_idx));
            if (rc == 0) l3_set_add(&fresh, (u32)((v >> PAGE_SHIFT) & 0x1ff));
            i++;
            v += PAGE_SIZE;
        } while (rc >= 0 && i < n && (v >> BLOCK_SHIFT_L2) == (blk >> BLOCK_SHIFT_L2));
        user_tlbi_set(blk, &fresh);
        if (rc < 0) return -1;
    }
    return 0;
}

u32 mmu_tables_lacking(const struct AddrSpace *as, u64 vaddr, u64 prev) {
    static const u32 shift[] = { BLOCK_SHIFT_L2, BLOCK_SHIFT_L1, BLOCK_SHIFT_L0 };  // what one L3, L2, L1 maps
    if (as->pgtable_root == 0 || vaddr >> 47) return 0;
    u32 missing = 0;
    paddr_t table = as->pgtable_root;
    for (u32 below = 3; below > 0; below--) {
        const u64 e = ((const u64 *)pa_to_kva(table))[(vaddr >> shift[below - 1]) & 0x1ff];
        if (!(e & PTE_VALID)) { missing = below; break; }
        if (!(e & PTE_TYPE_TABLE)) return 0;
        table = e & ~0xFFFull;
    }
    for (u32 k = 0; k < missing && prev != ~0ull; k++)
        if (vaddr >> shift[k] == prev >> shift[k]) return k;
    return missing;
}

int mmu_install_user_pte_attr(struct AddrSpace *as, struct user_stock *stock, bool exempt,
                              u64 vaddr, paddr_t pa, u32 prot,
                              u32 mair_idx) {
    // Argument validation.
    if (!as || as->pgtable_root == 0)    return -1;
    if (vaddr & (PAGE_SIZE - 1))         return -1;
    if (pa & (PAGE_SIZE - 1))            return -1;
    // VA must be in the TTBR0 user-half. With 48-bit VAs and no TBI,
    // valid user-VAs are bits 47..0 with bit 47 forced to 0 (the
    // TTBR-selector mirror rule: bits 63..47 must be all-0 for TTBR0
    // or all-1 for TTBR1). R10 F158 (P3) close: tightened from
    // `vaddr >> 48 != 0` (which let bit-47=1 vaddrs through, producing
    // PTEs in the per-Proc tree at addresses the MMU would never walk
    // -> fault storm on first access) to `vaddr >> 47 != 0`. R12-vaddr
    // (P4) adds the matching reject at burrow_map's VMA layer so callers
    // fail fast before any per-Proc tree mutation; this check remains as
    // per-page defense-in-depth for the demand-page path.
    if (vaddr >> 47)                     return -1;
    // The PA must fit what a translation may output (mirrors mmu_map_mmio).
    if (pa >> mmu_pa_bits())             return -1;
    // VMA layer rejects W+X already; defense-in-depth duplicate check.
    if ((prot & VMA_PROT_WRITE) && (prot & VMA_PROT_EXEC)) return -1;

    paddr_t l3_pa = user_l3_grow(as, stock, exempt, vaddr);
    if (!l3_pa) return -1;
    int rc = user_leaf_put(l3_pa, vaddr, make_user_pte_l3(pa, prot, mair_idx));
    if (rc != 0) return rc;

    // Drain stores so the MMU walker on this CPU (and any peer that
    // happens to walk later) sees the new PTE. R7 F129 close: ARM ARM
    // D5.7.6 explicitly permits implementations to cache invalid
    // translation table descriptors in TLB / walker caches. Without an
    // invalidate of the by-VA translation, a peer (or this CPU's
    // speculative walker) may keep returning a stale invalid -> fault ->
    // dispatcher would loop. R6-B F121 closed the same hazard for
    // mmu_map_mmio's table-descriptor install; the same discipline
    // applies to L3 leaf installs here. tlbi vaae1is invalidates by VA
    // for all ASIDs at EL1 broadcast inner-shareable -- tightest scope
    // for a single-page install.
    user_tlbi_va(vaddr);
    return 0;
}

// B-1a' audit F9: the copy-on-write break's install. A valid leaf at `vaddr`
// is replaced in place -- break-before-make on the ENTRY (ARM ARM D5.10.1:
// changing a valid descriptor's output address or permissions needs an invalid
// write and a TLBI in between, or two translations for one VA can coexist in
// a TLB) -- so the table's occupancy is unchanged and nothing is freed or
// allocated for a write to a page the space already maps. The clear this
// replaced (an uninstall before the break) freed the leaf's tables and the
// re-install re-allocated them from the pool: at the pool's edge a peer took
// the released pages and the Proc was terminated for writing a page it held.
// Without a valid leaf it is the install.
int mmu_replace_user_pte_attr(struct AddrSpace *as, struct user_stock *stock, bool exempt,
                              u64 vaddr, paddr_t pa, u32 prot,
                              u32 mair_idx) {
    if (!as || as->pgtable_root == 0) return -1;
    if (vaddr & (PAGE_SIZE - 1)) return -1;
    if (pa & (PAGE_SIZE - 1)) return -1;
    if (vaddr >> 47)                     return -1;
    if (pa >> mmu_pa_bits())             return -1;
    if ((prot & VMA_PROT_WRITE) && (prot & VMA_PROT_EXEC)) return -1;

    u32 idx0 = (u32)((vaddr >> BLOCK_SHIFT_L0) & 0x1ff);
    u32 idx1 = (u32)((vaddr >> BLOCK_SHIFT_L1) & 0x1ff);
    u32 idx2 = (u32)((vaddr >> BLOCK_SHIFT_L2) & 0x1ff);
    u32 idx3 = (u32)((vaddr >> PAGE_SHIFT)     & 0x1ff);

    // A non-growing walk: anything short of a valid leaf means nothing is
    // mapped here, and the install grows the path as it always did.
    u64 *l0 = (u64 *)pa_to_kva(as->pgtable_root);
    u64 e = l0[idx0];
    if (!(e & PTE_VALID))
        return mmu_install_user_pte_attr(as, stock, exempt, vaddr, pa, prot, mair_idx);
    if (!(e & PTE_TYPE_TABLE))           return -1;
    u64 *l1 = (u64 *)pa_to_kva(e & ~0xFFFull);
    e = l1[idx1];
    if (!(e & PTE_VALID))
        return mmu_install_user_pte_attr(as, stock, exempt, vaddr, pa, prot, mair_idx);
    if (!(e & PTE_TYPE_TABLE))           return -1;
    u64 *l2 = (u64 *)pa_to_kva(e & ~0xFFFull);
    e = l2[idx2];
    if (!(e & PTE_VALID))
        return mmu_install_user_pte_attr(as, stock, exempt, vaddr, pa, prot, mair_idx);
    if (!(e & PTE_TYPE_TABLE))           return -1;
    u64 *l3 = (u64 *)pa_to_kva(e & ~0xFFFull);
    u64 want = make_user_pte_l3(pa, prot, mair_idx);
    u64 existing = l3[idx3];
    if (!(existing & PTE_VALID))
        return mmu_install_user_pte_attr(as, stock, exempt, vaddr, pa, prot, mair_idx);
    if (existing == want)                return 1;

    l3[idx3] = 0;
    user_tlbi_va(vaddr);
    l3[idx3] = want;
    user_tlbi_va(vaddr);
    return 0;
}

// B-1a' audit F13: the demand-page path's "resolved by a peer" probe. A
// non-growing read of the leaf alone; the encoder's bits decide
// (make_user_pte_l3: AP[1] set for EL0, AP[2] clear for writable, UXN clear
// for executable).
bool mmu_user_pte_admits(struct AddrSpace *as, u64 vaddr, bool write, bool exec) {
    if (!as || as->pgtable_root == 0) return false;
    if (vaddr >> 47)                  return false;

    u32 idx0 = (u32)((vaddr >> BLOCK_SHIFT_L0) & 0x1ff);
    u32 idx1 = (u32)((vaddr >> BLOCK_SHIFT_L1) & 0x1ff);
    u32 idx2 = (u32)((vaddr >> BLOCK_SHIFT_L2) & 0x1ff);
    u32 idx3 = (u32)((vaddr >> PAGE_SHIFT)     & 0x1ff);

    u64 *l0 = (u64 *)pa_to_kva(as->pgtable_root);
    u64 e = l0[idx0];
    if (!(e & PTE_VALID) || !(e & PTE_TYPE_TABLE)) return false;
    u64 *l1 = (u64 *)pa_to_kva(e & 0x0000FFFFFFFFF000ull);
    e = l1[idx1];
    if (!(e & PTE_VALID) || !(e & PTE_TYPE_TABLE)) return false;
    u64 *l2 = (u64 *)pa_to_kva(e & 0x0000FFFFFFFFF000ull);
    e = l2[idx2];
    if (!(e & PTE_VALID) || !(e & PTE_TYPE_TABLE)) return false;
    u64 *l3 = (u64 *)pa_to_kva(e & 0x0000FFFFFFFFF000ull);
    e = l3[idx3];
    if (!(e & PTE_VALID))             return false;
    // AP[1] clear: no EL0 DATA access. An execute-only leaf admits a fetch.
    if (!exec && !(e & (1ull << 6)))  return false;
    if (write && (e & (1ull << 7)))   return false;   // AP[2] set: read-only
    if (exec && (e & PTE_UXN))        return false;
    return true;
}

// B-1a audit F2: what range clears have read: each leaf cleared, each entry that was not
// valid, each walk from the root. The diagnostic that their skipping is pinned against (a
// test, not a gauge).
static u64 g_mmu_uninstall_pte_calls;

// The first VA of the `n`th `shift`-sized block after the one containing `v`, clamped to
// `end`. v < 2^47, shift <= 39 and n <= 512, so the shifted sum cannot wrap.
static u64 uninstall_next_block(u64 v, u32 shift, u32 n, u64 end) {
    u64 nb = ((v >> shift) + n) << shift;
    return (nb < end) ? nb : end;
}

// Walks from the root that next_leaf_table made (a diagnostic, as the visits are).
static u64 g_mmu_root_walks;

// The leaf table that holds *v, or the next one in the range: *v moves over whatever is
// absent (or malformed) below the root, and along one table without a walk for each of its
// entries. 0: no more of them, and *v is `end`; or the steps are at 0, and *v is where. A
// step is an entry read that leads nowhere, or a walk from the root. Each call starts from
// there, so a caller may reclaim a table between two of them.
static paddr_t next_leaf_table(struct AddrSpace *as, u64 *v, u64 end, u32 *steps) {
    static const u32 shift[3] = { BLOCK_SHIFT_L0, BLOCK_SHIFT_L1, BLOCK_SHIFT_L2 };
    while (*v < end) {
        if (*steps == 0) return 0;
        (*steps)--;
        __atomic_add_fetch(&g_mmu_root_walks, 1, __ATOMIC_RELAXED);
        paddr_t pa = as->pgtable_root;
        u32 lvl = 0;
        for (; lvl < 3; lvl++) {
            const u64 *table = (const u64 *)pa_to_kva(pa);
            const u64 lines  = lvl == 0 ? ~0ull : table_page(pa)->table_lines;
            const u32 i    = (u32)(*v >> shift[lvl]) & 0x1ff;
            const u64 last = i + ((end - 1) >> shift[lvl]) - (*v >> shift[lvl]);
            const u32 stop = last < ENTRIES_PER_TABLE ? (u32)last + 1 : ENTRIES_PER_TABLE;
            const u32 at   = table_next(table, lines, i, stop, steps);
            if (at > i) *v = uninstall_next_block(*v, shift[lvl], at - i, end);
            if (*v == end)               return 0;
            if (at == ENTRIES_PER_TABLE) break;     // on to the table's neighbour
            const u64 e = table[at];
            if (!(e & PTE_VALID))        return 0;
            if (!(e & PTE_TYPE_TABLE)) {
                *v = uninstall_next_block(*v, shift[lvl], 1, end);
                break;
            }
            pa = e & ~0xFFFull;
        }
        if (lvl == 3) return pa;
    }
    return 0;
}

static bool user_range_ok(const struct AddrSpace *as, u64 vaddr_start, u64 vaddr_end) {
    return as && as->pgtable_root != 0 && !((vaddr_start | vaddr_end) & (PAGE_SIZE - 1)) &&
           vaddr_start < vaddr_end && vaddr_end <= (1ULL << 47);
}

// The range clear behind the three public forms: `tables` says how many of the leaf
// tables that the clears empty go back to the pool, each once its block is done; the
// first that stays is noted in `c`, which also puts the wait off. The leaf flush
// here covers a live unmap; a dead Proc's remaining translations need none. In
// the rolling-ASID model (RW-1 B-F1) every user PTE is non-global, so it is
// reachable only under its address space's own ASID, which cannot go live again
// until the rollover's per-CPU flush_pending has run.
static long uninstall_range(struct AddrSpace *as, u64 vaddr_start, u64 vaddr_end,
                            u32 tables, struct user_clear *c) {
    if (!user_range_ok(as, vaddr_start, vaddr_end)) return -1;

    // Walk by SUBTREE, not by page (B-1a audit F2). An absent L0 / L1 / L2
    // entry means nothing is mapped under it, so the walk skips 512 GiB /
    // 1 GiB / 2 MiB at once instead of paying a four-level miss per page --
    // a protect over a large, mostly-unfaulted reservation was otherwise a
    // per-page loop under a non-preemptible lock, bounded only by the range
    // (the burrow window is 64 TiB; SYS_BURROW_PROTECT caps no length, on
    // purpose: a whole-region protect over a 4 GiB engine reservation is the
    // producer this chunk exists for). Inside a present table only the lines with
    // a valid entry are read (page->table_lines), and every valid leaf cleared
    // gets its own TLBI, with one DSB ISH for a table's worth, or for all when the
    // caller waits (mmu_clear_end): the load-bearing invariant is that no stale
    // cached translation is observable after that wait, and no caller frees a page
    // before it. The per-leaf cost is bounded by the pages the address space
    // has faulted in, which I-32 bounds, and by those of its shared mappings. A
    // malformed (non-table) intermediate entry is skipped like an absent one -- the per-page walk answered -1 for it and
    // this loop ignored that, so the behaviour is the same. A table the
    // clears empty is reclaimed once its block is done (B-1a' audit F1), its
    // ancestors with it if they empty too -- unless the caller keeps its
    // tables (audit F9: the leaves are about to be put back, so the path
    // stays); next_leaf_table starts from the root, which is never freed, for
    // each block, so a reclaim never leaves a dangling pointer in this walk. The
    // count of leaves cleared is returned: it is what a FILE mapping's holder
    // is refunded (vma_uninstall_range_in).
    u64 v = vaddr_start;
    long cleared = 0;
    u32 steps = ~0u;                        // more than a space has entries it paid for
    for (paddr_t l3_pa; (l3_pa = next_leaf_table(as, &v, vaddr_end, &steps)) != 0; ) {
        // A present L3 table: its valid leaves in the range are cleared, then
        // invalidated together, before anything is reclaimed or counted as gone. A
        // line that is empty (its leaves went ahead, or a fork kept the table) is not read.
        u64 *l3 = (u64 *)pa_to_kva(l3_pa);
        struct page *l3_pg = table_page(l3_pa);
        const u64 blk_va = v;
        const u32 from = (u32)(v >> PAGE_SHIFT) & 0x1ff;
        v = uninstall_next_block(v, BLOCK_SHIFT_L2, 1, vaddr_end);
        const u32 stop = from + (u32)((v - blk_va) >> PAGE_SHIFT);
        struct l3_set gone = {{0}};
        for (u32 i = from; (i = table_next(l3, l3_pg->table_lines, i, stop, &steps)) < stop; ) {
            const u32 first = i;
            u32 n = 0;
            do {
                if (!(l3[i] & PTE_VALID)) { steps--; continue; }
                l3[i] = 0;
                l3_set_add(&gone, i);
                n++;
            } while (++i < stop && i % TABLE_LINE);
            table_entries_gone(l3_pg, l3, first, n);
            cleared += n;
        }
        const bool owed = user_tlbi_issue(blk_va, &gone);
        if (!c && owed)          user_tlbi_wait();
        if (c)                   c->waits |= owed;
        if (l3_pg->refcount > 0) continue;
        if (tables > 0) {
            tables--;
            user_tables_reclaim(as, blk_va);
        } else if (c && c->kept == 0) {
            c->kept = blk_va;
        }
    }
    __atomic_add_fetch(&g_mmu_uninstall_pte_calls, ~0u - steps + (u64)cleared, __ATOMIC_RELAXED);
    if (v != vaddr_end) extinction("a range clear stopped short");
    if (c) c->tables = tables;
    return cleared;
}

long mmu_uninstall_user_range(struct AddrSpace *as,
                              u64 vaddr_start, u64 vaddr_end) {
    return uninstall_range(as, vaddr_start, vaddr_end, ~0u, NULL);
}

long mmu_uninstall_user_range_keep_tables(struct AddrSpace *as,
                                          u64 vaddr_start, u64 vaddr_end) {
    return uninstall_range(as, vaddr_start, vaddr_end, 0, NULL);
}

long mmu_clear_user_range(struct AddrSpace *as, u64 vaddr_start, u64 vaddr_end,
                          struct user_clear *c) {
    return uninstall_range(as, vaddr_start, vaddr_end, c->tables, c);
}

void mmu_clear_end(struct user_clear *c) {
    if (c->waits) user_tlbi_wait();
    c->waits = false;
}

u64 mmu_reclaim_tables(struct AddrSpace *as, u64 vaddr_start, u64 vaddr_end, u32 steps) {
    u64 v = vaddr_start;
    for (paddr_t l3_pa; (l3_pa = next_leaf_table(as, &v, vaddr_end, &steps)) != 0; ) {
        if (table_page(l3_pa)->refcount == 0) {
            if (steps < MMU_EMPTY_TABLE_STEPS) return v;
            steps -= MMU_EMPTY_TABLE_STEPS;
            user_tables_reclaim(as, v);
        }
        v = uninstall_next_block(v, BLOCK_SHIFT_L2, 1, vaddr_end);
    }
    return v;
}

u64 mmu_leaves_end(struct AddrSpace *as, u64 vaddr_start, u64 vaddr_end,
                   struct leaf_budget *left) {
    if (!user_range_ok(as, vaddr_start, vaddr_end)) return vaddr_end;
    u64 v = vaddr_start;
    for (paddr_t l3_pa; (l3_pa = next_leaf_table(as, &v, vaddr_end, &left->steps)) != 0; ) {
        const u64 *l3 = (const u64 *)pa_to_kva(l3_pa);
        const struct page *l3_pg = table_page(l3_pa);
        const u64 blk_end = uninstall_next_block(v, BLOCK_SHIFT_L2, 1, vaddr_end);
        if (l3_pg->refcount == 0) {
            if (left->steps < MMU_EMPTY_TABLE_STEPS) return v;
            left->steps -= MMU_EMPTY_TABLE_STEPS;
            v = blk_end;
        }
        while (v < blk_end) {
            const u32 i    = (u32)(v >> PAGE_SHIFT) & 0x1ff;
            const u32 stop = i + (u32)((blk_end - v) >> PAGE_SHIFT);
            const u32 at   = table_next(l3, l3_pg->table_lines, i, stop, &left->steps);
            if (at > i) v = uninstall_next_block(v, PAGE_SHIFT, at - i, blk_end);
            if (v == blk_end) break;
            if (!(l3[at] & PTE_VALID) || left->leaves == 0) return v;
            left->leaves--;
            v += PAGE_SIZE;
        }
    }
    return v;                               // vaddr_end, or where the steps ended
}

#ifdef KERNEL_TESTS
u64 mmu_uninstall_pte_calls(void) {
    return __atomic_load_n(&g_mmu_uninstall_pte_calls, __ATOMIC_RELAXED);
}
u64 mmu_root_walks(void) { return __atomic_load_n(&g_mmu_root_walks, __ATOMIC_RELAXED); }
#endif // KERNEL_TESTS

// =============================================================================
// 8a-1b-gamma: cross-Proc user-memory access (I-39; docs/DEBUG-FS-DESIGN.md 4.5).
// =============================================================================
//
// The read-only, NON-GROWING VA->PA resolver a debugger uses to read/write a
// STOPPED target's user memory through /proc/<pid>/mem. Cloned from
// mmu_install_user_pte's walk but it NEVER allocates a sub-table and NEVER
// faults in: an absent level (or an absent L3 leaf) means "not resident" (an
// unfaulted BURROW_TYPE_ANON_LAZY or REVENANT BURROW_TYPE_FILE page), reported
// honestly to the caller -- the debug reader does NOT drive userland_demand_page
// on the target (that path assumes `current` is the faulting Proc; v1.0 reports
// not-resident). Access is through the kernel DIRECT MAP (pa_to_kva) against the
// TARGET's pgtable_root -- NOT uaccess (which reaches only CURRENT's TTBR0), NOT
// the ASID (the walk keys on the PA root, never the rolling context_id).
//
// I-13 (kernel/user isolation): the walk reaches ONLY pages mapped in the
// target's own TTBR0 tree, so a debug read/write cannot touch another Proc's
// memory (or the kernel's: a user leaf names a page the allocator gave that
// Proc, or a device window, which the resolver refuses). The write
// additionally REFUSES a read-only leaf (AP[2]==1): a debugger writes DATA, and
// letting it write a user-RO page via the direct map would violate I-12 (W^X:
// the page is RO+X text) AND corrupt the I-36 REVENANT Image cache (shared text
// pages) -- which is exactly why breakpoints are HW (8a-2), never a software BRK
// patched into text. LOCK CONTRACT: the caller holds the target's as->lock (for
// a coherent VMA/PTE snapshot) and has confirmed the target is fully stopped (no
// thread of the target runs, so no concurrent fault mutates the tree).

// Bits [47:12] of a PTE = the output address (the 4-KiB granule PA). The leaf
// PTE's upper bits [54:52] carry UXN/PXN/etc, so a bare `& ~0xFFFull` (correct
// for table descriptors, whose upper bits are 0) would leave them in the PA --
// mask [47:12] explicitly for the leaf.
#define PTE_OA_MASK  0x0000FFFFFFFFF000ull

u32 mmu_pa_bits(void) {
    // Read once; every CPU of the machines this runs on reports the same range.
    static u8 cached;
    u8 bits = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (bits) return bits;
    static const u8 by_parange[] = { 32, 36, 40, 42, 44, 48, 52 };
    u64 mmfr0;
    __asm__ __volatile__("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    u64 range = mmfr0 & 0xf;
    bits = range < sizeof(by_parange) ? by_parange[range] : 40;
    _Static_assert(TCR_IPS_VALUE == TCR_IPS_40BIT, "the cap below is what TCR_EL1.IPS is programmed for");
    if (bits > 40) bits = 40;
    __atomic_store_n(&cached, bits, __ATOMIC_RELAXED);
    return bits;
}

// Resolve one user byte at `vaddr` in `pgtable_root` to a direct-map kernel
// pointer, or NULL if not resident or not RAM. `*writable_out` (when non-NULL) = the leaf
// is user-writable (AP[2] == 0). Read-only, non-growing.
static void *cross_proc_resolve(paddr_t pgtable_root, u64 vaddr, bool *writable_out) {
    if (pgtable_root == 0)  return NULL;
    if (vaddr >> 47)        return NULL;   // must be a TTBR0 user-half VA

    u32 i0 = (u32)((vaddr >> BLOCK_SHIFT_L0) & 0x1ff);
    u32 i1 = (u32)((vaddr >> BLOCK_SHIFT_L1) & 0x1ff);
    u32 i2 = (u32)((vaddr >> BLOCK_SHIFT_L2) & 0x1ff);
    u32 i3 = (u32)((vaddr >> PAGE_SHIFT)     & 0x1ff);

    u64 *l0 = (u64 *)pa_to_kva(pgtable_root);
    u64 e = l0[i0];
    if (!(e & PTE_VALID) || !(e & PTE_TYPE_TABLE)) return NULL;
    u64 *l1 = (u64 *)pa_to_kva(e & PTE_OA_MASK);
    e = l1[i1];
    // No 1-GiB block at L1 for v1.0 user mappings (make_user_pte_l3 is L3-only) --
    // a non-table entry is not a resolvable user page.
    if (!(e & PTE_VALID) || !(e & PTE_TYPE_TABLE)) return NULL;
    u64 *l2 = (u64 *)pa_to_kva(e & PTE_OA_MASK);
    e = l2[i2];
    if (!(e & PTE_VALID) || !(e & PTE_TYPE_TABLE)) return NULL;   // no 2-MiB block at v1.0
    u64 *l3 = (u64 *)pa_to_kva(e & PTE_OA_MASK);
    e = l3[i3];
    if (!(e & PTE_VALID)) return NULL;   // not resident (unfaulted lazy-anon / REVENANT FILE)
    // B-2b: a leaf EL0 cannot read (AP[1] clear) is not the debugger's either.
    // An execute-only page exists to hide its bytes from the Proc that runs
    // them; a reader with authority over that Proc must not be the way around.
    if (!(e & (1ull << 6))) return NULL;

    paddr_t page_pa = e & PTE_OA_MASK;
    // A device window (an MMIO or BAR leaf) is not memory: its physical address
    // has no direct-map alias, and a byte copy is not a device access. It reads
    // as a hole. Judged by the address, not the leaf's attribute, because a
    // cached host-memory window is a device behind a Normal attribute.
    if (!phys_pa_is_ram(page_pa)) return NULL;

    if (writable_out)
        *writable_out = ((e & (1ull << 7)) == 0);   // AP[2] (bit 7) clear -> writable
    u64 pgoff = vaddr & (PAGE_SIZE - 1);
    return (void *)((u8 *)pa_to_kva(page_pa) + pgoff);
}

// Copy up to `len` bytes from the target's user memory at `vaddr` into the
// kernel buffer `dst`, page by page, stopping at the FIRST non-resident page.
// Returns the byte count copied before the hole (0 if `vaddr`'s own page is not
// resident). `len` must be >= 0; the caller bounds it (the g_proc_table_lock
// hold spans this copy).
long mmu_cross_proc_read(paddr_t pgtable_root, u64 vaddr, void *dst, long len) {
    if (len <= 0 || !dst) return 0;
    // #73 (8a-1c holotype HF3, defense-in-depth): reject a vaddr+len that would
    // wrap the u64 VA space. The caller clamps len (DEBUG_MEM_CHUNK) and
    // cross_proc_resolve rejects any vaddr>>47 per page, so no realizable path
    // reaches this -- but the explicit guard keeps the per-page `vaddr + done`
    // arithmetic below provably non-wrapping.
    if (vaddr + (u64)len < vaddr) return 0;
    u8 *d = (u8 *)dst;
    long done = 0;
    while (done < len) {
        void *src = cross_proc_resolve(pgtable_root, vaddr + (u64)done, NULL);
        if (!src) break;   // hole -> short read
        u64 pgoff = (vaddr + (u64)done) & (PAGE_SIZE - 1);
        long chunk = (long)(PAGE_SIZE - pgoff);
        if (chunk > len - done) chunk = len - done;
        for (long i = 0; i < chunk; i++) d[done + i] = ((u8 *)src)[i];
        done += chunk;
    }
    return done;
}

// Write up to `len` bytes from `src` into the target's user memory at `vaddr`,
// page by page, stopping at the first non-resident OR read-only page. Returns
// the byte count written before that boundary. A read-only leaf is REFUSED
// (I-12 / I-36): a short write there tells the debugger the page is not
// writable (text; use a HW breakpoint, 8a-2).
long mmu_cross_proc_write(paddr_t pgtable_root, u64 vaddr, const void *src, long len) {
    if (len <= 0 || !src) return 0;
    if (vaddr + (u64)len < vaddr) return 0;   // #73: u64 VA-space wrap guard (defense-in-depth)
    const u8 *s = (const u8 *)src;
    long done = 0;
    while (done < len) {
        bool writable = false;
        void *dst = cross_proc_resolve(pgtable_root, vaddr + (u64)done, &writable);
        if (!dst || !writable) break;   // hole or RO -> short write (W^X / Image cache)
        u64 pgoff = (vaddr + (u64)done) & (PAGE_SIZE - 1);
        long chunk = (long)(PAGE_SIZE - pgoff);
        if (chunk > len - done) chunk = len - done;
        for (long i = 0; i < chunk; i++) ((u8 *)dst)[i] = s[done + i];
        // CL-7k-audit F1: make every written span instruction-coherent.
        //
        // This used to be a bare trailing dsb_ishst(), justified by "the
        // debugger never writes text -- RO leaves are refused above". That was
        // a STRUCTURAL truth right up until CL-7k: every executable user page
        // in the tree was reachable only through a non-writable PTE (ELF text
        // RX, REVENANT FILE R+X), so refusing RO leaves did imply "not text".
        // I-42 created the first counter-example -- a code Burrow is writable
        // at VA_w and executable at VA_x over the SAME physical pages -- so the
        // implication no longer holds and the premise is now false.
        //
        // Consequence without this: a debugger patches a JIT region through
        // the writer alias, the target resumes and branches to the exec alias,
        // and the CPU is free to fetch pre-patch lines (an eret / context
        // switch is context-synchronizing but does NOT invalidate an
        // ASID-tagged I-cache, and the PA is unchanged). The patch silently
        // half-lands, line-granularly and timing-dependently. Nor could the
        // debugger repair it: sys_icache_sync_for_proc resolves the CALLER's
        // Proc, so it can only publish its own regions -- there is no
        // mechanism by which userspace could sync a target. This is a missing
        // kernel mechanism, not a caller mistake.
        //
        // Over-synchronizing a pure data write is harmless (the cost is a
        // cache-line walk on a path that is already a stopped-target,
        // syscall-rate debugger op); under-synchronizing is undetectable by
        // the thing it breaks. I-41 -- the software-breakpoint COW-break, this
        // function's next consumer -- makes it load-bearing rather than
        // defensive.
        arch_icache_sync_range(dst, (size_t)chunk);
        done += chunk;
    }
    // A DSB orders the stores before the debugger observes the return (the
    // target is stopped, so no concurrent reader races them). The per-chunk
    // sync above already carries its own dsb/isb; this covers the zero-sync
    // case and costs nothing.
    if (done > 0) dsb_ishst();
    return done;
}

void proc_pgtable_destroy(paddr_t root) {
    if (root == 0) return;             // kproc / unwound failure path

    size_t n = 0;
    u64 *l0 = (u64 *)pa_to_kva(root);
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        u64 e = l0[i];
        if (!(e & PTE_VALID)) continue;
        if (!(e & PTE_TYPE_TABLE)) continue;     // unreachable at v1.0 (L0 has no block form)
        paddr_t l1_pa = e & ~0xFFFull;
        l1_walk_and_free(l1_pa, &n);
    }
    // F4 hardening: clear the L0 page contents (table pointers) before
    // it goes back to the buddy. Same rationale as the lower-level
    // walkers — the bytes are PAs of L1 sub-tables we've just freed;
    // letting them leak through a buddy hand-off is a Spectre-class
    // info-leak vector.
    clear_page_then_free(root);
}

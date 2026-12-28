// The descriptors of the translation tables, and the W^X check that every leaf passes
// before a table can hold it (I-12).
//
// Every leaf that the kernel builds -- its own or a user's, a page or a block -- comes
// from make_block_pte_l1, make_block_pte_l2, make_page_pte_l3 or mmu.c's
// make_user_pte_l3. A leaf composed by hand would bypass the check, so none is. A kernel
// caller passes a constant composite, so the compiler decides the check: a W^X composite
// (mmu.c's static asserts) folds it away, and one edited past the asserts folds to an
// unconditional extinction wherever it is used. The user encoder's prot is a run-time
// value, so its check runs on every user leaf.

#ifndef THYLACINE_ARCH_ARM64_PTE_H
#define THYLACINE_ARCH_ARM64_PTE_H

#include "mmu.h"

#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/types.h>

#define ENTRIES_PER_TABLE 512
#define BLOCK_SHIFT_L2    21
#define BLOCK_SIZE_L2     (1ull << BLOCK_SHIFT_L2)   // 2 MiB
#define BLOCK_SHIFT_L1    30
#define BLOCK_SIZE_L1     (1ull << BLOCK_SHIFT_L1)   // 1 GiB
#define BLOCK_SHIFT_L0    39

// Writable and executable at EL1 or at EL0. AP[2] is the read-only bit; both execute
// bits count, so that a user's leaf, which always has PXN, is judged as well.
static inline bool pte_violates_wxe(u64 pte) {
    if (!(pte & PTE_VALID)) return false;
    return !(pte & PTE_AP_RO_EL1) && (!(pte & PTE_PXN) || !(pte & PTE_UXN));
}

static inline u64 pte_wxe_checked(u64 pte, const char *msg) {
    if (pte_violates_wxe(pte)) extinction(msg);
    return pte;
}

static inline u64 make_block_pte_l1(paddr_t pa, u64 attrs) {
    return pte_wxe_checked((pa & ~(BLOCK_SIZE_L1 - 1)) | attrs,
                           "PTE violates W^X at install (kernel L1 block)");
}

static inline u64 make_block_pte_l2(paddr_t pa, u64 attrs) {
    return pte_wxe_checked((pa & ~(BLOCK_SIZE_L2 - 1)) | attrs,
                           "PTE violates W^X at install (kernel L2 block)");
}

static inline u64 make_page_pte_l3(paddr_t pa, u64 attrs) {
    return pte_wxe_checked((pa & ~(paddr_t)(PAGE_SIZE - 1)) | attrs,
                           "PTE violates W^X at install (kernel page)");
}

// A descriptor for the table one level down that lies at `pa`.
static inline u64 make_table_pte_pa(paddr_t pa) {
    return (u64)pa | PTE_VALID | PTE_TYPE_TABLE;
}

#endif // THYLACINE_ARCH_ARM64_PTE_H

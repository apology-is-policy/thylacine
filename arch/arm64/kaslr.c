// KASLR (Kernel ASLR) — chooses a randomized kernel base, applies any
// R_AARCH64_RELATIVE relocations, and reports the chosen slide back to
// the boot stub for TTBR1 mapping and the high-VA long-branch.
//
// Code references are PC-relative (-fpie + -fdirect-access-external-data),
// but pointers in static data (function-pointer tables, string tables) are
// absolute: each lands in .rela.dyn as an R_AARCH64_RELATIVE entry (4997 on
// 2026-10-27) whose slot the linker leaves 0, and is patched here. Until the
// walk, such a pointer reads 0; after it, a high VA unmapped until the MMU.
//
// Per ARCHITECTURE.md §5.3 (KASLR), §6.2 (memory layout), §24
// (hardening), invariant I-16.

#include "kaslr.h"

#include <stdint.h>
#include <thylacine/canary.h>
#include <thylacine/dtb.h>
#include <thylacine/fault_test.h>   // fault_test_unaligned_load (the vbar_pre_reloc variant)
#include <thylacine/types.h>

#include "sections.h"

// Only a sanitizer's kernel with the suite in it, which nobody runs but the tests, may
// pay for a wider window with a bit of its base (kernel/CMakeLists.txt). The suite is
// asked for too: the feature is there for any one check of the group, and such a check
// may one day harden the kernel that people run.
#if !(defined(KERNEL_TESTS) && __has_feature(undefined_behavior_sanitizer))
_Static_assert(KASLR_ALIGN_BITS == 23, "the kernel's base keeps eleven random bits");
#endif

// What C holds for the link address and the window, as symbols that kernel.ld compares
// with its own. A disagreement would relocate the image's pointers over other memory, or
// write the page tables past their end, before anything can report it.
#define IN_WORDS_(x) #x
#define IN_WORDS(x)  IN_WORDS_(x)
__asm__(".globl c_kernel_link_va\n"
        ".set c_kernel_link_va, " IN_WORDS(KASLR_LINK_VA) "\n"
        ".globl c_kernel_window_bits\n"
        ".set c_kernel_window_bits, " IN_WORDS(KERNEL_WINDOW_BITS) "\n");

// ---------------------------------------------------------------------------
// State surfaced to boot_main() for the banner.
// ---------------------------------------------------------------------------

static u64 g_kaslr_offset;
static kaslr_seed_source_t g_kaslr_seed_source;

// Load PAs of the kernel image, cached during kaslr_init while we're
// still running at PA (PC = load PA, so PC-relative adrp+add gives
// the load PA). After the long-branch into TTBR1, PC-relative gives
// high VA, so phys_init reads these accessors instead of recomputing.
//
// `volatile` is load-bearing here. Without it, clang at -O2 with
// -fpie -mcmodel=tiny folds the store-then-load pattern: it observes
// that g_kernel_pa_start is only ever assigned `(uintptr_t)_kernel_start`
// (which it treats as a link-time constant) and rewrites the storage
// as a 1-byte boolean ("was it set?"), then in the accessor returns
// the link-time address gated on that boolean. At runtime under PIE,
// the link-time address ≠ load PA, so the value comes back wrong.
// The fix is to force actual 8-byte memory traffic via volatile —
// the address that gets stored is the one the adrp+add at the call
// site computed (PA when running pre-MMU, high VA after the branch).
static volatile u64 g_kernel_pa_start;
static volatile u64 g_kernel_pa_end;

u64 kaslr_get_offset(void) {
    return g_kaslr_offset;
}

kaslr_seed_source_t kaslr_get_seed_source(void) {
    return g_kaslr_seed_source;
}

u64 kaslr_high_va_addr(void *pa) {
    u64 pa_val      = (u64)(uintptr_t)pa;
    u64 pa_kernel   = (u64)(uintptr_t)_kernel_start;
    u64 image_off   = pa_val - pa_kernel;
    return KASLR_LINK_VA + g_kaslr_offset + image_off;
}

u64 kaslr_kernel_high_base(void) {
    return KASLR_LINK_VA + g_kaslr_offset;
}

u64 kaslr_kernel_pa_start(void) {
    return g_kernel_pa_start;
}

u64 kaslr_kernel_pa_end(void) {
    return g_kernel_pa_end;
}

const char *kaslr_seed_source_str(kaslr_seed_source_t s) {
    switch (s) {
    case KASLR_SEED_DTB_KASLR_SEED: return "DTB /chosen/kaslr-seed";
    case KASLR_SEED_DTB_RNG_SEED:   return "DTB /chosen/rng-seed";
    case KASLR_SEED_CNTPCT:         return "cntpct (low-entropy fallback)";
    case KASLR_SEED_NONE:
    default:                        return "none";
    }
}

// ---------------------------------------------------------------------------
// Entropy sources, in priority order.
// ---------------------------------------------------------------------------

// Hardware fallback. cntpct_el0 (physical counter) is readable at EL1
// regardless of HCR_EL2.TGE / CNTHCTL_EL2 settings (we already enabled
// EL1PCTEN in the EL2 drop sequence). Counter advances at the
// generic-timer frequency (typically 24 MHz on QEMU virt or 19.2 MHz
// on Pi 5); a few ms of boot is millions of cycles, so the low bits
// have some entropy from boot-time variance.
static u64 read_cntpct(void) {
    u64 v;
    __asm__ __volatile__("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

// Mix function — small SipHash-like avalanche using XOR + rotate +
// multiply with an odd constant. Spreads entropy across all 64 bits
// when the input has structured low-bit entropy (e.g., a counter).
static u64 mix64(u64 x) {
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33;
    x *= 0xC4CEB9FE1A85EC53ull;
    x ^= x >> 33;
    return x;
}

#ifdef KERNEL_TESTS
// Test wrapper — see kaslr.h. Forwards to the static mix64 so the
// in-kernel test harness (kernel/test/test_kaslr.c) can verify the
// avalanche property without duplicating the algorithm.
u64 kaslr_test_mix64(u64 x) {
    return mix64(x);
}
#endif // KERNEL_TESTS

// ---------------------------------------------------------------------------
// Relocation walker.
//
// .rela.dyn contains an array of struct elf64_rela. For each entry of
// type R_AARCH64_RELATIVE: write (addend + slide) at the target. The
// target's link-time VA is r_offset; we convert to PA via the runtime
// adrp-derived load_pa, since the boot stub runs with MMU off.
// ---------------------------------------------------------------------------

struct elf64_rela {
    u64 r_offset;
    u64 r_info;
    s64 r_addend;
};

#define R_AARCH64_RELATIVE 1027u

static void apply_relocations(u64 slide) {
    // PIC: (uintptr_t)_kernel_start at runtime gives the runtime PA
    // (PC-relative addressing). Use it to derive the slide between
    // link VA and load PA, so we can convert link-VA reloc targets
    // to PAs we can write to with MMU still off.
    u64 pa_kernel_start = (u64)(uintptr_t)_kernel_start;
    s64 link_to_pa = (s64)pa_kernel_start - (s64)KASLR_LINK_VA;

    const struct elf64_rela *rel = (const struct elf64_rela *)(uintptr_t)_rela_start;
    const struct elf64_rela *end = (const struct elf64_rela *)(uintptr_t)_rela_end;

    while (rel < end) {
        u32 type = (u32)(rel->r_info & 0xFFFFFFFFu);
        if (type == R_AARCH64_RELATIVE) {
            u64 target_pa = (u64)((s64)rel->r_offset + link_to_pa);
            u64 *target = (u64 *)(uintptr_t)target_pa;
            *target = (u64)(rel->r_addend + (s64)slide);
        } else {
            // F39 (audit-r3): R_AARCH64_GLOB_DAT / JUMP_SLOT / etc.
            // shouldn't appear in our static-pie kernel given the
            // -Wl,-z,text + --no-dynamic-linker + -fdirect-access-
            // external-data flags. If one DOES appear, KASLR can't
            // patch it correctly and the kernel runs with a wrong
            // address — a silent runtime fault later. Fail loudly at
            // boot so the build-time misconfiguration surfaces here.
            //
            // The brk reaches the EL1-sync handler through the vectors
            // start.S installed at their PA, which extincts with the MMU
            // off ("brk instruction") with the walk in its backtrace.
            __asm__ __volatile__("brk #0xab" ::: "memory");
        }
        rel++;
    }
}

// ---------------------------------------------------------------------------
// kaslr_init — compose entropy, choose a slide, apply relocations.
// ---------------------------------------------------------------------------

// kaslr_init must NOT be canary-protected. The function calls
// canary_init below, which overwrites __stack_chk_guard. Any canary
// check on this function's frame would read the link-time magic
// value at prologue (saved on the stack) and the runtime cookie at
// epilogue (loaded from __stack_chk_guard) — mismatch.
//
// Functions called from kaslr_init BEFORE canary_init runs (dtb_init,
// dtb_get_chosen_*, read_cntpct, mix64) all complete and pop their
// frames before __stack_chk_guard changes — they read the magic value
// consistently at prologue + epilogue. apply_relocations, and every
// function entered after canary_init returns, reads the runtime cookie
// at both ends.
__attribute__((no_stack_protector))
u64 kaslr_init(void) {
    u64 raw = 0;
    kaslr_seed_source_t source = KASLR_SEED_NONE;

    // Cache load-PA bounds of the kernel image. We're still running
    // at PA here (PC = load PA pre-MMU + pre-long-branch), so the
    // PC-relative adrp+add evaluates to the runtime load PA. After
    // the long-branch into TTBR1 (kicked by start.S), the same
    // expression resolves to the high VA — phys_init reads these
    // cached values instead.
    g_kernel_pa_start = (u64)(uintptr_t)_kernel_start;
    g_kernel_pa_end   = (u64)(uintptr_t)_kernel_end;

    // Initialize the DTB parser if the boot stub didn't already.
    if (!dtb_is_ready()) {
        (void)dtb_init((paddr_t)_saved_dtb_ptr);
    }
#ifdef THYLACINE_FAULT_TEST_vbar_pre_reloc
    fault_test_unaligned_load();
#endif

    // Try DTB sources in priority order: kaslr-seed (UEFI on bare
    // metal), then rng-seed (QEMU virt and most UEFI environments),
    // then the cntpct hardware-counter fallback.
    raw = dtb_get_chosen_kaslr_seed();
    if (raw != 0) {
        source = KASLR_SEED_DTB_KASLR_SEED;
    } else {
        raw = dtb_get_chosen_rng_seed();
        if (raw != 0) {
            source = KASLR_SEED_DTB_RNG_SEED;
        } else {
            raw = read_cntpct();
            if (raw != 0) {
                source = KASLR_SEED_CNTPCT;
            }
        }
    }

    // Mix bits to avoid weak low-order entropy in the cntpct path.
    u64 mixed = mix64(raw);

    // Initialize the stack-canary cookie now — using `mixed` as the
    // seed so the cookie shares KASLR's entropy. This MUST happen
    // before kaslr_init returns; kaslr_init's no_stack_protector
    // attribute means it doesn't check its own canary, so writing
    // __stack_chk_guard mid-function is safe. Functions called from
    // kaslr_init's prologue (mix64, dtb_*) have already returned by
    // this point; their canary reads were consistent against the
    // pre-canary_init magic value. The remaining work in kaslr_init
    // (apply_relocations + return) calls into apply_relocations
    // AFTER canary_init, so apply_relocations reads the runtime
    // cookie at both prologue and epilogue — consistent.
    canary_init(mixed);

    // Choose offset: window-aligned (KASLR_ALIGN_BITS), bounded to
    // < 16 GiB (KASLR_OFFSET_MASK). Always non-zero — so KASLR doesn't
    // trivially return slide=0 if the mix yields all-zero low bits.
    u64 offset = mixed & KASLR_OFFSET_MASK;
    if (offset == 0) {
        offset = 1ull << KASLR_ALIGN_BITS;   // the first step
    }

    g_kaslr_offset = offset;
    g_kaslr_seed_source = source;

    // The slide IS the offset (since we link at KASLR_LINK_VA and run
    // at KASLR_LINK_VA + offset, the slide between them is offset).
    apply_relocations(offset);

    return offset;
}

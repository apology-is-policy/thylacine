// ARM64 hardware feature detection (P1-H).
//
// Reads ID_AA64ISAR0_EL1, ID_AA64ISAR1_EL1, ID_AA64PFR1_EL1 to
// populate a struct that records which hardening-relevant features
// the running CPU supports. Accessed at boot for the banner; future
// callers (Phase 2 atomics, virtio drivers) consult the same struct.
//
// We don't trap-on-missing-feature for the hardening flags: PAC /
// BTI / MTE / LSE are all "set up unconditionally; hardware ignores
// the SCTLR / instruction-emission on cores that don't implement
// them". The struct is a *report*, not a *gate* — it tells boot_main
// what the banner should claim.
//
// Per ARCHITECTURE.md §24.3.

#ifndef THYLACINE_ARCH_ARM64_HWFEAT_H
#define THYLACINE_ARCH_ARM64_HWFEAT_H

#include <thylacine/types.h>

struct hw_features {
    // ID_AA64ISAR0_EL1
    bool atomic;     // FEAT_LSE — LSE atomic ops (LDADD, CAS, ...)
    bool crc32;      // FEAT_CRC32

    // ID_AA64ISAR1_EL1
    bool pac_apa;    // FEAT_PAuth via APIAKey (QARMA / IMPDEF)
    bool pac_api;    // FEAT_PAuth via APIBKey (QARMA / IMPDEF)
    bool pac_gpa;    // FEAT_PAuth via PACGA (QARMA)
    bool pac_gpi;    // FEAT_PAuth via PACGA (IMPDEF)

    // ID_AA64PFR1_EL1
    bool bti;        // FEAT_BTI
    u8   mte;        // FEAT_MTE: 0 none / 1 instructions / 2 + tags / 3 + async

    // ID_AA64DFR0_EL1 (Go IDE Stage 8a-2): the hardware breakpoint / watchpoint
    // counts (DFR0.BRPs/WRPs + 1; architectural min 2 / 2). Populated by
    // hwdebug_enumerate; consumed by the 8a-2 HW-debug tier (per-thread bp/wp
    // install). 0 until hw_features_detect runs.
    u8   num_brps;   // number of hardware breakpoints (DBGBVR/DBGBCR pairs)
    u8   num_wrps;   // number of hardware watchpoints (DBGWVR/DBGWCR pairs)

    // Linux-compatible AT_HWCAP word for the EL0 exec auxv (the arm64
    // uapi hwcap bit numbers — FP/ASIMD/AES/PMULL/SHA1/SHA2/CRC32/
    // ATOMICS/SHA3/ASIMDDP/SHA512). Derived from ID_AA64ISAR0_EL1 +
    // ID_AA64PFR0_EL1 in hw_features_detect; exec_fill_auxv publishes
    // it verbatim so ported feature-detection (libsodium's
    // getauxval(AT_HWCAP) armcrypto gate, the Go runtime's
    // internal/cpu hwcap init) sees the real CPU. A CPU without a
    // feature reports a clear bit and consumers fall back to their
    // portable paths — fail-safe on crypto-less cores (RPi4's A72).
    u64  linux_hwcap;
};

// Per-CPU hardware identity (VIVARIUM §6.17): MIDR_EL1 and the D-cache
// minimum line size decoded from CTR_EL0. Both are architecturally per-CPU
// and genuinely DIFFER on a heterogeneous board — which is exactly why Linux
// prints a per-`processor` block in /proc/cpuinfo. A boot-CPU-only read would
// be wrong precisely where these values earn their keep, so each CPU records
// its own at bring-up. Neither register is EL0-readable (`SCTLR_EL1.UCT` is
// clear in `SCTLR_EL1_MMU_OFF`, so an EL0 `mrs` is `snare:ill`), which is
// why the diorama cannot source them without the kernel exposing them.
struct hw_cpu_ident {
    u64  midr;          // MIDR_EL1 raw: implementer/variant/arch/part/revision
    u32  dcache_line;   // bytes; CTR_EL0.DminLine decoded (4 << DminLine)
    u32  cwg;           // bytes; CTR_EL0.CWG decoded (4 << CWG). 0 == the part
                        // declines to say (see CACHE_LINE_MAX_BYTES).
    bool valid;         // this CPU has run hw_cpu_ident_detect
};

// Padding size for per-CPU data that different CPUs write on a hot path, so no
// two CPUs' slots land in one coherency granule (false sharing).
//
// MEASURED, not assumed: both accels report CWG == DminLine == 64 --
// HVF `-cpu host` (the real Apple M2 dev host) and TCG `-cpu max` alike. An
// earlier draft of this comment asserted that Apple silicon reports a 128-byte
// CWG and justified the constant with it; one boot falsified that, and the
// number below now rests on the margin argument instead.
//
// 128 is deliberately 2x the largest granule any target reports, because the
// two failure directions are not symmetric: over-padding wastes 512 bytes of
// BSS exactly once, while under-padding silently restores the contention the
// padding exists to remove -- with no symptom a test would catch. Margin is
// also the only defence available, because CTR_EL0 exposes DminLine and CWG
// but NOT the line size of outer cache levels, so any hardware-queried pad is
// a lower bound on the granule that actually governs sharing, never the
// answer.
//
// It must be a compile-time constant because struct layout is. `cwg` records
// what the hardware claims and gic.cpu_irq_counter_geometry fails loudly if a
// target ever outgrows this, so the number cannot go quietly stale.
#define CACHE_LINE_MAX_BYTES 128u

// Record the calling CPU's identity into slot `cpu`. Called once per CPU at
// bring-up: boot_main for CPU 0, per_cpu_main for each secondary. Reads only
// this CPU's banked registers, so it MUST run on the CPU it is recording.
void hw_cpu_ident_detect(unsigned cpu);

// Identity of `cpu`, or NULL if out of range or never brought up. A caller
// must handle NULL: a DTB-declared CPU that failed PSCI never records one.
const struct hw_cpu_ident *hw_cpu_ident(unsigned cpu);

#ifdef KERNEL_TESTS
// Does this CTR_EL0 describe an I-cache that an invalidate by one VA may leave
// holding a line fetched through ANOTHER VA of the same PA? Anything but PIPT
// (L1Ip, bits 15:14, != 0b11). A VIPT I-cache whose way exceeds the page aliases
// (Cortex-A53: 32 KiB, 2 ways), and Linux assumes every VIPT one does
// (cpuinfo_detect_icache_policy); so does this.
bool hw_ctr_icache_aliases(u64 ctr);
#endif // KERNEL_TESTS

// True once ANY CPU recorded an aliasing I-cache at bring-up (hw_cpu_ident_detect).
// arch_icache_sync_range then invalidates the whole I-cache instead of by VA.
bool hw_icache_aliasing(void);

// How many bytes one DC ZVA clears on every CPU that has come up: the smallest of what they
// say, for a loop can be taken to another CPU in the middle, and steps of the larger one's would
// leave gaps there. 0 when it is not to be used: a CPU forbids it (DCZID_EL0.DZP), or none has
// come up yet.
u32 hw_zva_block(void);
#ifdef KERNEL_TESTS
u32 hw_zva_meet(u32 so_far, u64 dczid);
#endif

#ifdef KERNEL_TESTS
// Witnesses for the sync policy: arch_icache_sync_range counts its calls, and
// separately the ones that invalidated the whole I-cache; a test may force the
// aliasing policy on (the QEMU and Pi targets are PIPT, so it is never on
// otherwise there).
extern u64 g_icache_sync_calls_for_test;
extern u64 g_icache_sync_all_for_test;
void hw_icache_aliasing_force_for_test(bool on);
#endif

// Singleton populated by hw_features_detect at boot. Read-only after
// init.
extern struct hw_features g_hw_features;

// Read ID registers and populate g_hw_features. Idempotent in the
// trivial sense (reads the same registers each call). Call once,
// early in boot_main.
void hw_features_detect(void);

// Compose a comma-separated string listing detected hardening
// features for the boot banner. Writes into `buf` (cap `cap`).
// Returns the number of bytes written (excluding NUL).
//
// Format example: "PAC,BTI,MTE2,LSE,CRC32"
unsigned hw_features_describe(char *buf, unsigned cap);

#endif // THYLACINE_ARCH_ARM64_HWFEAT_H

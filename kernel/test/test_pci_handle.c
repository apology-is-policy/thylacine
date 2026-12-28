// Tests for kernel/pci_handle.c (pci-1b) — the KObj_PCI claim lifecycle.
//
// Exercises kobj_pci_claim against the live, idle virtio-rng-pci function
// (tools/run-vm.sh attaches virtio-rng-pci; the kernel CSPRNG drives the
// SEPARATE virtio-rng-MMIO slot, so rng-pci is undriven and safe to claim,
// program BARs on, and quiesce). No virtqueue / DRIVER_OK handshake is done, so
// the enabled bus-master never DMAs; the claim is unref'd promptly, leaving the
// device decode-off.
//
// Tests capture state + unref BEFORE asserting (TEST_ASSERT returns on failure),
// so a mid-test failure never strands a live claim into the next test (which
// would then fail the exclusivity check spuriously).

#include "test.h"
#include <thylacine/errno.h>

#include <thylacine/burrow.h>
#include <thylacine/mmio_handle.h>     // kobj_mmio_pa_claimed
#include <thylacine/page.h>            // PAGE_SIZE
#include <thylacine/pci_handle.h>
#include <thylacine/pci_irq.h>         // pci_irq_create, and the runner's release
#include <thylacine/virtio.h>          // VIRTIO_DEVICE_ID_RNG
#include <thylacine/virtio_pci.h>      // virtio_pci_find_by_device_id
#include <thylacine/handle.h>          // handle_get/put/close, RIGHT_*, KOBJ_PCI
#include <thylacine/sched.h>           // current_thread
#include <thylacine/thread.h>          // struct Thread / Proc
#include <thylacine/vma.h>             // VMA_PROT_*

#include "../../arch/arm64/gic.h"        // gic_dist_pa: registers that every machine has
#include "../../arch/arm64/mmu.h"
#include "../../mm/slub.h"             // kmalloc / kfree / KP_ZERO
#include <thylacine/syscall.h>

// The pci-1c syscall handlers are driven directly to exercise the cap gate /
// handle mint / validation paths.
// The SUCCESS copy-out (SYS_PCI_INFO) + the BAR burrow-map (SYS_PCI_MAP_BAR)
// need a real user buffer + user address space, which the in-kernel kproc
// context cannot supply, so those are proven by the pci-2 userspace probe.

// Deterministic (no-hardware) regression for the BAR-size decode. A 32-bit
// BAR's size mask occupies only the low 32 bits, so it MUST be inverted in
// 32-bit width -- a 64-bit invert sets the upper 32 bits and yields a bogus
// multi-exabyte size (the pci-1b self-found bug, where lo_mask=0xfffff000
// decoded to 0xffffffff00001000 instead of 0x1000 and failed BAR allocation).
void test_pci_bar_decode_size(void) {
    // 32-bit BARs: hi=0, is64=false. The exact bug vector first.
    TEST_EXPECT_EQ(pci_bar_decode_size(0xfffff000u, 0u, false), 0x1000ull,
                   "32-bit 4 KiB BAR must decode to 0x1000 (not a 64-bit invert)");
    TEST_EXPECT_EQ(pci_bar_decode_size(0xffffff00u, 0u, false), 0x100ull,
                   "32-bit 256 B BAR mis-decoded");
    TEST_EXPECT_EQ(pci_bar_decode_size(0xfff00000u, 0u, false), 0x100000ull,
                   "32-bit 1 MiB BAR mis-decoded");
    TEST_EXPECT_EQ(pci_bar_decode_size(0x80000000u, 0u, false), 0x80000000ull,
                   "32-bit 2 GiB BAR mis-decoded");

    // 64-bit BARs: invert the full (hi:lo) combined mask.
    TEST_EXPECT_EQ(pci_bar_decode_size(0xffffc000u, 0xffffffffu, true), 0x4000ull,
                   "64-bit 16 KiB BAR mis-decoded");
    TEST_EXPECT_EQ(pci_bar_decode_size(0xf0000000u, 0xffffffffu, true), 0x10000000ull,
                   "64-bit 256 MiB BAR mis-decoded");
    TEST_EXPECT_EQ(pci_bar_decode_size(0x00000000u, 0xfffffffeu, true),
                   0x200000000ull,
                   "64-bit 8 GiB BAR (high-dword mask only) mis-decoded");

    // Degenerate: a full-width writable mask (2^N) is rejected as 0.
    TEST_EXPECT_EQ(pci_bar_decode_size(0x00000000u, 0u, false), 0x0ull,
                   "unimplemented 32-bit mask must decode to 0");
    TEST_EXPECT_EQ(pci_bar_decode_size(0x00000000u, 0u, true), 0x0ull,
                   "full-width 64-bit mask (2^64) must decode to 0");
}

// A hostile size mask (bits 5..12 read-only zero) decodes to 0x1ff0, a size no
// claim holds: the create says EINVAL, and the claim's caller, who gave a device
// id and no range, hears EIO. The claim's other refusals keep their names.
void test_pci_bar_claim_errno(void) {
    u64 size = pci_bar_decode_size(0xffffe010u, 0u, false);
    TEST_EXPECT_EQ(size, 0x1ff0ull, "premise: the mask decodes to no whole page");
    int merr = 0;
    struct KObj_MMIO *m = kobj_mmio_create(0xF00050000ull, (size_t)size, &merr);
    TEST_ASSERT(m == NULL, "premise: the create refuses that size");
    TEST_EXPECT_EQ(merr, -T_E_INVAL, "premise: and names the argument");
    TEST_EXPECT_EQ(pci_bar_claim_errno(merr), -T_E_IO, "the claim names the device");
    TEST_EXPECT_EQ(pci_bar_claim_errno(-T_E_BUSY), -T_E_BUSY, "a range held stays EBUSY");
    TEST_EXPECT_EQ(pci_bar_claim_errno(-T_E_NOMEM), -T_E_NOMEM, "no memory stays ENOMEM");
    TEST_EXPECT_EQ(pci_bar_claim_errno(0), -T_E_IO, "a refusal without a reason is EIO");
}

// --- pci_walk_caps hostile-layout rejection (deterministic, no hardware) -----
//
// Drives pci_walk_caps over a synthetic in-RAM config-space buffer (the cfg
// reads are mmio_read*, which work on plain RAM). Exercises the
// config-space-mediation rejections a real device cap walk must enforce: a
// capability-pointer loop (bounded, not hung), an out-of-range BAR index, a
// reference to an unassigned BAR, and a region exceeding the BAR's decoded size.
// pci_walk_caps is declared in <thylacine/pci_handle.h> (included above).

static void cfg_put16(u8 *cfg, u32 off, u16 v) {
    cfg[off]     = (u8)(v & 0xFFu);
    cfg[off + 1] = (u8)((v >> 8) & 0xFFu);
}
static void cfg_put32(u8 *cfg, u32 off, u32 v) {
    cfg[off]     = (u8)(v & 0xFFu);
    cfg[off + 1] = (u8)((v >> 8) & 0xFFu);
    cfg[off + 2] = (u8)((v >> 16) & 0xFFu);
    cfg[off + 3] = (u8)((v >> 24) & 0xFFu);
}
// Write a VIRTIO_PCI vendor capability at `at`: next pointer, cfg_type, bar
// index, region offset, region length (notify_off_multiplier left 0).
static void cfg_put_vcap(u8 *cfg, u32 at, u8 next, u8 cfg_type, u8 bar,
                         u32 offset, u32 length) {
    cfg[at + 0] = PCI_CAP_ID_VNDR;
    cfg[at + 1] = next;
    cfg[at + 2] = cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG ? 20 : 16;
    cfg[at + 3] = cfg_type;
    cfg[at + 4] = bar;
    cfg_put32(cfg, at + 8, offset);
    cfg_put32(cfg, at + 12, length);
    cfg_put32(cfg, at + 16, 0);  // notify_off_multiplier
}

// Write a SHARED_MEMORY (cfg_type 8) virtio_pci_cap64 at `at`: the base cap's
// offset/length carry the LOW halves, the hi dwords follow at +16/+20, and the
// cap's id byte (+5) is the shmid.
static void cfg_put_shmcap(u8 *cfg, u32 at, u8 next, u8 bar, u8 shmid,
                           u64 offset, u64 length) {
    cfg[at + 0] = PCI_CAP_ID_VNDR;
    cfg[at + 1] = next;
    cfg[at + 2] = 0x18;          // cap_len (unread by the walk)
    cfg[at + 3] = (u8)VIRTIO_PCI_CAP_SHARED_MEMORY_CFG;
    cfg[at + 4] = bar;
    cfg[at + 5] = shmid;
    cfg_put32(cfg, at + 8,  (u32)(offset & 0xFFFFFFFFu));
    cfg_put32(cfg, at + 12, (u32)(length & 0xFFFFFFFFu));
    cfg_put32(cfg, at + 16, (u32)(offset >> 32));
    cfg_put32(cfg, at + 20, (u32)(length >> 32));
}

// Allocate a zeroed 0x100-byte synthetic config buffer + a KObj_PCI (BAR 0
// present, 4 KiB) via kmalloc(KP_ZERO) -- the kernel has no `memset` symbol, so a
// large stack `= {0}` would emit an undefined memset call. Binds `d` to the
// config + pre-sets the cap-list status bit and the first-cap pointer (0x40).
// Returns false on OOM (frees any partial allocation). 0x100 covers every
// offset these cases read (the shm cases chain 24-byte cap64s at 0x40 / 0x58 /
// 0x70 -- chained caps MUST NOT overlap, or a later cap's header clobbers an
// earlier cap's offset/length fields before the walk reads them).
static bool walk_setup(u8 **cfg, struct KObj_PCI **k, struct virtio_pci_dev *d) {
    *cfg = kmalloc(0x100, KP_ZERO);
    *k   = kmalloc(sizeof(**k), KP_ZERO);
    if (!*cfg || !*k) {
        kfree(*cfg);
        kfree(*k);
        *cfg = NULL;
        *k = NULL;
        return false;
    }
    (*k)->magic = KOBJ_PCI_MAGIC;
    (*k)->bars[0].present = true;
    (*k)->bars[0].size = 0x1000;
    d->cfg = *cfg;
    cfg_put16(*cfg, PCI_CFG_STATUS, PCI_STATUS_CAP_LIST);
    (*cfg)[PCI_CFG_CAP_PTR] = 0x40;
    return true;
}

// The claim maps a function's common block and its routing table wherever they begin in a page.
// QEMU's functions have both at the start of one, so this one is made up, over the
// interrupt controller's registers.
void test_pci_control_blocks_inside_a_page(void) {
    struct KObj_PCI *k = kmalloc(sizeof(*k), KP_ZERO);
    TEST_ASSERT(k != NULL, "the made-up function");
    k->bars[1].pa = gic_dist_pa();
    k->regions[VIRTIO_PCI_CAP_COMMON_CFG - 1] = (struct pci_region){ .present = true, .bar = 1, .offset = 0x18, .length = 56 };
    k->msix = (struct pci_msix){ .cap_offset = 0x40, .entries = 2, .table_bar = 1, .table_offset = 0x208 };
    const int rc = pci_map_control_for_test(k);
    const uintptr_t common = (uintptr_t)k->common_cfg, table = (uintptr_t)k->msix_table;
    kfree(k);
    TEST_EXPECT_EQ(rc, 0, "a block that begins inside a page is refused");
    TEST_EXPECT_EQ(common & (PAGE_SIZE - 1), 0x18u, "the common block is not at its place in the page");
    TEST_EXPECT_EQ(table & (PAGE_SIZE - 1), 0x208u, "the routing table is not at its place in the page");
    const u64 par = mmu_translate_for_test((const void *)common, false);
    TEST_ASSERT(!(par & 1u) && (par & 0x0000fffffffff000ull) == gic_dist_pa(), "another page is mapped");
}

// Each case gets fresh claim state: production walks once before publication.
// Include both successful nontrivial windows and hostile config layouts.
void test_pci_msix_windows(void) {
    for (u32 scenario = 0; scenario < 12; scenario++) {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "MSI-X fixture allocation");
        k->bars[0].size = 0x10000;
        cfg[0x40] = PCI_CAP_ID_MSIX;
        cfg_put16(cfg, 0x42, 63); // 64 entries = 1024 table bytes, 8 PBA bytes
        cfg_put32(cfg, 0x44, 0x2800); // page [0x2000,0x3000)
        cfg_put32(cfg, 0x48, 0x5800); // page [0x5000,0x6000)
        switch (scenario) {
        case 1: cfg_put32(cfg, 0x48, 0x2c00); break; // same page, disjoint bytes
        case 2: cfg_put32(cfg, 0x44, 0x2806); break; // bad table BIR
        case 3: cfg_put32(cfg, 0x48, 0x5801); break; // absent PBA BAR
        case 4: cfg_put32(cfg, 0x44, 0xfff8); break; // table extends past BAR
        case 5: cfg_put32(cfg, 0x48, 0x10000); break; // PBA past BAR
        case 6: cfg_put32(cfg, 0x48, 0x2808); break; // table/PBA overlap
        case 7: cfg[0x41] = 0xfc; cfg[0xfc] = PCI_CAP_ID_MSIX; break; // truncated cap
        case 8: // two MSI-X capabilities are ambiguous, not first-one-wins
            cfg[0x41] = 0x50; cfg[0x50] = PCI_CAP_ID_MSIX; break;
        case 9: // device config shares a protected page
            cfg[0x41] = 0x50;
            cfg_put_vcap(cfg, 0x50, 0, VIRTIO_PCI_CAP_DEVICE_CFG, 0, 0x2f00, 8);
            break;
        case 10: // truncated notify cap must not read its multiplier
            cfg[0x40] = PCI_CAP_ID_VNDR; cfg[0x42] = 16;
            cfg[0x43] = VIRTIO_PCI_CAP_NOTIFY_CFG; break;
        case 11: // the two holes consume a routing-only BAR entirely
            k->bars[0].size = 0x1000;
            cfg_put32(cfg, 0x44, 0); cfg_put32(cfg, 0x48, 0x800); break;
        }
        int rc = pci_walk_caps(k, &d);
        bool valid = scenario == 0 || scenario == 1 || scenario == 11;
        bool good = (rc == 0) == valid;
        if (valid && rc == 0) {
            struct pci_map_window windows[PCI_MAP_WINDOW_MAX];
            u32 n = kobj_pci_map_windows(k, windows);
            good = good && n == (scenario == 0 ? 3u : scenario == 1 ? 2u : 0u);
            if (scenario != 11) {
                good = good && windows[0].offset == 0 && windows[0].length == 0x2000;
                good = good && windows[1].offset == 0x3000;
                good = good && windows[1].length == (scenario == 0 ? 0x2000u : 0xd000u);
                if (scenario == 0)
                    good = good && windows[2].offset == 0x6000 && windows[2].length == 0xa000;
            }
            for (u32 i = 0; i < n; i++)
                good = good && kobj_pci_user_range(k, windows[i].bar,
                    windows[i].offset, windows[i].length) && windows[i].reserved == 0;
            good = good && !kobj_pci_user_range(k, 0, 0, k->bars[0].size);
            good = good && !kobj_pci_user_range(k, 0, 0xfffffffffffff000ull, 0x2000);
            good = good && !kobj_pci_user_range(k, 0, 0, 0);
            good = good && !kobj_pci_user_range(k, 0, 1, 4096);
        }
        kfree(cfg); kfree(k);
        TEST_EXPECT_EQ(good, true, "MSI-X layout/window rejection or complement");
    }
}

void test_pci_walk_caps_hostile(void) {
    const u8 COMMON = (u8)VIRTIO_PCI_CAP_COMMON_CFG;

    // A: a cap-pointer loop must fail, not merely terminate successfully. cfg_type 5 (PCI_CFG) is outside [1,4], so no region resolve runs --
    // this isolates the loop-termination property.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "case A alloc");
        cfg_put_vcap(cfg, 0x40, 0x48, 5, 0, 0, 0);
        cfg_put_vcap(cfg, 0x48, 0x40, 5, 0, 0, 0);   // 0x48 -> 0x40 -> loop
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0, "a cap-pointer loop must be rejected");
    }

    // B: a cap with an out-of-range BAR index must be rejected.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "case B alloc");
        cfg_put_vcap(cfg, 0x40, 0x00, COMMON, PCI_BAR_COUNT, 0, 0x10);   // bar == 6
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0, "an out-of-range cap BAR index must be rejected");
    }

    // C: a cap referencing an unassigned (not-present) BAR must be rejected.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "case C alloc");   // only BAR 0 present
        cfg_put_vcap(cfg, 0x40, 0x00, COMMON, 1, 0, 0x10);   // BAR 1 not present
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0, "a cap referencing an unassigned BAR must be rejected");
    }

    // D: a region whose offset+length exceeds the BAR's decoded size must be
    // rejected (the OOB-region guard; the integer math is u64-widened).
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "case D alloc");
        cfg_put_vcap(cfg, 0x40, 0x00, COMMON, 0, 0x800, 0x1000);   // 0x1800 > 0x1000
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0, "a region exceeding the BAR's decoded size must be rejected");
    }

    // E: control -- a well-formed common-cfg cap resolves cleanly + records the
    // region (proves the rejections above are not vacuously failing every input).
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "case E alloc");
        cfg_put_vcap(cfg, 0x40, 0x00, COMMON, 0, 0, 0x38);   // valid common region
        int r = pci_walk_caps(k, &d);
        bool present = k->regions[COMMON - 1].present;
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r == 0, "a well-formed common-cfg cap must resolve");
        TEST_ASSERT(present, "the resolved common region must be recorded present");
    }
}

// --- cfg_type 8 shared-memory discovery (#166 / Warp-2; deterministic) -------
//
// Same synthetic-config harness as the hostile walk above. The 64-bit halves
// get DISCRIMINATING vectors: case B's stored-value asserts fail if offset_hi
// is dropped (a low-only parse still returns 0 there), and case C's verdict
// itself flips if length_hi is dropped (0x1_00000100 > a 4 KiB BAR only when
// the high dword is honored). Case E is the overflow-wrap vector a naive
// offset+length compare would accept.
void test_pci_walk_caps_shm(void) {
    // A: a well-formed small shm cap resolves alongside a common-cfg region
    //    (the two ladders don't disturb each other), and records shmid/bar.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "shm case A alloc");
        cfg_put_vcap(cfg, 0x40, 0x58, (u8)VIRTIO_PCI_CAP_COMMON_CFG, 0, 0, 0x38);
        cfg_put_shmcap(cfg, 0x58, 0x00, 0, 1, 0x200, 0x400);
        int r = pci_walk_caps(k, &d);
        bool common  = k->regions[VIRTIO_PCI_CAP_COMMON_CFG - 1].present;
        bool present = k->shm[0].present;
        u8   shmid   = k->shm[0].shmid;
        u8   bar     = k->shm[0].bar;
        u64  off     = k->shm[0].offset;
        u64  len     = k->shm[0].length;
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r == 0, "a well-formed shm cap must not fail the walk");
        TEST_ASSERT(common, "the common region must still resolve beside a shm cap");
        TEST_ASSERT(present, "the shm region must be recorded present");
        TEST_EXPECT_EQ((u64)shmid, 1ull, "shm shmid must come from the cap id byte");
        TEST_EXPECT_EQ((u64)bar, 0ull, "shm bar index mis-recorded");
        TEST_EXPECT_EQ(off, 0x200ull, "shm offset mis-recorded");
        TEST_EXPECT_EQ(len, 0x400ull, "shm length mis-recorded");
    }

    // B: 64-bit halves assemble. Synthetic 8 GiB BAR; offset_hi = 1. A parse
    //    that drops the hi dwords still SUCCEEDS here — the stored offset is
    //    what discriminates.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "shm case B alloc");
        k->bars[0].size = 0x200000000ull;   // 8 GiB (synthetic; no hardware)
        cfg_put_shmcap(cfg, 0x40, 0x00, 0, 1, 0x100000000ull, 0x80000000ull);
        int r = pci_walk_caps(k, &d);
        u64 off = k->shm[0].offset;
        u64 len = k->shm[0].length;
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r == 0, "an in-bounds 64-bit shm cap must resolve");
        TEST_EXPECT_EQ(off, 0x100000000ull,
                       "shm offset_hi dword dropped (offset must be 4 GiB)");
        TEST_EXPECT_EQ(len, 0x80000000ull, "shm length mis-assembled");
    }

    // C: length_hi flips the verdict. Real length 0x1_00000100 > the 4 KiB
    //    BAR — a low-only parse sees 0x100 and ACCEPTS.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "shm case C alloc");
        cfg_put_shmcap(cfg, 0x40, 0x00, 0, 1, 0, 0x100000100ull);
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0,
                    "a shm length exceeding the BAR via length_hi must be rejected");
    }

    // D: hostile BAR references — out-of-range index, then unassigned BAR.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "shm case D1 alloc");
        cfg_put_shmcap(cfg, 0x40, 0x00, (u8)PCI_BAR_COUNT, 1, 0, 0x100);
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0, "a shm cap with an out-of-range BAR index must be rejected");
    }
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "shm case D2 alloc");
        cfg_put_shmcap(cfg, 0x40, 0x00, 1, 1, 0, 0x100);   // BAR 1 not present
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0, "a shm cap referencing an unassigned BAR must be rejected");
    }

    // E: the overflow-wrap vector. offset 0x1000 (== BAR size, so offset alone
    //    passes a <= check) + length 2^64-0x1000 wraps offset+length to 0 — a
    //    naive sum compare accepts; the non-wrapping form must reject.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "shm case E alloc");
        cfg_put_shmcap(cfg, 0x40, 0x00, 0, 1, 0x1000, 0xFFFFFFFFFFFFF000ull);
        int r = pci_walk_caps(k, &d);
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r < 0, "a wrapping shm offset+length must be rejected");
    }

    // F: slot exhaustion is bounded, not hostile — a third shm cap is ignored
    //    (first two win), and the walk still succeeds.
    {
        u8 *cfg;
        struct KObj_PCI *k;
        struct virtio_pci_dev d = {0};
        TEST_ASSERT(walk_setup(&cfg, &k, &d), "shm case F alloc");
        cfg_put_shmcap(cfg, 0x40, 0x58, 0, 0, 0x000, 0x100);
        cfg_put_shmcap(cfg, 0x58, 0x70, 0, 1, 0x100, 0x100);
        cfg_put_shmcap(cfg, 0x70, 0x00, 0, 2, 0x200, 0x100);
        int r = pci_walk_caps(k, &d);
        bool s0 = k->shm[0].present, s1 = k->shm[1].present;
        u8 id0 = k->shm[0].shmid, id1 = k->shm[1].shmid;
        kfree(cfg);
        kfree(k);
        TEST_ASSERT(r == 0, "extra shm caps beyond the slots must not fail the walk");
        TEST_ASSERT(s0 && s1, "the first two shm caps must occupy the two slots");
        TEST_EXPECT_EQ((u64)id0, 0ull, "slot 0 must hold the FIRST cap (discovery order)");
        TEST_EXPECT_EQ((u64)id1, 1ull, "slot 1 must hold the SECOND cap");
    }
}

// A device-id that is never present on the v1.0 VirtIO device set.
#define PCI_TEST_ABSENT_DEVICE_ID  0xFFFEu

// True if the idle virtio-rng-pci is present (the claim target).
// tools/run-vm.sh always attaches and declares it, so its absence FAILS the
// test; a launcher that did not declare it makes the test a counted skip.
static bool rng_pci_present(void) {
    return test_requires(virtio_pci_find_by_device_id(VIRTIO_DEVICE_ID_RNG, 0) != NULL,
                         "thylacine.virtio-pci-rng", 0, true,
                         "no PCI function carries its DeviceID");
}

// Claim the idle rng-pci, validate the assigned BARs + the resolved COMMON_CFG
// region + the swizzled INTID, then release it.
void test_pci_claim_rng(void) {
    if (!rng_pci_present()) return;

    struct KObj_PCI *k = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);

    // Capture everything we assert on, then unref, so the device is released
    // regardless of any assertion outcome.
    bool got            = (k != NULL);
    bool magic_ok       = false;
    int  present_bars   = 0;
    bool bars_ok        = true;        // every present BAR is well-formed
    bool common_present = false;
    u8   common_bar     = 0xFF;
    bool intid_valid    = false;
    u32  intid          = 0;

    if (k) {
        magic_ok = (k->magic == KOBJ_PCI_MAGIC);
        for (u32 i = 0; i < PCI_BAR_COUNT; i++) {
            if (!k->bars[i].present) continue;
            present_bars++;
            if (k->bars[i].pa == 0)                      bars_ok = false;
            if ((k->bars[i].pa & (PAGE_SIZE - 1)) != 0)  bars_ok = false;
            if (k->bars[i].size == 0)                    bars_ok = false;
            if (k->bars[i].mmio == NULL)                 bars_ok = false;
        }
        struct pci_region *cr = &k->regions[VIRTIO_PCI_CAP_COMMON_CFG - 1];
        common_present = cr->present;
        common_bar     = cr->bar;
        intid_valid    = k->intid_valid;
        intid          = k->intid;

        kobj_pci_unref(k);
    }

    TEST_ASSERT(got, "kobj_pci_claim(RNG, 0) returned NULL for a present device");
    TEST_ASSERT(magic_ok, "claimed KObj_PCI has a bad magic");
    TEST_ASSERT(present_bars >= 1, "rng-pci claim assigned no memory BAR");
    TEST_ASSERT(bars_ok, "an assigned BAR is malformed (pa/size/align/mmio)");
    // A modern virtio-pci device exposes a common-config region; rng-pci is
    // modern (device_id 0x1044).
    TEST_ASSERT(common_present, "COMMON_CFG region did not resolve from the cap walk");
    TEST_ASSERT(common_bar < PCI_BAR_COUNT, "COMMON_CFG region references an out-of-range BAR");
    // The DTB interrupt-map is present on QEMU virt (proven by dtb.pci_intx_route).
    TEST_ASSERT(intid_valid, "INTx routing did not resolve from the DTB");
    TEST_ASSERT(intid >= 35 && intid <= 38, "swizzled INTID outside the [35,38] window");
}

// What the runner does with a function that a failing test has left claimed, and with an endpoint of it.
void test_pci_claims_left_are_given_back(void) {
    if (!rng_pci_present()) return;

    struct KObj_PCI *k = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    int err = 0;
    struct KObj_IRQ *irq = k ? pci_irq_create(k, PCI_IRQ_INTX, 0, &err) : NULL;
    u32 ends   = pci_irq_test_release();
    u32 claims = kobj_pci_test_release();
    struct KObj_PCI *next = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    if (next) kobj_pci_unref(next);
    u32 none = pci_irq_test_release() + kobj_pci_test_release();

    TEST_ASSERT(k != NULL && irq != NULL, "a function and an endpoint of it");
    TEST_EXPECT_EQ(ends, 1u, "the endpoint was not found");
    TEST_EXPECT_EQ(claims, 1u, "the function was not found");
    TEST_ASSERT(next != NULL, "it can be claimed again");
    TEST_EXPECT_EQ(none, 0u, "something is found where nothing is left");
}

// Claiming a device-id with no matching VirtIO-PCI function returns NULL.
void test_pci_claim_unknown(void) {
    struct KObj_PCI *k = kobj_pci_claim(PCI_TEST_ABSENT_DEVICE_ID, 0, NULL);
    if (k) kobj_pci_unref(k);            // defensive — should never happen
    TEST_ASSERT(k == NULL, "claim of an absent device-id should return NULL");
}

// A second claim of an already-claimed function is rejected; a re-claim after
// the first is released succeeds (the exclusivity slot is freed on unref).
void test_pci_claim_exclusive(void) {
    if (!rng_pci_present()) return;

    struct KObj_PCI *k1 = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    struct KObj_PCI *k2 = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);   // must fail while k1 alive

    bool k1_ok      = (k1 != NULL);
    bool k2_blocked = (k2 == NULL);

    if (k2) kobj_pci_unref(k2);          // defensive cleanup on the bug path
    if (k1) kobj_pci_unref(k1);

    // After releasing k1, the function is re-claimable.
    struct KObj_PCI *k3 = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    bool k3_ok = (k3 != NULL);
    if (k3) kobj_pci_unref(k3);

    TEST_ASSERT(k1_ok, "first rng-pci claim failed");
    TEST_ASSERT(k2_blocked, "second claim of a live function should be rejected (exclusivity)");
    TEST_ASSERT(k3_ok, "re-claim after release failed (exclusivity slot not freed)");
}

// The last unref releases every assigned BAR's PA claim back to g_mmio_claims.
void test_pci_unref_releases_bars(void) {
    if (!rng_pci_present()) return;

    struct KObj_PCI *k = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    if (!k) { TEST_ASSERT(false, "rng-pci claim failed"); return; }

    u64  pa[PCI_BAR_COUNT];
    bool before[PCI_BAR_COUNT];
    int  n = 0;
    for (u32 i = 0; i < PCI_BAR_COUNT; i++) {
        if (!k->bars[i].present) continue;
        pa[n]     = k->bars[i].pa;
        before[n] = kobj_mmio_pa_claimed(pa[n], PAGE_SIZE);   // claimed while alive
        n++;
    }

    kobj_pci_unref(k);   // no user mapping took a burrow ref -> the claim frees

    bool after[PCI_BAR_COUNT];
    for (int j = 0; j < n; j++) {
        after[j] = kobj_mmio_pa_claimed(pa[j], PAGE_SIZE);
    }

    TEST_ASSERT(n >= 1, "claim assigned no BAR to check");
    for (int j = 0; j < n; j++) {
        TEST_ASSERT(before[j], "an assigned BAR PA was not claimed while the KObj_PCI was alive");
        TEST_ASSERT(!after[j], "a BAR PA stayed claimed after the last unref (claim leak)");
    }
}

// The live count returns to its baseline after a claim + unref (no leak).
void test_pci_live_count_balances(void) {
    if (!rng_pci_present()) return;

    u64 base = kobj_pci_live_count();
    struct KObj_PCI *k = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    u64 during = kobj_pci_live_count();
    if (k) kobj_pci_unref(k);
    u64 after = kobj_pci_live_count();

    TEST_ASSERT(k != NULL, "rng-pci claim failed");
    TEST_ASSERT(during == base + 1, "live count did not increase by 1 on claim");
    TEST_ASSERT(after == base, "live count did not return to baseline on unref (leak)");
}

// SYS_PCI_* validation paths that need no minted handle (always clean -- no
// claim slot taken, no handle leaked). Runs in kproc, which holds CAP_HW_CREATE,
// so the cap gate passes and these reject on the *argument* checks.
void test_pci_syscall_reject(void) {
    // The high word is the ordinal: id 0, nth 1 names no function (no slot taken).
    TEST_EXPECT_EQ(sys_pci_claim_handler(0x100000000ull, 0), -(s64)T_E_NODEV,
                   "SYS_PCI_CLAIM of id 0, nth 1 names no function: ENODEV");
    TEST_EXPECT_EQ(sys_pci_claim_handler(PCI_TEST_ABSENT_DEVICE_ID, 0), -(s64)T_E_NODEV,
                   "SYS_PCI_CLAIM of an absent device-id: ENODEV");
    // MAP_BAR / INFO with a bad fd -> handle_get fails -> -1.
    TEST_ASSERT(sys_pci_map_bar_handler(99999, 0x40000000ull, 0, VMA_PROT_READ) < 0,
                "SYS_PCI_MAP_BAR with a bad fd must fail");
    TEST_ASSERT(sys_pci_info_handler(99999, 0x40000000ull) < 0,
                "SYS_PCI_INFO with a bad fd must fail");
}

// The CLAIM -> mint -> inspect -> validation round-trip through the syscall
// handlers. kproc holds CAP_HW_CREATE, so the claim mints a real KOBJ_PCI fd;
// we inspect its kind + rights, exercise the MAP_BAR / INFO reject paths (all
// of which return BEFORE any burrow-map / copy-out, so no kproc address-space
// pollution + no user buffer needed), then RELEASE before asserting (TEST_ASSERT
// returns on failure -- releasing first never strands the live claim).
void test_pci_syscall_claim_info(void) {
    if (!rng_pci_present()) return;

    struct Proc *p = current_thread()->proc;

    s64  fd     = sys_pci_claim_handler(VIRTIO_DEVICE_ID_RNG, 0);
    bool minted = (fd >= 0);

    bool got    = false;
    int  kind   = -1;
    u64  rights = 0;
    if (minted) {
        struct Handle hh;
        if (handle_get(p, (hidx_t)fd, &hh) == 0) {
            got    = true;
            kind   = (int)hh.kind;
            rights = (u64)hh.rights;
            handle_put(&hh);
        }
    }

    // All four reject before touching a BAR mapping / the user buffer.
    s64 info_badva = minted ? sys_pci_info_handler((u64)fd, 0) : -1;                 // NULL info_va
    s64 map_oob    = minted ? sys_pci_map_bar_handler((u64)fd, 0x40000000ull,
                                                      PCI_BAR_COUNT, VMA_PROT_READ) : -1;  // OOB bar
    s64 map_prot0  = minted ? sys_pci_map_bar_handler((u64)fd, 0x40000000ull, 0, 0) : -1;  // prot==0
    s64 map_wonly  = minted ? sys_pci_map_bar_handler((u64)fd, 0x40000000ull, 0,
                                                      VMA_PROT_WRITE) : -1;          // W without R

    if (minted) handle_close(p, (hidx_t)fd);   // release BEFORE asserting

    TEST_ASSERT(minted, "SYS_PCI_CLAIM(rng) must mint a handle (kproc holds CAP_HW_CREATE)");
    TEST_ASSERT(got, "the minted fd must resolve to a live handle");
    TEST_EXPECT_EQ(kind, (int)KOBJ_PCI, "minted handle must be KOBJ_PCI");
    TEST_EXPECT_EQ(rights, (u64)(RIGHT_READ | RIGHT_WRITE | RIGHT_MAP),
                   "PCI claim mints exactly R|W|MAP (no TRANSFER -- I-5)");
    TEST_ASSERT(info_badva < 0, "SYS_PCI_INFO with a NULL info_va must fail");
    TEST_ASSERT(map_oob   < 0, "SYS_PCI_MAP_BAR with an out-of-range bar index must fail");
    TEST_ASSERT(map_prot0 < 0, "SYS_PCI_MAP_BAR with prot==0 must fail");
    TEST_ASSERT(map_wonly < 0, "SYS_PCI_MAP_BAR with W-without-R must fail");
}

// G-7c: the (id, nth) instance selector. nth 0 must agree with the historical
// first match; an over-large nth resolves nothing; and when a SECOND same-id
// function exists (two virtio-input functions: keyboard + tablet), nth 1
// resolves a DIFFERENT (bus,dev,fn) than nth 0 -- the property the tapestryd
// dual-input claim relies on. The two-instance leg self-skips when the config
// carries fewer than two input functions (THYLACINE_NO_INPUT boots).
void test_pci_claim_nth(void) {
    // The over-large-nth reject needs no device at all.
    u8 b, d, f;
    TEST_ASSERT(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0xFFFFu, &b, &d, &f) != 0,
        "an over-large nth must resolve no device");

    if (!rng_pci_present()) return;

    // nth 0 == the historical first match: resolve agrees with the claim.
    TEST_ASSERT(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0, &b, &d, &f) == 0,
        "nth 0 resolve of a present device failed");
    struct KObj_PCI *k = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    bool got    = (k != NULL);
    bool agrees = k && (k->bus == b && k->dev == d && k->fn == f);
    if (k) kobj_pci_unref(k);
    TEST_ASSERT(got, "nth 0 claim of a present device failed");
    TEST_ASSERT(agrees, "nth 0 resolve and claim must pick the SAME function (the I-34 gate coupling)");

    // The two-instance leg: distinct functions for nth 0 vs nth 1.
    u8 b0, d0, f0, b1, d1, f1;
    if (!test_requires(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_INPUT, 1, &b1, &d1, &f1) == 0,
                       "thylacine.virtio-pci-input", 1, true,
                       "no second PCI input function resolves"))
        return;
    TEST_ASSERT(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_INPUT, 0, &b0, &d0, &f0) == 0,
        "nth 1 resolved but nth 0 did not (enumeration walk broken)");
    TEST_ASSERT(b0 != b1 || d0 != d1 || f0 != f1,
        "nth 0 and nth 1 must name DISTINCT functions");

    // Both are independently claimable at once (the dual-input shape).
    struct KObj_PCI *k0 = kobj_pci_claim(VIRTIO_DEVICE_ID_INPUT, 0, NULL);
    struct KObj_PCI *k1 = kobj_pci_claim(VIRTIO_DEVICE_ID_INPUT, 1, NULL);
    bool both     = (k0 != NULL) && (k1 != NULL);
    bool distinct = both && (k0->bus != k1->bus || k0->dev != k1->dev || k0->fn != k1->fn);
    if (k1) kobj_pci_unref(k1);
    if (k0) kobj_pci_unref(k0);
    TEST_ASSERT(both, "two same-id functions must be independently claimable");
    TEST_ASSERT(distinct, "the two claims must own DISTINCT functions");
}

// A mapped function cannot be reclaimed after its ordinary handle closes.
// The retained whole BAR also keeps its excluded routing pages exclusive.
void test_pci_mapping_holds_function(void) {
    if (!rng_pci_present()) return;
    struct KObj_PCI *k = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    TEST_ASSERT(k != NULL, "claim idle RNG for mapping lifetime");
    struct pci_map_window windows[PCI_MAP_WINDOW_MAX];
    u32 n = kobj_pci_map_windows(k, windows);
    struct Burrow *b = n ? burrow_create_pci_mmio(k, windows[0].bar,
        windows[0].offset, windows[0].length) : NULL;
    if (!b) { kobj_pci_unref(k); TEST_ASSERT(false, "create PCI mapping"); }
    bool valid = b->kobj_pci == k && b->pa ==
        k->bars[windows[0].bar].pa + windows[0].offset;
    kobj_pci_unref(k); // ordinary handle closes; only the mapping pins k
    struct KObj_PCI *second = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    bool refused = second == NULL;
    if (second) kobj_pci_unref(second);
    burrow_unref(b);
    second = kobj_pci_claim(VIRTIO_DEVICE_ID_RNG, 0, NULL);
    bool released = second != NULL;
    if (second) kobj_pci_unref(second);
    TEST_ASSERT(valid, "mapping retains PCI owner and range PA");
    TEST_ASSERT(refused, "mapping prevents premature function reassignment");
    TEST_ASSERT(released, "last mapping drop releases function");
}

// P4-Ib: hw-handle integration tests via the handle table.
//
// Per specs/handles.tla NoHwDup + HwResourceExclusive. The handle-table
// side enforces:
//   - handle_dup of KOBJ_MMIO / KOBJ_IRQ returns -1 (NoHwDup);
//   - handle_close releases the underlying KObj refcount, which for
//     KObj_MMIO releases the PA claim and for KObj_IRQ disables the GIC line
//     + clears the INTID claim.

#include "test.h"
#include "../../arch/arm64/early.h"  // early_console_spi
#include "../../arch/arm64/exception.h"
#include <thylacine/allowance.h>    // hw_create_fault_arm_for_test
#include <thylacine/dma_handle.h>
#include <thylacine/dtb.h>          // dtb_pci_intid_is_level
#include <thylacine/errno.h>
#include <thylacine/pci_handle.h>
#include <thylacine/syscall.h>
#include <thylacine/virtio.h>       // VIRTIO_DEVICE_ID_RNG
#include <thylacine/virtio_pci.h>   // VIRTIO_PCI_MAX_DEVS
#include "../../mm/phys.h"         // phys_zone_bounds

#include <thylacine/extinction.h>
#include <thylacine/handle.h>
#include <thylacine/irqfwd.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/proc.h>
#include <thylacine/smp.h>          // IPI_RESCHED (R9 F142 test)
#include <thylacine/types.h>

#include "../../arch/arm64/uart.h"
#include "../../arch/arm64/timer.h" // TIMER_INTID_EL1_VIRT (R9 F142 test)
#include "../../arch/arm64/gic.h"   // gic_max_intid (R12-gic-edge F205 test)

#define TEST_PA_C   0xF00020000ull
#define TEST_PA_D   0xF00030000ull

// handle_dup of a KOBJ_MMIO handle returns -1 (NoHwDup invariant).
void test_handle_hw_mmio_dup_rejected(void) {
    struct Proc *kp = kproc();
    TEST_ASSERT(kp != NULL, "kproc NULL");

    struct KObj_MMIO *k = kobj_mmio_create(TEST_PA_C, PAGE_SIZE, NULL);
    TEST_ASSERT(k != NULL, "mmio create failed");

    hidx_t h = handle_alloc(kp, KOBJ_MMIO, RIGHT_READ | RIGHT_WRITE, k);
    TEST_ASSERT(h >= 0, "handle_alloc(KOBJ_MMIO) failed");

    hidx_t dup = handle_dup(kp, h, RIGHT_READ);
    TEST_ASSERT(dup < 0, "handle_dup(KOBJ_MMIO) should be rejected (NoHwDup)");

    int rc = handle_close(kp, h);
    TEST_EXPECT_EQ(rc, 0, "handle_close failed");
}

// handle_dup of a KOBJ_IRQ handle returns -1 (NoHwDup invariant).
// Uses SGI 1 (IPI_IRQFWD_TEST) — same INTID as the irqfwd suite. The
// previous test's kobj_irq_create may have left state; we destroy
// before re-creating to ensure a clean slot.
void test_handle_hw_irq_dup_rejected(void) {
    struct Proc *kp = kproc();
    TEST_ASSERT(kp != NULL, "kproc NULL");

    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "irq create failed (intid already claimed?)");

    hidx_t h = handle_alloc(kp, KOBJ_IRQ, RIGHT_SIGNAL, k);
    TEST_ASSERT(h >= 0, "handle_alloc(KOBJ_IRQ) failed");

    hidx_t dup = handle_dup(kp, h, RIGHT_SIGNAL);
    TEST_ASSERT(dup < 0, "handle_dup(KOBJ_IRQ) should be rejected (NoHwDup)");

    int rc = handle_close(kp, h);
    TEST_EXPECT_EQ(rc, 0, "handle_close failed");
    // After close: the KObj_IRQ refcount drops to 0, gic_disable_irq +
    // intid_release fire, so a subsequent kobj_irq_create can succeed.
}

// handle_close on a KOBJ_MMIO handle releases the underlying claim:
// the same PA can be re-claimed immediately after close.
void test_handle_hw_mmio_close_releases_claim(void) {
    struct Proc *kp = kproc();
    TEST_ASSERT(kp != NULL, "kproc NULL");

    struct KObj_MMIO *k1 = kobj_mmio_create(TEST_PA_D, PAGE_SIZE, NULL);
    TEST_ASSERT(k1 != NULL, "first mmio create failed");

    hidx_t h1 = handle_alloc(kp, KOBJ_MMIO, RIGHT_READ, k1);
    TEST_ASSERT(h1 >= 0, "handle_alloc failed");

    // Direct kobj_mmio_create for the same PA should fail (claim held).
    struct KObj_MMIO *blocked = kobj_mmio_create(TEST_PA_D, PAGE_SIZE, NULL);
    TEST_ASSERT(blocked == NULL, "claim should be held by h1");

    // Close the handle — releases k1's refcount → claim returned to pool.
    int rc = handle_close(kp, h1);
    TEST_EXPECT_EQ(rc, 0, "handle_close failed");

    // Now the claim is free; a fresh create should succeed.
    struct KObj_MMIO *k2 = kobj_mmio_create(TEST_PA_D, PAGE_SIZE, NULL);
    TEST_ASSERT(k2 != NULL, "create after close should succeed");
    kobj_mmio_unref(k2);
}

// R9 F142 (P0) regression: kobj_irq_create rejects kernel-reserved
// INTIDs. irqfwd_init pre-marks IPI_RESCHED (SGI 0) and
// TIMER_INTID_EL1_VIRT (PPI 27) in g_intid_claimed[]. A caller
// (kernel or syscall path with CAP_HW_CREATE) attempting either MUST
// receive NULL. Without this, any cap-holding userspace driver could
// overwrite the timer handler or IPI dispatch entry.
void test_handle_hw_irq_kernel_reserved_rejected(void) {
    int e0 = 0, et = 0;
    struct KObj_IRQ *k0 = kobj_irq_create(IPI_RESCHED, &e0);
    TEST_ASSERT(k0 == NULL, "kobj_irq_create(IPI_RESCHED=0) must be rejected");
    TEST_EXPECT_EQ(e0, -T_E_BUSY, "the kernel's reservation: EBUSY");
    struct KObj_IRQ *ktimer = kobj_irq_create(TIMER_INTID_EL1_VIRT, &et);
    TEST_ASSERT(ktimer == NULL,
                "kobj_irq_create(TIMER=27) must be rejected");
    TEST_EXPECT_EQ(et, -T_E_BUSY, "the kernel's reservation: EBUSY");
}

// handle_close on a KOBJ_IRQ handle releases the INTID claim: a fresh
// kobj_irq_create on the same INTID should succeed.
void test_handle_hw_irq_close_releases_intid(void) {
    struct Proc *kp = kproc();
    TEST_ASSERT(kp != NULL, "kproc NULL");

    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "irq create failed");

    hidx_t h = handle_alloc(kp, KOBJ_IRQ, RIGHT_SIGNAL, k);
    TEST_ASSERT(h >= 0, "handle_alloc failed");

    // Another create on the same INTID should fail (claim held).
    struct KObj_IRQ *blocked = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(blocked == NULL, "intid claim should be held");

    int rc = handle_close(kp, h);
    TEST_EXPECT_EQ(rc, 0, "handle_close failed");

    // Now a fresh create on the same INTID should succeed.
    struct KObj_IRQ *k2 = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k2 != NULL, "create after close should succeed");
    kobj_irq_unref(k2);
}

// R12-gic-edge audit close (F205 P3): intid > g_max_intid (runtime
// distributor line count from GICD_TYPER.ITLinesNumber) must be
// rejected by intid_try_claim before reaching ICFGR / ISENABLER
// writes. Without this tighter bound, a syscall caller with
// CAP_HW_CREATE could pass intid in (g_max_intid, GIC_NUM_INTIDS]
// and the helpers would issue UNPREDICTABLE register writes for
// unimplemented INTIDs per IHI 0069 §12.9.7.
void test_handle_hw_irq_out_of_range_rejected(void) {
    u32 max = gic_max_intid();
    TEST_ASSERT(max > 0,
                "gic_max_intid() must be > 0 after gic_init");
    // A controller that implements every INTID (Apple's vGIC reports 1020)
    // leaves no gap between the two bounds: the same create is then refused
    // by the architectural one. Either way the first INTID past the
    // implemented range is never claimable.
    TEST_ASSERT(max < GIC_NUM_INTIDS,
                "gic_max_intid() must stay inside the architectural range");
    int e = 0;
    struct KObj_IRQ *k = kobj_irq_create(max + 1u, &e);
    TEST_ASSERT(k == NULL,
                "kobj_irq_create(g_max_intid + 1) must be rejected by intid_try_claim");
    TEST_EXPECT_EQ(e, -T_E_INVAL, "an INTID past the implemented lines: EINVAL");
}

// The hardware creates answer each refusal with its own errno: EINVAL for a bad
// argument or an inadmissible kind, EBUSY for a resource another owner holds,
// ENODEV for no such device, ENOSPC for a full claim table, EIO for a function
// that fails its setup, ENOMEM for an allocation that fails. Each leg is one
// variable from a create that commits; every handle is closed before the first
// assertion, and each test ends with its kind's live count where it began.

static s64 hwc_call(u64 nr, u64 a0, u64 a1, u64 a2) {
    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[0] = a0;
    ctx.regs[1] = a1;
    ctx.regs[2] = a2;
    ctx.regs[8] = nr;
    TEST_SYSCALL_DISPATCH(&ctx);
    return (s64)ctx.regs[0];
}

static void hwc_close(s64 h) {
    if (h >= 0) handle_close(kproc(), (hidx_t)h);
}

// A create that meets an armed fault; *spent says this call and no other took it.
static s64 hwc_faulted(enum hw_fault f, u64 nr, u64 a0, u64 a1, u64 a2, bool *spent) {
    struct Proc *before = hw_create_fault_arm_for_test(f, kproc());
    s64 rc = hwc_call(nr, a0, a1, a2);
    struct Proc *left = hw_create_fault_arm_for_test(f, before);
    *spent = before == NULL && left == NULL;
    return rc;
}

// A synthetic page run past the other tests' ranges: neither a device nor RAM.
#define HWC_MMIO_PA    0xF00100000ull
#define HWC_MMIO_FILL  40u          // past the claim table's 32 slots

void test_handle_hw_mmio_create_answers_each_cause(void) {
    u64 live = kobj_mmio_live_count();
    const u64 rw = RIGHT_READ | RIGHT_WRITE;
    const u64 pa = HWC_MMIO_PA + PAGE_SIZE;
    paddr_t ram = 0, zone_end = 0;
    phys_zone_bounds(&ram, &zone_end);

    s64 held = hwc_call(SYS_MMIO_CREATE, HWC_MMIO_PA, PAGE_SIZE, rw);
    s64 overlap = hwc_call(SYS_MMIO_CREATE, HWC_MMIO_PA, PAGE_SIZE, rw);
    s64 no_rights = hwc_call(SYS_MMIO_CREATE, pa, PAGE_SIZE, 0);
    s64 empty = hwc_call(SYS_MMIO_CREATE, pa, 0, rw);
    s64 misaligned = hwc_call(SYS_MMIO_CREATE, pa + 8u, PAGE_SIZE, rw);
    s64 over_ram = hwc_call(SYS_MMIO_CREATE, (u64)ram, PAGE_SIZE, rw);
    bool oom_spent = false;
    s64 oom = hwc_faulted(HW_FAULT_OOM, SYS_MMIO_CREATE, pa, PAGE_SIZE, rw, &oom_spent);
    s64 kept = hwc_call(SYS_MMIO_CREATE, pa, PAGE_SIZE, rw);

    // The claim table, filled with real claims a page apart until it refuses.
    s64 filled[HWC_MMIO_FILL];
    u32 n = 0;
    s64 full = 0;
    u64 full_pa = 0;
    while (n < HWC_MMIO_FILL) {
        u64 at = HWC_MMIO_PA + (2u + n) * PAGE_SIZE;
        s64 h = hwc_call(SYS_MMIO_CREATE, at, PAGE_SIZE, rw);
        if (h < 0) { full = h; full_pa = at; break; }
        filled[n++] = h;
    }
    u32 took = n;
    s64 room = -1;
    if (n > 0 && full_pa) {
        hwc_close(filled[--n]);
        room = hwc_call(SYS_MMIO_CREATE, full_pa, PAGE_SIZE, rw);
    }
    hwc_close(room);
    for (u32 i = 0; i < n; i++) hwc_close(filled[i]);
    s64 legs[] = { held, overlap, no_rights, empty, misaligned, over_ram, oom, kept };
    for (u32 i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) hwc_close(legs[i]);

    TEST_ASSERT(held >= 0, "control: a free device page commits");
    TEST_EXPECT_EQ(overlap, -(s64)T_E_BUSY, "a range another claim holds: EBUSY");
    TEST_EXPECT_EQ(no_rights, -(s64)T_E_INVAL, "no rights: EINVAL");
    TEST_EXPECT_EQ(empty, -(s64)T_E_INVAL, "an empty range: EINVAL");
    TEST_EXPECT_EQ(misaligned, -(s64)T_E_INVAL, "a misaligned range: EINVAL");
    TEST_EXPECT_EQ(over_ram, -(s64)T_E_INVAL, "a range over RAM: EINVAL");
    TEST_ASSERT(oom_spent, "the armed allocation fault met this create");
    TEST_EXPECT_EQ(oom, -(s64)T_E_NOMEM, "an allocation that fails: ENOMEM");
    TEST_ASSERT(kept >= 0, "control: the same page, size and rights commit");
    TEST_ASSERT(took > 0 && took < HWC_MMIO_FILL, "the table took claims, then refused one");
    TEST_EXPECT_EQ(full, -(s64)T_E_NOSPC, "a full claim table: ENOSPC");
    TEST_ASSERT(room >= 0, "control: one slot freed, the refused claim commits");
    TEST_EXPECT_EQ(kobj_mmio_live_count(), live, "every leg released its range");
}

void test_handle_hw_irq_create_answers_each_cause(void) {
    u32 intid = test_irq_choose_spi();
    TEST_ASSERT(intid != 0xffffffffu, "topology needs a synthetic test SPI");
    u64 live = kobj_irq_live_count();
    u32 max = gic_max_intid();
    // A line the PCIe interrupt-map routes, when the machine has one.
    u32 routed = 0;
    bool lvl = false;
    for (u32 i = 32; i <= max && i < GIC_NUM_INTIDS && routed == 0; i++)
        if (dtb_pci_intid_is_level(i, &lvl)) routed = i;

    s64 held = hwc_call(SYS_IRQ_CREATE, intid, RIGHT_SIGNAL, 0);
    s64 claimed = hwc_call(SYS_IRQ_CREATE, intid, RIGHT_SIGNAL, 0);
    hwc_close(held);
    // The console's own line, when the machine has one.
    u32 cons_line = 0;
    s64 kernel_line = early_console_spi(&cons_line, &lvl) ? hwc_call(SYS_IRQ_CREATE, cons_line, RIGHT_SIGNAL, 0) : 0;
    s64 msi_pool = hwc_call(SYS_IRQ_CREATE, GIC_LPI_MIN, RIGHT_SIGNAL, 0);
    s64 pci_line = routed ? hwc_call(SYS_IRQ_CREATE, routed, RIGHT_SIGNAL, 0) : 0;
    s64 ppi = hwc_call(SYS_IRQ_CREATE, TIMER_INTID_EL1_VIRT, RIGHT_SIGNAL, 0);
    s64 beyond = hwc_call(SYS_IRQ_CREATE, (u64)max + 1u, RIGHT_SIGNAL, 0);
    s64 wide = hwc_call(SYS_IRQ_CREATE, (u64)intid | (1ull << 32), RIGHT_SIGNAL, 0);
    s64 no_rights = hwc_call(SYS_IRQ_CREATE, intid, 0, 0);
    bool oom_spent = false;
    s64 oom = hwc_faulted(HW_FAULT_OOM, SYS_IRQ_CREATE, intid, RIGHT_SIGNAL, 0, &oom_spent);
    s64 kept = hwc_call(SYS_IRQ_CREATE, intid, RIGHT_SIGNAL, 0);
    s64 legs[] = { claimed, kernel_line, msi_pool, pci_line, ppi, beyond, wide, no_rights, oom, kept };
    for (u32 i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) hwc_close(legs[i]);

    TEST_ASSERT(held >= 0, "control: a free SPI commits");
    TEST_EXPECT_EQ(claimed, -(s64)T_E_BUSY, "a line already claimed: EBUSY");
    if (cons_line) TEST_EXPECT_EQ(kernel_line, -(s64)T_E_BUSY, "the console's line: EBUSY");
    TEST_EXPECT_EQ(msi_pool, -(s64)T_E_BUSY, "a line of the MSI pool: EBUSY");
    if (routed) TEST_EXPECT_EQ(pci_line, -(s64)T_E_BUSY, "a PCI function's routed line: EBUSY");
    TEST_EXPECT_EQ(ppi, -(s64)T_E_INVAL, "a PPI: EINVAL");
    TEST_EXPECT_EQ(beyond, -(s64)T_E_INVAL, "an INTID past the GIC: EINVAL");
    TEST_EXPECT_EQ(wide, -(s64)T_E_INVAL, "an INTID past 32 bits: EINVAL");
    TEST_EXPECT_EQ(no_rights, -(s64)T_E_INVAL, "no rights: EINVAL");
    TEST_ASSERT(oom_spent, "the armed allocation fault met this create");
    TEST_EXPECT_EQ(oom, -(s64)T_E_NOMEM, "an allocation that fails: ENOMEM");
    TEST_ASSERT(kept >= 0, "control: the same line and rights commit");
    TEST_EXPECT_EQ(kobj_irq_live_count(), live, "every leg released its INTID");
}

// The three DMA mints differ only in their envelope.
static void hwc_dma_answers_each_cause(u64 nr, u64 envelope) {
    u64 live = kobj_dma_live_count();
    const u64 rwm = RIGHT_READ | RIGHT_WRITE | RIGHT_MAP;
    s64 held = hwc_call(nr, PAGE_SIZE, rwm, 0);
    s64 empty = hwc_call(nr, 0, rwm, 0);
    s64 over = hwc_call(nr, envelope + PAGE_SIZE, rwm, 0);
    s64 no_rights = hwc_call(nr, PAGE_SIZE, 0, 0);
    bool oom_spent = false;
    s64 oom = hwc_faulted(HW_FAULT_OOM, nr, PAGE_SIZE, rwm, 0, &oom_spent);
    s64 kept = hwc_call(nr, PAGE_SIZE, rwm, 0);
    s64 legs[] = { held, empty, over, no_rights, oom, kept };
    for (u32 i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) hwc_close(legs[i]);

    TEST_ASSERT(held >= 0, "control: a page commits");
    TEST_EXPECT_EQ(empty, -(s64)T_E_INVAL, "size 0: EINVAL");
    TEST_EXPECT_EQ(over, -(s64)T_E_INVAL, "a size past the envelope: EINVAL");
    TEST_EXPECT_EQ(no_rights, -(s64)T_E_INVAL, "no rights: EINVAL");
    TEST_ASSERT(oom_spent, "the armed allocation fault met this create");
    TEST_EXPECT_EQ(oom, -(s64)T_E_NOMEM, "pages that fail to allocate: ENOMEM");
    TEST_ASSERT(kept >= 0, "control: the same size and rights commit");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live, "every leg freed its buffer");
}

void test_handle_hw_dma_create_answers_each_cause(void) {
    hwc_dma_answers_each_cause(SYS_DMA_CREATE, KOBJ_DMA_MAX_SIZE);
}

void test_handle_hw_dma_create_weave_answers_each_cause(void) {
    hwc_dma_answers_each_cause(SYS_DMA_CREATE_WEAVE, KOBJ_DMA_WEAVE_MAX_SIZE);
}

void test_handle_hw_dma_create_gpu_bo_answers_each_cause(void) {
    hwc_dma_answers_each_cause(SYS_DMA_CREATE_GPU_BO, KOBJ_DMA_GPU_BO_MAX_SIZE);
}

// A virtio device id no function carries.
#define HWC_ABSENT_DEVICE_ID  0xFFFEu

void test_handle_hw_pci_claim_answers_each_cause(void) {
    u8 rb, rd, rf;
    if (!test_requires(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0, &rb, &rd, &rf) == 0,
                       "thylacine.virtio-pci-rng", 0, true,
                       "no PCI function carries its DeviceID"))
        return;
    u64 live = kobj_pci_live_count();
    u64 bars = kobj_mmio_live_count();
    const u64 rng = VIRTIO_DEVICE_ID_RNG;

    s64 held = hwc_call(SYS_PCI_CLAIM, rng, 0, 0);
    bool transport = false;
    struct Handle hh;
    if (held >= 0 && handle_get(kproc(), (hidx_t)held, &hh) == 0) {
        transport = hh.kind == KOBJ_PCI && ((struct KObj_PCI *)hh.obj)->common_cfg != NULL;
        handle_put(&hh);
    }
    s64 claimed = hwc_call(SYS_PCI_CLAIM, rng, 0, 0);
    hwc_close(held);
    s64 wide = hwc_call(SYS_PCI_CLAIM, 0x10000u, 0, 0);
    s64 absent = hwc_call(SYS_PCI_CLAIM, HWC_ABSENT_DEVICE_ID, 0, 0);
    s64 past_nth = hwc_call(SYS_PCI_CLAIM, rng | ((u64)VIRTIO_PCI_MAX_DEVS << 32), 0, 0);
    bool table_spent = false, oom_spent = false, reset_spent = false;
    s64 table = hwc_faulted(HW_FAULT_PCI_TABLE, SYS_PCI_CLAIM, rng, 0, 0, &table_spent);
    s64 oom = hwc_faulted(HW_FAULT_OOM, SYS_PCI_CLAIM, rng, 0, 0, &oom_spent);
    s64 reset = hwc_faulted(HW_FAULT_PCI_RESET, SYS_PCI_CLAIM, rng, 0, 0, &reset_spent);
    s64 kept = hwc_call(SYS_PCI_CLAIM, rng, 0, 0);
    s64 legs[] = { claimed, wide, absent, past_nth, table, oom, reset, kept };
    for (u32 i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) hwc_close(legs[i]);

    TEST_ASSERT(held >= 0, "control: the rng function commits");
    TEST_ASSERT(transport, "premise: the rng function has a transport to reset");
    TEST_EXPECT_EQ(claimed, -(s64)T_E_BUSY, "a claimed function: EBUSY");
    TEST_EXPECT_EQ(wide, -(s64)T_E_INVAL, "a device id past 16 bits: EINVAL");
    TEST_EXPECT_EQ(absent, -(s64)T_E_NODEV, "a device id no function carries: ENODEV");
    TEST_EXPECT_EQ(past_nth, -(s64)T_E_NODEV, "an nth past every function: ENODEV");
    TEST_ASSERT(table_spent, "the armed table fault met this claim");
    TEST_EXPECT_EQ(table, -(s64)T_E_NOSPC, "a full claim table: ENOSPC");
    TEST_ASSERT(oom_spent, "the armed allocation fault met this claim");
    TEST_EXPECT_EQ(oom, -(s64)T_E_NOMEM, "an allocation that fails: ENOMEM");
    TEST_ASSERT(reset_spent, "the armed reset fault met this claim");
    TEST_EXPECT_EQ(reset, -(s64)T_E_IO, "a transport that does not reset: EIO");
    TEST_ASSERT(kept >= 0, "control: the same function commits after every refusal");
    TEST_EXPECT_EQ(kobj_pci_live_count(), live, "every leg released its function");
    TEST_EXPECT_EQ(kobj_mmio_live_count(), bars, "and every BAR claim");
}

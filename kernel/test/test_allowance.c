// Hardware allowance tests (ARCH section 28 I-34; specs/allowance.tla;
// docs/MENAGERIE.md section 4). Covers the CreateBegin gate
// (allowance_permits: MMIO containment / IRQ membership / DMA cap / PCI bdf
// membership / broad / revoked), the CreateCommit re-check
// (allowance_handle_alloc), Confer (over-cap reject), Revoke, the rfork
// clone-inherit, and the free.
//
// The headline runtime regression for the spec's BUGGY_COMMIT_NO_RECHECK
// counterexample (the revoke-vs-create SMP race) is
// allowance.handle_alloc_revoked_aborts -- the in-flight create's commit
// aborts because the allowance was revoked between the gate check and the
// install. Maps to specs/allowance.tla::HandlesWithinAllowance. (Kind-agnostic:
// the same re-check guards a KObj_PCI commit, the build-arc step-6 PCI axis.)

#include "test.h"

#include "../../arch/arm64/exception.h"

#include <thylacine/allowance.h>
#include <thylacine/dma_handle.h>   // kobj_dma_live_count
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/irqfwd.h>       // kobj_irq_live_count
#include <thylacine/memaccount.h>
#include <thylacine/mmio_handle.h>  // kobj_mmio_live_count
#include <thylacine/page.h>
#include <thylacine/pci_handle.h>   // kobj_pci_resolve_bdf (the PCI gate leg)
#include <thylacine/pci_irq.h>      // PCI_IRQ_INTX (the commit-race leg)
#include <thylacine/notes.h>
#include <thylacine/proc.h>
#include <thylacine/types.h>
#include <thylacine/virtio.h>       // VIRTIO_DEVICE_ID_RNG
#include <thylacine/syscall.h>
#include <thylacine/thread.h>

#include "../../mm/slub.h"

// Mirror the test_handle.c proc make/drop: proc_alloc gives a fresh Proc with
// an empty handle table + a NULL (broad) allowance; test_proc_drop ZOMBIEs +
// proc_free's it (which allowance_free's any conferred allowance).
static struct Proc *amk(void) { return proc_alloc(); }
static void adrop(struct Proc *p) { if (!p) return; p->state = PROC_STATE_ZOMBIE; proc_free(p); }

void test_allowance_null_is_broad(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_ASSERT(p->allowance == NULL, "fresh Proc is broad (allowance NULL)");
    // Broad -> permits any MMIO/IRQ/DMA/PCI (the as-built v1.0 path).
    TEST_ASSERT(allowance_permits(p, HW_RES_MMIO, 0x0a000000, 0x1000), "broad MMIO");
    TEST_ASSERT(allowance_permits(p, HW_RES_IRQ, 48, 0), "broad IRQ");
    TEST_ASSERT(allowance_permits(p, HW_RES_DMA, 0x100000, 0), "broad DMA");
    TEST_ASSERT(allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(0, 5, 0), 0), "broad PCI");
    adrop(p);
}

void test_allowance_mmio_containment(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    struct hw_window w[1] = { { .base = 0x1000, .size = 0x1000 } };  // [0x1000, 0x2000)
    TEST_ASSERT(proc_confer_allowance(p, w, 1, NULL, 0, 0, NULL, 0) == 0, "confer mmio");
    // Within -> permit.
    TEST_ASSERT(allowance_permits(p, HW_RES_MMIO, 0x1000, 0x1000), "exact window");
    TEST_ASSERT(allowance_permits(p, HW_RES_MMIO, 0x1400, 0x400), "sub-window");
    // Partial / outside -> deny.
    TEST_ASSERT(!allowance_permits(p, HW_RES_MMIO, 0x1800, 0x1000), "straddles top edge");
    TEST_ASSERT(!allowance_permits(p, HW_RES_MMIO, 0x3000, 0x100), "fully outside");
    TEST_ASSERT(!allowance_permits(p, HW_RES_MMIO, 0x1000, 0), "zero size denied");
    // Overflow guard: base + size wraps -> deny (never a spurious permit).
    TEST_ASSERT(!allowance_permits(p, HW_RES_MMIO, ~(u64)0 - 0x10, 0x100), "base+size overflow");
    // A narrowed allowance does NOT permit a kind it never conferred.
    TEST_ASSERT(!allowance_permits(p, HW_RES_IRQ, 48, 0), "no irq conferred");
    TEST_ASSERT(!allowance_permits(p, HW_RES_DMA, 0x1000, 0), "no dma conferred");
    TEST_ASSERT(!allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(0, 5, 0), 0), "no pci conferred");
    adrop(p);
}

void test_allowance_irq_membership(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u32 irq[2] = { 40, 50 };
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, irq, 2, 0, NULL, 0) == 0, "confer irq");
    TEST_ASSERT(allowance_permits(p, HW_RES_IRQ, 40, 0), "irq 40 conferred");
    TEST_ASSERT(allowance_permits(p, HW_RES_IRQ, 50, 0), "irq 50 conferred");
    TEST_ASSERT(!allowance_permits(p, HW_RES_IRQ, 41, 0), "irq 41 not conferred");
    TEST_ASSERT(!allowance_permits(p, HW_RES_MMIO, 0x1000, 0x1000), "no mmio conferred");
    adrop(p);
}

void test_allowance_dma_cap(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, NULL, 0, 0x1000, NULL, 0) == 0, "confer dma cap");
    TEST_ASSERT(allowance_permits(p, HW_RES_DMA, 0x1000, 0), "dma at cap");
    TEST_ASSERT(allowance_permits(p, HW_RES_DMA, 0x800, 0), "dma under cap");
    TEST_ASSERT(!allowance_permits(p, HW_RES_DMA, 0x1001, 0), "dma over cap");
    TEST_ASSERT(!allowance_permits(p, HW_RES_DMA, 0, 0), "dma zero denied");
    adrop(p);

    // dma_max == 0 -> NO dma permitted.
    struct Proc *q = amk();
    TEST_ASSERT(q != NULL, "proc_alloc q");
    TEST_ASSERT(proc_confer_allowance(q, NULL, 0, NULL, 0, 0, NULL, 0) == 0, "confer no-dma");
    TEST_ASSERT(!allowance_permits(q, HW_RES_DMA, 0x100, 0), "dma denied when cap 0");
    adrop(q);
}

void test_allowance_revoked_permits_nothing(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    struct hw_window w[1] = { { .base = 0x1000, .size = 0x1000 } };
    u32 irq[1] = { 40 };
    u32 pci[1] = { PCI_BDF_PACK(0, 5, 0) };
    TEST_ASSERT(proc_confer_allowance(p, w, 1, irq, 1, 0x1000, pci, 1) == 0, "confer");
    TEST_ASSERT(allowance_permits(p, HW_RES_MMIO, 0x1000, 0x1000), "permits pre-revoke");
    proc_revoke_allowance(p);
    // The spec's Revoke: allowance[d] = {} -> permits nothing.
    TEST_ASSERT(!allowance_permits(p, HW_RES_MMIO, 0x1000, 0x1000), "mmio denied post-revoke");
    TEST_ASSERT(!allowance_permits(p, HW_RES_IRQ, 40, 0), "irq denied post-revoke");
    TEST_ASSERT(!allowance_permits(p, HW_RES_DMA, 0x100, 0), "dma denied post-revoke");
    TEST_ASSERT(!allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(0, 5, 0), 0), "pci denied post-revoke");
    adrop(p);
}

void test_allowance_confer_rejects_overcap(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    // count > cap is checked before the NULL-pointer guard, so NULL is fine.
    TEST_ASSERT(proc_confer_allowance(p, NULL, ALLOWANCE_MMIO_MAX + 1, NULL, 0, 0, NULL, 0) == -1,
        "mmio_count over cap rejected");
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, NULL, ALLOWANCE_IRQ_MAX + 1, 0, NULL, 0) == -1,
        "irq_count over cap rejected");
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, NULL, 0, 0, NULL, ALLOWANCE_PCI_MAX + 1) == -1,
        "pci_count over cap rejected");
    // A positive count with a NULL pointer is rejected.
    TEST_ASSERT(proc_confer_allowance(p, NULL, 1, NULL, 0, 0, NULL, 0) == -1, "mmio NULL+count rejected");
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, NULL, 0, 0, NULL, 1) == -1, "pci NULL+count rejected");
    TEST_ASSERT(p->allowance == NULL, "no allowance installed on any reject");
    adrop(p);
}

void test_allowance_handle_alloc_broad(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    // Broad (NULL allowance) -> allowance_handle_alloc behaves like handle_alloc.
    hidx_t h = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(h >= 0, "broad install succeeds");
    adrop(p);
}

void test_allowance_handle_alloc_revoked_aborts(void) {
    // THE revoke-vs-create race regression (specs/allowance.tla
    // BUGGY_COMMIT_NO_RECHECK). The CreateCommit re-check aborts an in-flight
    // create when the allowance was revoked between the gate check and the
    // install -- otherwise a handle slips through a being-revoked allowance.
    // Kind-agnostic: the same re-check guards the step-6 KObj_PCI commit.
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u32 irq[1] = { 40 };
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, irq, 1, 0, NULL, 0) == 0, "confer");
    // Non-revoked narrowed allowance -> install succeeds (CreateCommit passes).
    hidx_t h = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(h >= 0, "narrowed non-revoked install succeeds");
    // Revoke, then attempt a commit -> aborts with EACCES. The buggy variant
    // (no re-check) would install here and violate HandlesWithinAllowance.
    proc_revoke_allowance(p);
    hidx_t h2 = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_EXPECT_EQ(h2, -T_E_ACCES, "revoked commit aborts (EACCES) -- the race regression");
    adrop(p);
}

// A narrowed allowance's commit on a full table answers the table's EMFILE,
// never the revoke's EACCES, and a revoked one on the same full table answers
// EACCES: the two failures stay apart.
void test_allowance_handle_alloc_full_is_not_revoked(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    u32 irq[1] = { 40 };
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, irq, 1, 0, NULL, 0) == 0, "confer");
    int filled = 0;
    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) filled++;
    hidx_t full = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    proc_revoke_allowance(p);
    hidx_t revoked = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    for (int i = 0; i < HANDLE_TEST_LIMIT; i++) (void)handle_close(p, (hidx_t)i);
    adrop(p);
    TEST_EXPECT_EQ(filled, HANDLE_TEST_LIMIT, "the fill took every slot");
    TEST_EXPECT_EQ(full, -T_E_MFILE, "a full table under a live allowance answers EMFILE");
    TEST_EXPECT_EQ(revoked, -T_E_ACCES, "a revoked allowance answers EACCES, full table or not");
}

void test_allowance_clone_inherit(void) {
    // Broad parent -> child stays NULL (broad).
    struct Proc *bp = amk(); struct Proc *bc = amk();
    TEST_ASSERT(bp && bc, "proc_alloc broad pair");
    TEST_ASSERT(bp->allowance == NULL, "broad parent");
    TEST_ASSERT(allowance_clone_into(bc, bp) == 0, "clone broad");
    TEST_ASSERT(bc->allowance == NULL, "broad parent -> child NULL");
    adrop(bc); adrop(bp);

    // Narrowed parent -> child gets an equally-narrow OWN copy.
    struct Proc *np = amk(); struct Proc *nc = amk();
    TEST_ASSERT(np && nc, "proc_alloc narrowed pair");
    struct hw_window w[1] = { { .base = 0x2000, .size = 0x1000 } };
    u32 irq[1] = { 42 };
    u32 pci[1] = { PCI_BDF_PACK(0, 6, 0) };
    TEST_ASSERT(proc_confer_allowance(np, w, 1, irq, 1, 0x800, pci, 1) == 0, "confer parent");
    TEST_ASSERT(allowance_clone_into(nc, np) == 0, "clone narrowed");
    TEST_ASSERT(nc->allowance != NULL, "child narrowed");
    TEST_ASSERT(nc->allowance != np->allowance, "child has its OWN allowance (deep copy)");
    TEST_ASSERT(allowance_permits(nc, HW_RES_MMIO, 0x2000, 0x1000), "child inherits mmio");
    TEST_ASSERT(allowance_permits(nc, HW_RES_IRQ, 42, 0), "child inherits irq");
    TEST_ASSERT(allowance_permits(nc, HW_RES_DMA, 0x800, 0), "child inherits dma cap");
    TEST_ASSERT(allowance_permits(nc, HW_RES_PCI, PCI_BDF_PACK(0, 6, 0), 0), "child inherits pci bdf");
    TEST_ASSERT(!allowance_permits(nc, HW_RES_MMIO, 0x4000, 0x1000), "child not broader");
    TEST_ASSERT(!allowance_permits(nc, HW_RES_PCI, PCI_BDF_PACK(0, 7, 0), 0), "child no other pci");
    adrop(nc); adrop(np);

    // Revoked parent -> child born revoked (permits nothing).
    struct Proc *rp = amk(); struct Proc *rc = amk();
    TEST_ASSERT(rp && rc, "proc_alloc revoked pair");
    TEST_ASSERT(proc_confer_allowance(rp, w, 1, irq, 1, 0x800, NULL, 0) == 0, "confer revoked parent");
    proc_revoke_allowance(rp);
    TEST_ASSERT(allowance_clone_into(rc, rp) == 0, "clone revoked");
    TEST_ASSERT(rc->allowance != NULL, "revoked child has an allowance struct");
    TEST_ASSERT(!allowance_permits(rc, HW_RES_MMIO, 0x2000, 0x1000),
        "child born revoked permits nothing");
    adrop(rc); adrop(rp);
}

void test_allowance_free_null_tolerant(void) {
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_ASSERT(p->allowance == NULL, "broad");
    allowance_free(p);   // NULL allowance -> no-op, no crash
    TEST_ASSERT(p->allowance == NULL, "still NULL");
    // confer then free -> NULLs it.
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, NULL, 0, 0x1000, NULL, 0) == 0, "confer");
    TEST_ASSERT(p->allowance != NULL, "conferred");
    allowance_free(p);
    TEST_ASSERT(p->allowance == NULL, "freed -> NULL");
    adrop(p);
}

void test_allowance_pci_membership(void) {
    // Build-arc step 6 (#159): the per-(bus,dev,fn) PCI axis replaces the v1.0
    // fail-closed reject. A NARROWED driver may SYS_PCI_CLAIM a (bus,dev,fn) IN
    // its allowance and is denied one OUTSIDE it ("a PCI device's allowance IS
    // its claimed BARs", MENAGERIE.md section 4). This tests the gate PREDICATE
    // (allowance_permits HW_RES_PCI) the SYS_PCI_CLAIM handler checks, + the
    // resolve leg (kobj_pci_resolve_bdf) it feeds.
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u32 bdf = PCI_BDF_PACK(0, 5, 0);
    u32 pci[1] = { bdf };
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, NULL, 0, 0, pci, 1) == 0, "confer pci bdf");
    TEST_ASSERT(allowance_permits(p, HW_RES_PCI, bdf, 0), "permits the conferred bdf");
    TEST_ASSERT(!allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(0, 6, 0), 0), "denies a different bdf");
    TEST_ASSERT(!allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(1, 5, 0), 0), "bus distinguishes");
    TEST_ASSERT(!allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(0, 5, 1), 0), "fn distinguishes");
    TEST_ASSERT(!allowance_permits(p, HW_RES_MMIO, 0x1000, 0x1000), "no mmio conferred");
    // A revoked narrowed allowance permits no PCI claim.
    proc_revoke_allowance(p);
    TEST_ASSERT(!allowance_permits(p, HW_RES_PCI, bdf, 0), "revoked permits no pci");
    adrop(p);

    // The pack is injective over (u8,u8,u8): no two distinct triples collide.
    TEST_ASSERT(PCI_BDF_PACK(0, 5, 0) != PCI_BDF_PACK(0, 0, 5), "dev<<8 != fn distinct");
    TEST_ASSERT(PCI_BDF_PACK(1, 0, 0) != PCI_BDF_PACK(0, 1, 0), "bus<<16 != dev<<8 distinct");
    TEST_ASSERT(PCI_BDF_PACK(0xFF, 0x1F, 0x07) == ((0xFFu << 16) | (0x1Fu << 8) | 0x07u),
        "full-range pack matches the bit layout");

    // The resolve leg, on the live rng-pci (test_requires). Confer the rng's
    // OWN bdf -> permits; confer a fabricated bdf -> denies the rng's. The
    // SYS_PCI_CLAIM handler resolves the same bdf (kobj_pci_resolve_bdf == the
    // first match kobj_pci_claim picks).
    u8 rb, rd, rf;
    if (!test_requires(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0, &rb, &rd, &rf) == 0,
                       "thylacine.virtio-pci-rng", 0, true,
                       "no PCI function carries its DeviceID"))
        return;
    u32 rng_bdf = PCI_BDF_PACK(rb, rd, rf);
    struct Proc *q = amk();
    TEST_ASSERT(q != NULL, "proc_alloc q");
    u32 qpci[1] = { rng_bdf };
    TEST_ASSERT(proc_confer_allowance(q, NULL, 0, NULL, 0, 0, qpci, 1) == 0, "confer rng bdf");
    TEST_ASSERT(allowance_permits(q, HW_RES_PCI, rng_bdf, 0),
        "narrowed-to-rng permits the rng claim (SYS_PCI_CLAIM would pass)");
    adrop(q);

    // A driver narrowed to a DIFFERENT function is denied the rng claim --
    // the bypass the v1.0 fail-closed reject crudely covered, now precise.
    struct Proc *r = amk();
    TEST_ASSERT(r != NULL, "proc_alloc r");
    u32 other = PCI_BDF_PACK((u8)(rb + 1), rd, rf);   // a neighbouring bus
    u32 rpci[1] = { other };
    TEST_ASSERT(proc_confer_allowance(r, NULL, 0, NULL, 0, 0, rpci, 1) == 0, "confer other bdf");
    TEST_ASSERT(!allowance_permits(r, HW_RES_PCI, rng_bdf, 0),
        "narrowed-to-other denied the rng claim (SYS_PCI_CLAIM would reject)");
    adrop(r);
}

void test_allowance_pci_claim_handler_gate(void) {
    // 6a audit F2: drive the LIVE sys_pci_claim_handler end-to-end for a NARROWED
    // Proc -- the wiring (resolve -> allowance_permits(HW_RES_PCI) -> claim/deny)
    // the pci_membership unit test (predicate + resolve in isolation) leaves
    // uncovered. A refactor that dropped the gate call at syscall.c would pass
    // the predicate test but FAIL here. Needs the live rng-pci (test_requires).
    // Drives it on kproc (CAP_ALL, so the CAP_HW_CREATE gate passes),
    // temporarily narrowed + restored to broad before return (the
    // narrowed_proc_cannot_spawn discipline; single-threaded test window).
    u8 rb, rd, rf;
    if (!test_requires(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0, &rb, &rd, &rf) == 0,
                       "thylacine.virtio-pci-rng", 0, true,
                       "no PCI function carries its DeviceID"))
        return;

    struct Proc *me = kproc();
    TEST_ASSERT(me != NULL && me->allowance == NULL, "kproc broad");
    u64 before = kobj_pci_live_count();

    // DENIED: narrow kproc to a DIFFERENT function of the same device (fn^1,
    // guaranteed distinct + no u8 overflow) -> the handler rejects at the gate
    // BEFORE claiming; no claim leaks (the cross-function leak the axis forbids).
    u32 other[1] = { PCI_BDF_PACK(rb, rd, (u8)(rf ^ 1)) };
    TEST_ASSERT(proc_confer_allowance(me, NULL, 0, NULL, 0, 0, other, 1) == 0, "narrow to other fn");
    TEST_ASSERT(sys_pci_claim_handler(VIRTIO_DEVICE_ID_RNG, 0) == -(s64)T_E_ACCES,
        "narrowed-to-other DENIED (EACCES) at the SYS_PCI_CLAIM gate");
    TEST_ASSERT(kobj_pci_live_count() == before, "no claim leaked through the denied gate");
    proc_revoke_allowance(me);
    allowance_free(me);

    // ALLOWED: narrow kproc to the rng's OWN bdf -> the handler claims; the live
    // count rises by one, then drops back when the handle is closed.
    u32 own[1] = { PCI_BDF_PACK(rb, rd, rf) };
    TEST_ASSERT(proc_confer_allowance(me, NULL, 0, NULL, 0, 0, own, 1) == 0, "narrow to rng bdf");
    s64 h = sys_pci_claim_handler(VIRTIO_DEVICE_ID_RNG, 0);
    TEST_ASSERT(h >= 0, "narrowed-to-rng ALLOWED at the SYS_PCI_CLAIM gate");
    TEST_ASSERT(kobj_pci_live_count() == before + 1, "the permitted claim landed");
    handle_close(me, (hidx_t)h);
    TEST_ASSERT(kobj_pci_live_count() == before, "claim released on handle close");

    // Restore kproc to broad for the live system + subsequent tests.
    proc_revoke_allowance(me);
    allowance_free(me);
    TEST_ASSERT(me->allowance == NULL, "kproc restored broad");
}

static s64 hw_create_call(u64 nr, u64 a0, u64 a1, u64 a2) {
    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[0] = a0;
    ctx.regs[1] = a1;
    ctx.regs[2] = a2;
    ctx.regs[8] = nr;
    TEST_SYSCALL_DISPATCH(&ctx);
    return (s64)ctx.regs[0];
}

static s64 pci_irq_create_call(u64 handle, u64 mode) {
    return hw_create_call(SYS_PCI_IRQ_CREATE, handle, mode, 0);
}

static s64 g_pci_irq_no_cap_rc;

static void pci_irq_no_cap_thunk(void *arg) {
    (void)arg;
    g_pci_irq_no_cap_rc = pci_irq_create_call(HANDLE_TEST_LIMIT - 1u, 0);
    exits("ok");
}

// -T_E_PERM is -1, which reads as the flat sentinel: EIO through Pouch and Error::Io in
// libthyla-rs. Mode 0 is refused past both gates, so each refusal here is one variable away
// from reaching it.
void test_allowance_pci_irq_create_refuses_by_name(void) {
    u8 rb, rd, rf;
    if (!test_requires(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0, &rb, &rd, &rf) == 0,
                       "thylacine.virtio-pci-rng", 0, true,
                       "no PCI function carries its DeviceID"))
        return;

    struct Proc *me = kproc();
    TEST_ASSERT(me != NULL && me->allowance == NULL, "kproc broad");
    s64 h = sys_pci_claim_handler(VIRTIO_DEVICE_ID_RNG, 0);
    TEST_ASSERT(h >= 0, "the rng's function");

    s64 past_gates = pci_irq_create_call((u64)h, 0);
    s64 no_handle = pci_irq_create_call(HANDLE_TEST_LIMIT - 1u, 0);

    u32 other[1] = { PCI_BDF_PACK(rb, rd, (u8)(rf ^ 1)) };
    TEST_ASSERT(proc_confer_allowance(me, NULL, 0, NULL, 0, 0, other, 1) == 0, "narrow to other fn");
    s64 narrowed = pci_irq_create_call((u64)h, 0);
    handle_close(me, (hidx_t)h);
    proc_revoke_allowance(me);
    allowance_free(me);
    TEST_ASSERT(me->allowance == NULL, "kproc restored broad");

    g_pci_irq_no_cap_rc = 0;
    int pid = rfork(RFPROC, pci_irq_no_cap_thunk, NULL);
    TEST_ASSERT(pid > 0, "a child with no capabilities");
    int status = -42;
    TEST_EXPECT_EQ(wait_pid(&status), pid, "reaped");

    TEST_EXPECT_EQ(past_gates, -(s64)T_E_INVAL, "both gates passed, mode 0 is what refuses");
    TEST_EXPECT_EQ(no_handle, -(s64)T_E_BADF, "the capability passed, the handle is what refuses");
    TEST_EXPECT_EQ(narrowed, -(s64)T_E_ACCES, "outside the allowance: EACCES");
    TEST_EXPECT_EQ(g_pci_irq_no_cap_rc, -(s64)T_E_ACCES, "no capability: EACCES");
}

// A revoke that wins the race between the gate and the handle's commit answers as
// the gate does for the same revoked allowance, EACCES. One variable away, the
// same create with the allowance whole commits.
void test_allowance_pci_irq_create_revoke_at_commit_is_eacces(void) {
    u8 rb, rd, rf;
    if (!test_requires(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0, &rb, &rd, &rf) == 0,
                       "thylacine.virtio-pci-rng", 0, true,
                       "no PCI function carries its DeviceID"))
        return;

    struct Proc *me = kproc();
    TEST_ASSERT(me != NULL && me->allowance == NULL, "kproc broad");
    s64 h = sys_pci_claim_handler(VIRTIO_DEVICE_ID_RNG, 0);
    TEST_ASSERT(h >= 0, "the rng's function");

    u32 own[1] = { PCI_BDF_PACK(rb, rd, rf) };
    int narrowed = proc_confer_allowance(me, NULL, 0, NULL, 0, 0, own, 1);
    struct Proc *was = allowance_revoke_at_commit_for_test(me);
    s64 raced = -1;
    if (narrowed == 0) raced = pci_irq_create_call((u64)h, PCI_IRQ_INTX);
    struct Proc *left = allowance_revoke_at_commit_for_test(was);
    if (raced >= 0) handle_close(me, (hidx_t)raced);
    proc_revoke_allowance(me);
    allowance_free(me);

    int renarrowed = proc_confer_allowance(me, NULL, 0, NULL, 0, 0, own, 1);
    s64 kept = -1;
    if (renarrowed == 0) kept = pci_irq_create_call((u64)h, PCI_IRQ_INTX);
    if (kept >= 0) handle_close(me, (hidx_t)kept);
    handle_close(me, (hidx_t)h);
    proc_revoke_allowance(me);
    allowance_free(me);

    TEST_ASSERT(me->allowance == NULL, "kproc restored broad");
    TEST_EXPECT_EQ(narrowed, 0, "premise: narrowed to the rng's own function");
    TEST_ASSERT(was == NULL, "premise: no revoke was armed before");
    TEST_ASSERT(left == NULL, "the armed revoke met the commit");
    TEST_EXPECT_EQ(raced, -(s64)T_E_ACCES, "a revoke that won the race answers EACCES");
    TEST_EXPECT_EQ(renarrowed, 0, "control: narrowed again");
    TEST_ASSERT(kept >= 0, "control: the same create commits with the allowance whole");
}

// The hardware creates refuse authority three ways -- no capability, a request
// outside a narrowed allowance, a revoke that wins the race to the commit -- and
// each answers EACCES. Each leg is one variable away from a create that
// commits: the same call from kproc, holding the capability, under a broad
// allowance; and the same narrowed call with no revoke armed.

// A narrowed allowance, as proc_confer_allowance takes it.
struct hw_grant {
    const struct hw_window *mmio; u32 mmio_count;
    const u32 *irq; u32 irq_count;
    u64 dma_max;
    const u32 *pci; u32 pci_count;
};

struct hw_refusals {
    bool was_broad, child_ran, restored;
    int narrowed_out, narrowed_in, renarrowed;
    struct Proc *armed_before, *armed_after;
    s64 broad, no_cap, outside, raced, kept;
};

struct hw_no_cap_call { u64 nr, a0, a1, a2; s64 rc; };

static void hw_no_cap_thunk(void *arg) {
    struct hw_no_cap_call *c = arg;
    c->rc = hw_create_call(c->nr, c->a0, c->a1, c->a2);
    exits("ok");
}

static int hw_narrow(struct Proc *me, const struct hw_grant *g) {
    return proc_confer_allowance(me, g->mmio, g->mmio_count, g->irq, g->irq_count,
                                 g->dma_max, g->pci, g->pci_count);
}

static void hw_broaden(struct Proc *me) {
    proc_revoke_allowance(me);
    allowance_free(me);
}

// A leg's handle is closed before the next leg, which then finds the resource
// unclaimed.
static void hw_close(struct Proc *me, s64 h) {
    if (h >= 0) handle_close(me, (hidx_t)h);
}

// Every leg, on kproc (narrowed and restored to broad between legs, the
// pci_claim_handler_gate discipline) and on a child rforked with no
// capabilities. `out` leaves the request outside; `in` admits it.
static struct hw_refusals hw_refusals_of(u64 nr, u64 a0, u64 a1, u64 a2,
                                         const struct hw_grant *out,
                                         const struct hw_grant *in) {
    struct hw_refusals r = { .narrowed_out = -1, .narrowed_in = -1, .renarrowed = -1,
                             .broad = -1, .no_cap = -1, .outside = -1, .raced = -1,
                             .kept = -1 };
    struct Proc *me = kproc();
    r.was_broad = me->allowance == NULL;

    r.broad = hw_create_call(nr, a0, a1, a2);
    hw_close(me, r.broad);

    struct hw_no_cap_call c = { nr, a0, a1, a2, -1 };
    int pid = rfork(RFPROC, hw_no_cap_thunk, &c);
    int status = -42;
    r.child_ran = pid > 0 && wait_pid(&status) == pid;
    r.no_cap = c.rc;

    r.narrowed_out = hw_narrow(me, out);
    if (r.narrowed_out == 0) r.outside = hw_create_call(nr, a0, a1, a2);
    hw_close(me, r.outside);
    hw_broaden(me);

    r.narrowed_in = hw_narrow(me, in);
    r.armed_before = allowance_revoke_at_commit_for_test(me);
    if (r.narrowed_in == 0) r.raced = hw_create_call(nr, a0, a1, a2);
    r.armed_after = allowance_revoke_at_commit_for_test(r.armed_before);
    hw_close(me, r.raced);
    hw_broaden(me);

    r.renarrowed = hw_narrow(me, in);
    if (r.renarrowed == 0) r.kept = hw_create_call(nr, a0, a1, a2);
    hw_close(me, r.kept);
    hw_broaden(me);

    r.restored = me->allowance == NULL;
    return r;
}

static void hw_refusals_expect(const struct hw_refusals *r) {
    TEST_ASSERT(r->was_broad, "premise: kproc broad");
    TEST_ASSERT(r->restored, "kproc restored broad");
    TEST_ASSERT(r->broad >= 0, "control: with the capability and a broad allowance it commits");
    TEST_ASSERT(r->child_ran, "premise: a child with no capabilities ran and was reaped");
    TEST_EXPECT_EQ(r->no_cap, -(s64)T_E_ACCES, "no capability: EACCES");
    TEST_EXPECT_EQ(r->narrowed_out, 0, "premise: narrowed to leave the request outside");
    TEST_EXPECT_EQ(r->outside, -(s64)T_E_ACCES, "outside the allowance: EACCES");
    TEST_EXPECT_EQ(r->narrowed_in, 0, "premise: narrowed to admit the request");
    TEST_ASSERT(r->armed_before == NULL, "premise: no revoke was armed before");
    TEST_ASSERT(r->armed_after == NULL, "the armed revoke met the commit");
    TEST_EXPECT_EQ(r->raced, -(s64)T_E_ACCES, "a revoke that won the race to the commit: EACCES");
    TEST_EXPECT_EQ(r->renarrowed, 0, "control: narrowed again");
    TEST_ASSERT(r->kept >= 0, "control: the same narrowed create commits with no revoke armed");
}

// A page of the synthetic 60 GiB range test_mmio_handle claims, past its pages.
#define HW_TEST_MMIO_PA 0xF00040000ull

void test_allowance_mmio_create_refusals_are_eacces(void) {
    u64 live = kobj_mmio_live_count();
    struct hw_window miss[1] = { { .base = HW_TEST_MMIO_PA + 0x10000ull, .size = PAGE_SIZE } };
    struct hw_window hit[1]  = { { .base = HW_TEST_MMIO_PA, .size = PAGE_SIZE } };
    struct hw_grant out = { .mmio = miss, .mmio_count = 1 };
    struct hw_grant in  = { .mmio = hit,  .mmio_count = 1 };
    struct hw_refusals r = hw_refusals_of(SYS_MMIO_CREATE, HW_TEST_MMIO_PA, PAGE_SIZE,
                                          RIGHT_READ | RIGHT_WRITE, &out, &in);
    hw_refusals_expect(&r);
    TEST_EXPECT_EQ(kobj_mmio_live_count(), live, "every leg released its range");
}

// A range that is none is the argument's fault, not the allowance's: a narrowed
// caller hears what a broad one does. The control is a real range outside the
// allowance, which the same narrowed caller is refused with EACCES.
void test_allowance_mmio_create_empty_range_is_einval(void) {
    struct Proc *me = kproc();
    u64 rw = RIGHT_READ | RIGHT_WRITE;
    u64 top = ~0ull - PAGE_SIZE + 1u;
    struct hw_window own[1] = { { .base = HW_TEST_MMIO_PA, .size = PAGE_SIZE } };
    struct hw_grant g = { .mmio = own, .mmio_count = 1 };
    bool was_broad = me->allowance == NULL;
    s64 broad_empty = hw_create_call(SYS_MMIO_CREATE, HW_TEST_MMIO_PA, 0, rw);
    s64 broad_wrap  = hw_create_call(SYS_MMIO_CREATE, top, 2u * PAGE_SIZE, rw);
    hw_close(me, broad_empty);
    hw_close(me, broad_wrap);
    s64 empty = -1, wrap = -1, outside = -1;
    int narrowed = hw_narrow(me, &g);
    if (narrowed == 0) {
        empty   = hw_create_call(SYS_MMIO_CREATE, HW_TEST_MMIO_PA, 0, rw);
        wrap    = hw_create_call(SYS_MMIO_CREATE, top, 2u * PAGE_SIZE, rw);
        outside = hw_create_call(SYS_MMIO_CREATE, HW_TEST_MMIO_PA + 0x10000ull, PAGE_SIZE, rw);
    }
    hw_close(me, empty);
    hw_close(me, wrap);
    hw_close(me, outside);
    hw_broaden(me);
    TEST_ASSERT(was_broad && me->allowance == NULL, "kproc broad before and after");
    TEST_EXPECT_EQ(broad_empty, -(s64)T_E_INVAL, "broad, no bytes: EINVAL");
    TEST_EXPECT_EQ(broad_wrap, -(s64)T_E_INVAL, "broad, past the top: EINVAL");
    TEST_EXPECT_EQ(narrowed, 0, "premise: narrowed to one page");
    TEST_EXPECT_EQ(empty, -(s64)T_E_INVAL, "narrowed, no bytes: EINVAL");
    TEST_EXPECT_EQ(wrap, -(s64)T_E_INVAL, "narrowed, past the top: EINVAL");
    TEST_EXPECT_EQ(outside, -(s64)T_E_ACCES, "control: a real range outside: EACCES");
}

void test_allowance_irq_create_refusals_are_eacces(void) {
    u32 intid = test_irq_choose_spi();
    TEST_ASSERT(intid != 0xffffffffu, "topology needs a synthetic test SPI");
    u64 live = kobj_irq_live_count();
    u32 other[1] = { intid - 1u };
    u32 own[1]   = { intid };
    struct hw_grant out = { .irq = other, .irq_count = 1 };
    struct hw_grant in  = { .irq = own,   .irq_count = 1 };
    struct hw_refusals r = hw_refusals_of(SYS_IRQ_CREATE, intid, RIGHT_SIGNAL, 0, &out, &in);
    hw_refusals_expect(&r);
    TEST_EXPECT_EQ(kobj_irq_live_count(), live, "every leg released its INTID");
}

// The three DMA mints share the per-buffer dma_max axis: a two-page request is
// outside a one-page allowance and inside a two-page one.
static void hw_dma_refusals_are_eacces(u64 nr) {
    u64 live = kobj_dma_live_count();
    struct hw_grant out = { .dma_max = PAGE_SIZE };
    struct hw_grant in  = { .dma_max = 2u * PAGE_SIZE };
    struct hw_refusals r = hw_refusals_of(nr, 2u * PAGE_SIZE, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP,
                                          0, &out, &in);
    hw_refusals_expect(&r);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live, "every leg freed its buffer");
}

void test_allowance_dma_create_refusals_are_eacces(void) {
    hw_dma_refusals_are_eacces(SYS_DMA_CREATE);
}

void test_allowance_dma_create_weave_refusals_are_eacces(void) {
    hw_dma_refusals_are_eacces(SYS_DMA_CREATE_WEAVE);
}

void test_allowance_dma_create_gpu_bo_refusals_are_eacces(void) {
    hw_dma_refusals_are_eacces(SYS_DMA_CREATE_GPU_BO);
}

// A narrowed driver's buffer is paid for as anyone's is (SHARED-MEMORY-ACCOUNTING.md section
// 16). Its commit has more ways to fail, and none of them may keep the claim or the number.
static hidx_t narrow_commit(struct Proc *p, struct KObj_DMA **kd) {
    hidx_t h = allowance_handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, *kd);
    if (h >= 0) *kd = NULL;                             // the handle's now
    return h;
}
static hidx_t lowest_free(struct Proc *p) {
    hidx_t h = handle_reserve(p, 0);
    if (h >= 0) handle_unreserve(p, h);
    return h;
}
static const char *narrow_retention(struct Proc *p, const struct MemoryAccount *mine) {
    static const char *const step[] = { "retain_unit", "retain_member" };
    const struct hw_grant g = { .dma_max = 2u * PAGE_SIZE };
    const char *error = NULL;
    struct KObj_DMA *kd = kobj_dma_create(2u * PAGE_SIZE, NULL);
#define NR(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)
#define PAID account_used(mine, CLASS_RETAIN)
    NR(kd && hw_narrow(p, &g) == 0, "a buffer, and a driver narrowed to its size");
    for (unsigned i = 0; i < 2; i++) {
        struct test_retained now = test_retained_now();
        kmem_cache_test_refuse(step[i], 0);
        hidx_t no = narrow_commit(p, &kd);
        NR(kmem_cache_test_refused() && no == -T_E_NOMEM, "a handle whose claim is refused is not made");
        NR(PAID == 0u && test_retained_same(&now), "and leaves nothing");
        NR(lowest_free(p) == 0, "nor keeps its number");
    }
    struct test_retained now = test_retained_now();
    u32 slots = 0;
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    for (hidx_t h = 0; h < HANDLE_TEST_LIMIT; h++) slots += handle_reserve(p, h) == h;
    hidx_t full = narrow_commit(p, &kd);
    for (hidx_t h = 0; h < HANDLE_TEST_LIMIT; h++) handle_unreserve(p, h);
    handle_table_limit_for_test(p, 0);
    NR(slots == HANDLE_TEST_LIMIT && full == -T_E_MFILE, "a full table refuses it");
    NR(PAID == 0u && test_retained_same(&now), "before it is paid for");

    struct Proc *was  = allowance_revoke_at_commit_for_test(p);
    hidx_t late       = narrow_commit(p, &kd);
    struct Proc *left = allowance_revoke_at_commit_for_test(was);
    NR(!was && !left && late == -T_E_ACCES, "a revoke that wins the race to the commit refuses it");
    NR(PAID == 0u && test_retained_now().members == now.members, "and the claim goes back");
    NR(lowest_free(p) == 0, "with the number");

    hw_broaden(p);
    NR(hw_narrow(p, &g) == 0, "narrowed again");
    hidx_t h = narrow_commit(p, &kd);
    NR(h >= 0 && PAID == 2u, "the same commit with no revoke stands, and pays");
    NR(handle_close(p, h) == 0 && PAID == 0u, "until its close");
    kd = kobj_dma_create(2u * PAGE_SIZE, NULL);
    NR(kd && narrow_commit(p, &kd) >= 0 && PAID == 2u, "one is left for the Proc's end");
done:
    if (kd) kobj_dma_unref(kd);
#undef PAID
#undef NR
    return error;
}
void test_allowance_dma_handle_pays_retention(void) {
    struct test_retained was = test_retained_now();
    u64 live = kobj_dma_live_count();
    struct MemoryAccount *mine = account_child(account_root());
    struct Proc *p = proc_alloc();
    if (p && mine) test_proc_adopt(p, mine);
    const char *error = p && mine ? narrow_retention(p, mine) : "a Proc and its account";
    if (p) test_proc_free_drained(p);
    u64 left = mine ? account_used(mine, CLASS_RETAIN) : 0u;
    if (mine) account_unref(mine);
    TEST_ASSERT(error == NULL, error);
    TEST_EXPECT_EQ(left, 0ull, "a Proc's end gives back what it held");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live, "and no buffer outlives it");
    TEST_ASSERT(test_retained_same(&was), "nor a claim, a record or the account");
}

void test_allowance_pci_claim_refusals_are_eacces(void) {
    u8 rb, rd, rf;
    if (!test_requires(kobj_pci_resolve_bdf(VIRTIO_DEVICE_ID_RNG, 0, &rb, &rd, &rf) == 0,
                       "thylacine.virtio-pci-rng", 0, true,
                       "no PCI function carries its DeviceID"))
        return;
    u64 live = kobj_pci_live_count();
    u32 other[1] = { PCI_BDF_PACK(rb, rd, (u8)(rf ^ 1)) };
    u32 own[1]   = { PCI_BDF_PACK(rb, rd, rf) };
    struct hw_grant out = { .pci = other, .pci_count = 1 };
    struct hw_grant in  = { .pci = own,   .pci_count = 1 };
    struct hw_refusals r = hw_refusals_of(SYS_PCI_CLAIM, VIRTIO_DEVICE_ID_RNG, 0, 0, &out, &in);
    hw_refusals_expect(&r);
    TEST_EXPECT_EQ(kobj_pci_live_count(), live, "every leg released its function");
}

void test_allowance_confer_within_parent(void) {
    // Menagerie step 5: the confer gate (I-2's hardware-axis analog). A confer
    // must be a NARROWING of the spawning Proc's OWN allowance: a broad parent
    // (the warden) may confer anything; a narrowed parent only a subset of its
    // own (a bus driver spawning a sub-driver). Maps to specs/allowance.tla's
    // monotonic-reduction (the property allowance_clone_into enforces for rfork).

    // A BROAD parent confers anything.
    struct Proc *bp = amk();
    TEST_ASSERT(bp && bp->allowance == NULL, "broad parent");
    struct hw_window any[1] = { { .base = 0x9999000, .size = 0x1000 } };
    u32 anyirq[1] = { 200 };
    u32 anypci[1] = { PCI_BDF_PACK(3, 1, 0) };
    TEST_ASSERT(allowance_confer_within_parent(bp, any, 1, anyirq, 1, 0x100000, anypci, 1),
        "broad parent confers any mmio/irq/dma/pci");
    TEST_ASSERT(allowance_confer_within_parent(bp, NULL, 0, NULL, 0, 0, NULL, 0),
        "broad parent confers the empty allowance");
    adrop(bp);

    // A NARROWED parent: [0x1000,0x3000) MMIO, irq {40,41}, dma <= 0x1000,
    // pci {(0,5,0)}.
    struct Proc *np = amk();
    TEST_ASSERT(np != NULL, "proc_alloc");
    struct hw_window pw[1] = { { .base = 0x1000, .size = 0x2000 } };
    u32 pirq[2] = { 40, 41 };
    u32 ppci[1] = { PCI_BDF_PACK(0, 5, 0) };
    TEST_ASSERT(proc_confer_allowance(np, pw, 1, pirq, 2, 0x1000, ppci, 1) == 0, "confer parent");

    // Subset / exact / empty -> conferrable.
    struct hw_window sub[1] = { { .base = 0x1400, .size = 0x400 } };
    u32 subirq[1] = { 40 };
    TEST_ASSERT(allowance_confer_within_parent(np, sub, 1, subirq, 1, 0x800, NULL, 0),
        "strict subset -> ok");
    TEST_ASSERT(allowance_confer_within_parent(np, pw, 1, pirq, 2, 0x1000, ppci, 1),
        "exact parent set -> ok");
    TEST_ASSERT(allowance_confer_within_parent(np, NULL, 0, NULL, 0, 0, NULL, 0),
        "empty allowance -> ok");

    // Wider on ANY axis -> rejected (the monotonic-reduction violation).
    struct hw_window wide_mmio[1] = { { .base = 0x1000, .size = 0x4000 } };
    TEST_ASSERT(!allowance_confer_within_parent(np, wide_mmio, 1, NULL, 0, 0, NULL, 0),
        "wider mmio window -> reject");
    struct hw_window out_mmio[1] = { { .base = 0x9000, .size = 0x100 } };
    TEST_ASSERT(!allowance_confer_within_parent(np, out_mmio, 1, NULL, 0, 0, NULL, 0),
        "mmio window outside parent -> reject");
    u32 wide_irq[1] = { 99 };
    TEST_ASSERT(!allowance_confer_within_parent(np, NULL, 0, wide_irq, 1, 0, NULL, 0),
        "irq not in parent -> reject");
    TEST_ASSERT(!allowance_confer_within_parent(np, NULL, 0, NULL, 0, 0x2000, NULL, 0),
        "dma over parent cap -> reject");
    u32 other_pci[1] = { PCI_BDF_PACK(0, 6, 0) };
    TEST_ASSERT(!allowance_confer_within_parent(np, NULL, 0, NULL, 0, 0, other_pci, 1),
        "pci bdf not in parent -> reject");

    // A size-0 conferred window confers nothing on that axis -> skipped -> ok.
    struct hw_window zero_w[1] = { { .base = 0x99999, .size = 0 } };
    TEST_ASSERT(allowance_confer_within_parent(np, zero_w, 1, NULL, 0, 0, NULL, 0),
        "size-0 window confers nothing -> within");

    // A REVOKED parent confers nothing (allowance_permits is false post-revoke).
    proc_revoke_allowance(np);
    TEST_ASSERT(!allowance_confer_within_parent(np, sub, 1, subirq, 1, 0, NULL, 0),
        "revoked parent confers nothing");
    TEST_ASSERT(!allowance_confer_within_parent(np, NULL, 0, NULL, 0, 0, ppci, 1),
        "revoked parent confers no pci");
    adrop(np);
}

void test_allowance_revoke_on_group_terminate(void) {
    // Menagerie step 5 / #160: proc_group_terminate revokes the Proc's
    // allowance as its first step, so the warden's killgrp of a removed driver
    // is revoke-then-terminate atomically -- an in-flight SYS_*_CREATE racing
    // the removal aborts at its CreateCommit re-check rather than slipping a
    // handle onto a gone device (allowance.tla revoke_race, universalized).
    struct Proc *p = amk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u32 irq[1] = { 40 };
    TEST_ASSERT(proc_confer_allowance(p, NULL, 0, irq, 1, 0, NULL, 0) == 0, "confer");
    TEST_ASSERT(allowance_permits(p, HW_RES_IRQ, 40, 0), "permits pre-terminate");
    // The fold-in: group_terminate revokes the allowance (struct survives until
    // reap; only `revoked` flips). audit F4: production's proc_group_terminate
    // runs UNDER g_proc_table_lock, but that lock is file-static in proc.c
    // (untakeable from a test TU); the bare call is sound HERE because this test
    // Proc has no threads (the peer-walk + wake + IPI machinery no-op) and the
    // single-threaded test context has no concurrent killer or confer -- so the
    // lock guards nothing reachable. The locked path is exercised in production
    // (the warden's killgrp) + by the SMP gate.
    proc_group_terminate(p, NOTE_SIG_KILL, "test-devremoved");
    TEST_ASSERT(p->allowance != NULL, "allowance struct survives terminate (freed at reap)");
    TEST_ASSERT(!allowance_permits(p, HW_RES_IRQ, 40, 0), "revoked by group_terminate");
    hidx_t h = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(h < 0, "in-flight create aborts after the group_terminate revoke");
    adrop(p);

    // A broad (NULL allowance) Proc terminate is a safe no-op for the revoke.
    struct Proc *b = amk();
    TEST_ASSERT(b && b->allowance == NULL, "broad proc");
    proc_group_terminate(b, NOTE_SIG_KILL, "test-broad");
    TEST_ASSERT(b->allowance == NULL, "broad terminate: no allowance, no crash");
    adrop(b);
}

// F2 (5e-4 audit) thunk: a child that exits cleanly. Used only by the control
// (broad-parent) spawns -- the narrowed-parent spawn is denied BEFORE any child
// is created, so this never runs on the denied path.
static void aspawn_thunk(void *arg) { (void)arg; exits("ok"); }

void test_allowance_narrowed_proc_cannot_spawn(void) {
    // F2 / MENAGERIE section 13.2 + section 5: "bus drivers are sources, not
    // spawners; one auditable chokepoint." rfork_internal denies a child Proc to
    // a hardware-allowance-NARROWED parent. Without the gate, the child inherits
    // a CLONE of the narrowed allowance (or is conferred a subset) as an
    // INDEPENDENT allowance (revoked == 0) that survives the parent's
    // DeviceRemoved (per-Proc revoke + thread-group-scoped terminate -> the child
    // reparents to init), leaving a surviving hw-capable Proc the warden never
    // tracks. The gate keys on the ALLOWANCE, not the identity: a SYSTEM-identity
    // driver is still a sandboxed leaf, so there is NO SYSTEM exemption (unlike
    // the #65 resource caps).
    //
    // Driven through a REAL rfork from the current (kproc) Proc, temporarily
    // narrowed: with the gate, rfork returns -1 BEFORE proc_alloc (no child, no
    // side effect); pre-fix, a real child would spawn (pid > 0) -- the
    // regression. kproc is SYSTEM, so the #65 child cap is exempt and never masks
    // the allowance gate; kproc is restored to broad before return.
    struct Proc *me = kproc();
    TEST_ASSERT(me != NULL, "kproc");
    TEST_ASSERT(me->allowance == NULL, "kproc starts broad (allowance NULL)");

    // Control: a BROAD parent spawns fine -- the gate must not break normal
    // spawning (the entire non-driver process tree is broad).
    int cpid = rfork(RFPROC, aspawn_thunk, NULL);
    TEST_ASSERT(cpid > 0, "broad parent spawns a child");
    int cst = -1;
    TEST_EXPECT_EQ(wait_pid_for(cpid, 0, &cst), cpid, "reap the control child");

    // Narrow self, then attempt to spawn -> denied (the F2 gate).
    u32 irq[1] = { 40 };
    TEST_ASSERT(proc_confer_allowance(me, NULL, 0, irq, 1, 0, NULL, 0) == 0, "narrow self");
    TEST_ASSERT(allowance_is_narrowed(me), "self is now narrowed");
    int npid = rfork(RFPROC, aspawn_thunk, NULL);
    TEST_EXPECT_EQ(npid, -1, "narrowed parent denied a child (MENAGERIE 13.2)");

    // Restore broad so the live kproc + subsequent tests are unaffected.
    proc_revoke_allowance(me);
    allowance_free(me);
    TEST_ASSERT(me->allowance == NULL, "kproc restored to broad");

    // Broad-spawn works again after the restore.
    int rpid = rfork(RFPROC, aspawn_thunk, NULL);
    TEST_ASSERT(rpid > 0, "broad spawn works again after restore");
    int rst = -1;
    TEST_EXPECT_EQ(wait_pid_for(rpid, 0, &rst), rpid, "reap the post-restore child");
}

// The runner's, after every test: a kproc left narrowed is refused every later child.
bool allowance_test_release(void) {
    struct Proc *me = kproc();
    if (!me || !me->allowance) return false;
    proc_revoke_allowance(me);
    allowance_free(me);
    return true;
}

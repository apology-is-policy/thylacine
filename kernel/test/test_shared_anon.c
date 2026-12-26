// Shared anonymous memory (operator votes 117 + 119; ARCH 28 I-44 + I-32;
// VIVARIUM 6.21; specs/payer.tla): the BURROW_TYPE_ANON_SHARED Burrow a fork
// shares, and the payer record that pays for its pages.
//
// Each witness drives the real paths -- the phenotype's mint core, the fault
// arm (userland_demand_page), addrspace_clone, the munmap and madvise cores --
// and reads the result where its consumer does: the leaf PTEs both spaces
// install, the space's page count, the record. Every refund-to-baseline
// witness takes a floor first (a fresh space's data count is 0, and a refund
// past 0 clamps there, so a baseline of 0 cannot show an over-refund).

#include "test.h"

#include "../../arch/arm64/fault.h"
#include "../../arch/arm64/mmu.h"
#include "../../mm/phys.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/pagemap.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>

#define SA_PAGES   4u
#define SA_FLOOR   4u
#define SA_LEN     ((u64)SA_PAGES * PAGE_SIZE)
#define SA_PATTERN 0x5A5AC0DEF00D1234ull

// AP[2:1] at PTE bits 7:6 -- 0b01 user-RW.
#define SA_AP_FIELD  (3ull << 6)
#define SA_AP_RW_ANY (1ull << 6)

static void sa_drop(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

static u32 sa_data(struct AddrSpace *as) { return as->page_count - as->pgtable_pages; }
static bool sa_floor(struct AddrSpace *as) { return addrspace_charge_pages(as, SA_FLOOR, false); }
static void sa_unfloor(struct AddrSpace *as, bool floored) {
    if (floored) addrspace_uncharge_pages(as, SA_FLOOR);
}

// The phenotype's anonymous mint (sys_mmap_anon_core) at RW under an RW
// ceiling; 0 on any refusal.
static u64 sa_map(struct Proc *p, bool shared) {
    s64 va = sys_mmap_anon_core(p, SA_LEN, VMA_PROT_RW, VMA_PROT_RW, shared);
    return va > 0 ? (u64)va : 0;
}

static enum fault_result sa_fault(struct Proc *p, u64 va, bool write) {
    struct fault_info fi;
    fi.vaddr          = va;
    fi.elr            = 0;
    fi.esr            = 0;
    fi.ec             = 0x24;            // EC_DATA_ABORT_LOWER
    fi.fsc            = 0x07;            // FSC_TRANS_FAULT_L3
    fi.fault_level    = 3;
    fi.from_user      = true;
    fi.is_instruction = false;
    fi.is_write       = write;
    fi.is_translation = true;
    fi.is_permission  = false;
    fi.is_access_flag = false;
    fi.is_alignment   = false;
    fi.is_external    = false;
    return userland_demand_page(p, &fi);
}

// The valid L3 leaf covering `va` in the tree at `root`, or 0.
static u64 sa_leaf(paddr_t root, u64 va) {
    const u64 VALID = 1ull << 0, TABLE = 1ull << 1;
    u64 *t = (u64 *)pa_to_kva(root);
    for (int lvl = 0; lvl < 3; lvl++) {
        u64 e = t[(va >> (39 - 9 * lvl)) & 0x1ff];
        if (!(e & VALID) || !(e & TABLE)) return 0;
        t = (u64 *)pa_to_kva(e & 0x0000FFFFFFFFF000ull);
    }
    u64 leaf = t[(va >> 12) & 0x1ff];
    return (leaf & VALID) ? leaf : 0;
}
static paddr_t sa_leaf_pa(u64 leaf) { return (paddr_t)(leaf & 0x0000FFFFFFFFF000ull); }

// A fork's child space, run through `q` (whose own space is parked, then put back).
static struct AddrSpace *sa_fork(struct Proc *p, struct Proc *q, struct AddrSpace **qown) {
    struct AddrSpace *c = addrspace_clone(p->as, false);
    *qown = q->as;
    if (c) q->as = c;
    return c;
}
static void sa_unfork(struct Proc *q, struct AddrSpace *qown, struct AddrSpace *c) {
    q->as = qown;
    if (c) addrspace_unref(c);
}

static struct Burrow *sa_burrow(struct Proc *p, u64 va) {
    struct Vma *v = vma_lookup(p, va);
    return v ? v->burrow : NULL;
}

// The fork shares the Burrow itself: the child's write lands in the page the
// parent maps (one physical page behind both leaves), and the parent's
// writable leaf survives the fork. The private map beside it is the control,
// one variable away: the same fork routes it through COW, and the child's
// write gets a copy.
void test_shared_anon_fork_shares_the_page(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true), pva = sa_map(p, false);
    enum fault_result rs0 = sva ? sa_fault(p, sva, true) : FAULT_UNHANDLED_USER;
    enum fault_result rp0 = pva ? sa_fault(p, pva, true) : FAULT_UNHANDLED_USER;
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    bool minted_shared = sb && sb->type == BURROW_TYPE_ANON_SHARED;
    paddr_t ps0 = sva ? sa_leaf_pa(sa_leaf(p->as->pgtable_root, sva)) : 0;
    paddr_t pp0 = pva ? sa_leaf_pa(sa_leaf(p->as->pgtable_root, pva)) : 0;

    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = (sva && pva) ? sa_fork(p, q, &qown) : NULL;
    bool same = false, child_plain = false, parent_payer = false, parent_rw = false;
    paddr_t ps = 0, cs = 0, cp = 0;
    enum fault_result rs1 = FAULT_UNHANDLED_USER, rp1 = FAULT_UNHANDLED_USER;
    u32 resident = 0, cdata = 0, cfoot = 0;
    if (c) {
        struct Vma *cv = vma_lookup(q, sva);
        struct Vma *sv = vma_lookup(p, sva);
        // Read before the child faults: what the fork itself charged it.
        struct Vma *cpv = vma_lookup(q, pva);
        cdata = sa_data(c);
        cfoot = (cpv && cpv->burrow) ? burrow_lazy_footprint(cpv->burrow) : 0;
        same         = cv && cv->burrow == sb;
        child_plain  = cv && !(cv->flags & VMA_FLAG_COW) && !vma_pays(cv) &&
                       vma_prot_max(cv) == VMA_PROT_RW;
        parent_payer = sv && !(sv->flags & VMA_FLAG_COW) && vma_pays(sv);
        u64 leaf     = sa_leaf(p->as->pgtable_root, sva);
        parent_rw    = leaf && (leaf & SA_AP_FIELD) == SA_AP_RW_ANY;
        rs1 = sa_fault(q, sva, true);
        rp1 = sa_fault(q, pva, true);
        ps  = sa_leaf_pa(sa_leaf(p->as->pgtable_root, sva));
        cs  = sa_leaf_pa(sa_leaf(c->pgtable_root, sva));
        cp  = sa_leaf_pa(sa_leaf(c->pgtable_root, pva));
        resident = burrow_lazy_resident_count(sb);
    }
    sa_unfork(q, qown, c);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && pva != 0, "the shared and the private mint");
    TEST_ASSERT(minted_shared, "MAP_SHARED|MAP_ANONYMOUS mints an ANON_SHARED Burrow");
    TEST_EXPECT_EQ(rs0, FAULT_HANDLED, "the parent's write faults in the shared page");
    TEST_EXPECT_EQ(rp0, FAULT_HANDLED, "and the private one");
    TEST_ASSERT(ps0 != 0 && pp0 != 0, "both leaves installed before the fork");
    TEST_ASSERT(c != NULL, "the fork");
    TEST_ASSERT(same, "the child maps the parent's Burrow, not a clone");
    TEST_ASSERT(child_plain, "the child's mapping: no COW routing, not the payer's, the RW ceiling");
    TEST_ASSERT(parent_payer, "the parent's mapping stays the payer's, never COW");
    TEST_ASSERT(parent_rw, "the fork left the parent's writable leaf in place");
    TEST_ASSERT(cfoot > 0, "control: the private clone has a footprint the fork charges");
    TEST_EXPECT_EQ(cdata, cfoot, "the fork charged the child the private clone, nothing for the shared page");
    TEST_EXPECT_EQ(rs1, FAULT_HANDLED, "the child's write to the shared page");
    TEST_EXPECT_EQ(rp1, FAULT_HANDLED, "and to the private one");
    TEST_EXPECT_EQ((u64)cs, (u64)ps0, "the child's write lands in the parent's page");
    TEST_EXPECT_EQ((u64)ps, (u64)ps0, "and the parent still maps it");
    TEST_EXPECT_EQ(resident, 1u, "one page behind both leaves: nothing was copied");
    TEST_ASSERT(cp != 0 && cp != pp0, "control: the private page's child write got a copy");
}

// The creator pays every mint, whoever faults: the child's mint is charged
// to the parent and the child pays only its leaf; the parent's own leaves
// cost it nothing past the mint.
void test_shared_anon_creator_pays_every_mint(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true);
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    const bool pfl = sa_floor(p->as);
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = sva ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false, payer_p = false;
    u32 d0 = 0, c0 = 0, dp1 = 0, dc1 = 0, rec1 = 0, dp2 = 0, rec2 = 0, dp3 = 0, dc3 = 0, rec3 = 0;
    enum fault_result r1 = FAULT_UNHANDLED_USER, r2 = FAULT_UNHANDLED_USER,
                      r3 = FAULT_UNHANDLED_USER;
    if (c) {
        cfl = sa_floor(c);
        d0 = sa_data(p->as); c0 = sa_data(c);
        r1 = sa_fault(q, sva, true);                    // the child mints slot 0
        dp1 = sa_data(p->as); dc1 = sa_data(c);
        rec1 = burrow_payer_charge_pages_for_test(sb);
        payer_p = burrow_payer_for_test(sb) == p->as;
        r2 = sa_fault(p, sva, false);                   // the parent's hit: a payer leaf
        dp2 = sa_data(p->as);
        rec2 = burrow_payer_charge_pages_for_test(sb);
        r3 = sa_fault(p, sva + PAGE_SIZE, true);        // the parent mints slot 1
        dp3 = sa_data(p->as); dc3 = sa_data(c);
        rec3 = burrow_payer_charge_pages_for_test(sb);
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_unfloor(p->as, pfl);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0, "the shared mint");
    TEST_ASSERT(pfl && cfl, "the floors under both counts");
    TEST_ASSERT(c != NULL, "the fork");
    TEST_EXPECT_EQ(r1, FAULT_HANDLED, "the child's mint is served");
    TEST_ASSERT(payer_p, "the creator is the payer");
    TEST_EXPECT_EQ(dp1, d0 + 1u, "the creator paid the child's mint");
    TEST_EXPECT_EQ(dc1, c0 + 1u, "the child paid its one leaf");
    TEST_EXPECT_EQ(rec1, 1u, "the record holds the page");
    TEST_EXPECT_EQ(r2, FAULT_HANDLED, "the creator's hit");
    TEST_EXPECT_EQ(dp2, dp1, "a payer leaf costs nothing more");
    TEST_EXPECT_EQ(rec2, 1u, "a hit mints nothing");
    TEST_EXPECT_EQ(r3, FAULT_HANDLED, "the creator's mint");
    TEST_EXPECT_EQ(dp3, dp2 + 1u, "the creator paid its own mint, and no leaf");
    TEST_EXPECT_EQ(dc3, dc1, "the child paid nothing for it");
    TEST_EXPECT_EQ(rec3, 2u, "the record is the resident count");
}

// An unmap never releases a shared page (I-7): the payer unmaps every mapping
// it has and the page stays, contents and all, behind the child's leaf --
// still paid by the payer, which only its death lapses. The last mapping's
// unmap frees the Burrow, refunding the record whole to the live payer and the
// child's leaf to the child.
void test_shared_anon_unmap_keeps_the_page(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true);
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    const bool pfl = sa_floor(p->as);
    const u32 d0 = sa_data(p->as);
    enum fault_result r0 = sva ? sa_fault(p, sva, true) : FAULT_UNHANDLED_USER;
    struct page *pg = sb ? burrow_lazy_slot_for_test(sb, 0) : NULL;
    if (pg) *(volatile u64 *)pa_to_kva(page_to_pa(pg)) = SA_PATTERN;
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = pg ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false, still_payer = false, kept = false;
    u32 c0 = 0, dc1 = 0, dp1 = 0, rec1 = 0, res1 = 0, dp2 = 0, dc2 = 0;
    s64 m1 = -1, m2 = -1;
    enum fault_result r1 = FAULT_UNHANDLED_USER;
    if (c) {
        cfl = sa_floor(c);
        c0 = sa_data(c);
        r1 = sa_fault(q, sva, false);                   // the child's hit: a charged leaf
        dc1 = sa_data(c);
        m1 = sys_munmap_range_for_proc(p, sva, SA_LEN); // the payer unmaps everything
        still_payer = burrow_payer_for_test(sb) == p->as;
        rec1 = burrow_payer_charge_pages_for_test(sb);
        res1 = burrow_lazy_resident_count(sb);
        dp1 = sa_data(p->as);
        paddr_t cpa = sa_leaf_pa(sa_leaf(c->pgtable_root, sva));
        kept = cpa == page_to_pa(pg) &&
               *(volatile u64 *)pa_to_kva(cpa) == SA_PATTERN;
        m2 = sys_munmap_range_for_proc(q, sva, SA_LEN); // the last mapping: the free
        dp2 = sa_data(p->as); dc2 = sa_data(c);
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_unfloor(p->as, pfl);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && pg != NULL, "the shared mint and its page");
    TEST_ASSERT(pfl && cfl, "the floors under both counts");
    TEST_EXPECT_EQ(r0, FAULT_HANDLED, "the payer mints");
    TEST_ASSERT(c != NULL, "the fork");
    TEST_EXPECT_EQ(r1, FAULT_HANDLED, "the child's hit");
    TEST_EXPECT_EQ(dc1, c0 + 1u, "the child paid its leaf");
    TEST_EXPECT_EQ(m1, (s64)0, "the payer's munmap");
    TEST_ASSERT(still_payer, "an unmap does not lapse the record: only death does");
    TEST_EXPECT_EQ(rec1, 1u, "the record keeps the page");
    TEST_EXPECT_EQ(res1, 1u, "the page stays resident: an unmap never releases it");
    TEST_EXPECT_EQ(dp1, d0 + 1u, "and the payer still pays for it");
    TEST_ASSERT(kept, "the child's leaf still names the page, the contents intact");
    TEST_EXPECT_EQ(m2, (s64)0, "the child's munmap, the last mapping");
    TEST_EXPECT_EQ(dp2, d0, "the free refunded the record whole to the live payer");
    TEST_EXPECT_EQ(dc2, c0, "and the child's leaf to the child");
}

// The whole-mapping detach (burrow_unmap: SYS_BURROW_DETACH, the weave unmaps)
// keeps a shared page as the munmap does. It reaches the release with no type
// check of its own -- the release's admission is the only thing between it and
// freeing a page a sharer still maps -- where the munmap's range detach checks
// the type itself first.
void test_shared_anon_detach_keeps_the_page(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true);
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    const bool pfl = sa_floor(p->as);
    const u32 d0 = sa_data(p->as);
    enum fault_result r0 = sva ? sa_fault(p, sva, true) : FAULT_UNHANDLED_USER;
    struct page *pg = sb ? burrow_lazy_slot_for_test(sb, 0) : NULL;
    if (pg) *(volatile u64 *)pa_to_kva(page_to_pa(pg)) = SA_PATTERN;
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = pg ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false, still_payer = false, kept = false;
    u32 rec1 = 0, res1 = 0, dp1 = 0;
    int d1 = -1;
    s64 m2 = -1;
    enum fault_result r1 = FAULT_UNHANDLED_USER;
    if (c) {
        cfl = sa_floor(c);
        r1 = sa_fault(q, sva, false);                   // the child's hit: its own leaf
        d1 = burrow_unmap(p, sva, SA_LEN);              // the payer detaches the whole mapping
        still_payer = burrow_payer_for_test(sb) == p->as;
        rec1 = burrow_payer_charge_pages_for_test(sb);
        res1 = burrow_lazy_resident_count(sb);
        dp1 = sa_data(p->as);
        paddr_t cpa = sa_leaf_pa(sa_leaf(c->pgtable_root, sva));
        kept = cpa == page_to_pa(pg) &&
               *(volatile u64 *)pa_to_kva(cpa) == SA_PATTERN;
        m2 = sys_munmap_range_for_proc(q, sva, SA_LEN); // the last mapping: the free
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_unfloor(p->as, pfl);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && pg != NULL, "the shared mint and its page");
    TEST_ASSERT(pfl && cfl, "the floors under both counts");
    TEST_EXPECT_EQ(r0, FAULT_HANDLED, "the payer mints");
    TEST_ASSERT(c != NULL, "the fork");
    TEST_EXPECT_EQ(r1, FAULT_HANDLED, "the child's hit");
    TEST_EXPECT_EQ(d1, 0, "the payer's whole-mapping detach");
    TEST_ASSERT(still_payer, "a detach does not lapse the record");
    TEST_EXPECT_EQ(rec1, 1u, "the record keeps the page");
    TEST_EXPECT_EQ(res1, 1u, "the page stays resident: a detach never releases it");
    TEST_EXPECT_EQ(dp1, d0 + 1u, "and the payer still pays for it");
    TEST_ASSERT(kept, "the child's leaf still names the page, the contents intact");
    TEST_EXPECT_EQ(m2, (s64)0, "the child's munmap, the last mapping");
}

// The payer's death lapses the record; the next sharer to mint becomes the
// payer, charged the whole residency plus its mint, and its mapping becomes a
// payer mapping (its charged leaf refunded where it is, and free from then on).
void test_shared_anon_creator_death_hands_over(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true);
    enum fault_result r0 = sva ? sa_fault(p, sva, true) : FAULT_UNHANDLED_USER;
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = sva ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false, lapsed = false, handed = false, flagged = false, old_leaf_stays = false;
    u32 c0 = 0, dc1 = 0, rec_l = 0, rec2 = 0, dc2 = 0, dc3 = 0;
    enum fault_result r1 = FAULT_UNHANDLED_USER, r2 = FAULT_UNHANDLED_USER,
                      r3 = FAULT_UNHANDLED_USER;
    if (c) {
        cfl = sa_floor(c);
        c0 = sa_data(c);
        r1 = sa_fault(q, sva, false);                   // a charged leaf
        dc1 = sa_data(c);
        struct Vma *cv = vma_lookup(q, sva);
        struct Burrow *cb = cv ? cv->burrow : NULL;     // alive in the child's mapping
        sa_drop(p);                                     // the payer dies
        p = NULL;
        lapsed = cb && burrow_payer_for_test(cb) == NULL;
        rec_l  = cb ? burrow_payer_charge_pages_for_test(cb) : 0;
        r2 = sa_fault(q, sva + PAGE_SIZE, true);        // a mint into the lapsed record
        handed  = cb && burrow_payer_for_test(cb) == c;
        rec2    = cb ? burrow_payer_charge_pages_for_test(cb) : 0;
        flagged = cv && vma_pays(cv);
        old_leaf_stays = sa_leaf(c->pgtable_root, sva) != 0;
        dc2 = sa_data(c);
        r3 = burrow_dontneed(q, sva, PAGE_SIZE) == 0 && !sa_leaf(c->pgtable_root, sva)
           ? sa_fault(q, sva, false) : FAULT_UNHANDLED_USER;   // out, and in again
        dc3 = sa_data(c);
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0, "the shared mint");
    TEST_EXPECT_EQ(r0, FAULT_HANDLED, "the creator mints");
    TEST_ASSERT(c != NULL && cfl, "the fork, and the floor under the child");
    TEST_EXPECT_EQ(r1, FAULT_HANDLED, "the child's hit");
    TEST_EXPECT_EQ(dc1, c0 + 1u, "the child paid that leaf");
    TEST_ASSERT(lapsed, "the creator's death lapses the record");
    TEST_EXPECT_EQ(rec_l, 1u, "the lapsed record keeps the resident count");
    TEST_EXPECT_EQ(r2, FAULT_HANDLED, "the child's mint is served");
    TEST_ASSERT(handed, "the minting sharer became the payer");
    TEST_EXPECT_EQ(rec2, 2u, "the record: 1 inherited + 1 minted");
    TEST_ASSERT(flagged, "the new payer's mapping became a payer mapping");
    TEST_ASSERT(old_leaf_stays, "the leaf it had paid for stays");
    TEST_EXPECT_EQ(dc2, c0 + 2u, "the new payer pays the whole residency, and that leaf is refunded");
    TEST_EXPECT_EQ(r3, FAULT_HANDLED, "the leaf goes and comes back");
    TEST_EXPECT_EQ(dc3, dc2, "as a payer's, free both ways");
}

// Two sharers in two address spaces fault one slot, each under its own lock:
// the loser frees its page and refunds its mint, so the record stays the
// resident count and the payer is charged once. The probe runs the rival's
// fault between the loser's charge and its install.
static struct Proc     *g_sa_rival;
static u64              g_sa_rival_va;
static int              g_sa_probe_fired;
static enum fault_result g_sa_rival_r;

static void sa_rival_probe(struct Proc *p, struct Burrow *v, size_t slot) {
    (void)p; (void)v; (void)slot;
    g_shared_mint_probe_for_test = NULL;            // the rival's own mint must not recurse
    g_sa_probe_fired++;
    g_sa_rival_r = sa_fault(g_sa_rival, g_sa_rival_va, true);
}

void test_shared_anon_install_loser_refunds(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true);
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    const bool pfl = sa_floor(p->as);
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = sva ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false, same_pa = false;
    u32 d0 = 0, c0 = 0, rec = 0, res = 0, dp = 0, dc = 0;
    enum fault_result r = FAULT_UNHANDLED_USER;
    g_sa_rival_r = FAULT_UNHANDLED_USER;
    g_sa_probe_fired = 0;
    if (c) {
        cfl = sa_floor(c);
        d0 = sa_data(p->as); c0 = sa_data(c);
        g_sa_rival = q;
        g_sa_rival_va = sva;
        g_shared_mint_probe_for_test = sa_rival_probe;
        r = sa_fault(p, sva, true);                     // loses to the rival it runs
        g_shared_mint_probe_for_test = NULL;
        g_sa_rival = NULL;
        rec = burrow_payer_charge_pages_for_test(sb);
        res = burrow_lazy_resident_count(sb);
        dp = sa_data(p->as); dc = sa_data(c);
        paddr_t pa = sa_leaf_pa(sa_leaf(p->as->pgtable_root, sva));
        same_pa = pa != 0 && pa == sa_leaf_pa(sa_leaf(c->pgtable_root, sva));
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_unfloor(p->as, pfl);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && c != NULL, "the shared mint and the fork");
    TEST_ASSERT(pfl && cfl, "the floors under both counts");
    TEST_EXPECT_EQ(g_sa_probe_fired, 1, "the rival's fault ran inside the loser's mint");
    TEST_EXPECT_EQ(g_sa_rival_r, FAULT_HANDLED, "the rival won the slot");
    TEST_EXPECT_EQ(r, FAULT_HANDLED, "the loser's fault is served too");
    TEST_EXPECT_EQ(res, 1u, "one page resident");
    TEST_EXPECT_EQ(rec, 1u, "the record is the resident count: the loser refunded its mint");
    TEST_EXPECT_EQ(dp, d0 + 1u, "the payer is charged once for the one page");
    TEST_EXPECT_EQ(dc, c0 + 1u, "the rival paid its leaf");
    TEST_ASSERT(same_pa, "both leaves name the winner's page");
}

// A protect splits a shared mapping like any other, each piece keeping the
// payer's stake; a fork then maps every piece of the one Burrow, none of them the
// payer's.
void test_shared_anon_protect_split_keeps_payer(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true);
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    s64 prc = sva ? sys_burrow_protect_for_proc(p, sva + PAGE_SIZE, PAGE_SIZE,
                                                BURROW_PROT_READ, 0) : -1;
    struct Vma *a = sva ? vma_lookup(p, sva) : NULL;
    struct Vma *b = sva ? vma_lookup(p, sva + PAGE_SIZE) : NULL;
    struct Vma *e = sva ? vma_lookup(p, sva + 2 * PAGE_SIZE) : NULL;
    bool split = a && b && e && a != b && b != e &&
                 b->prot == VMA_PROT_READ && a->prot == VMA_PROT_RW;
    bool all_payer = split && vma_pays(a) && vma_pays(b) &&
                     vma_pays(e);
    const bool pfl = sa_floor(p->as);
    const u32 d0 = sa_data(p->as);
    enum fault_result r = sva ? sa_fault(p, sva + PAGE_SIZE, false) : FAULT_UNHANDLED_USER;
    const u32 d1 = sa_data(p->as);
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = split ? sa_fork(p, q, &qown) : NULL;
    bool child_pieces = false;
    if (c) {
        struct Vma *ca = vma_lookup(q, sva), *cb = vma_lookup(q, sva + PAGE_SIZE),
                   *ce = vma_lookup(q, sva + 2 * PAGE_SIZE);
        child_pieces = ca && cb && ce && ca != cb && cb != ce &&
                       ca->burrow == sb && cb->burrow == sb && ce->burrow == sb &&
                       !((ca->flags | cb->flags | ce->flags) & VMA_FLAG_COW) &&
                       !vma_pays(ca) && !vma_pays(cb) && !vma_pays(ce);
    }
    sa_unfork(q, qown, c);
    sa_unfloor(p->as, pfl);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0, "the shared mint");
    TEST_EXPECT_EQ(prc, (s64)0, "a protect admits a shared mapping");
    TEST_ASSERT(split, "the protect cut it into three pieces, the middle one R");
    TEST_ASSERT(all_payer, "every piece is the payer's still");
    TEST_ASSERT(pfl, "the floor under the payer's count");
    TEST_EXPECT_EQ(r, FAULT_HANDLED, "the R piece faults in");
    TEST_EXPECT_EQ(d1, d0 + 1u, "the mint is paid, the payer leaf is not");
    TEST_ASSERT(c != NULL, "the fork");
    TEST_ASSERT(child_pieces, "the child maps every piece of the one Burrow, none the payer's or COW");
}

// MADV_DONTNEED over a shared range drops this space's view and keeps the
// contents: the leaf goes (refunded, for a sharer that is not the payer), the
// page stays, and the next touch maps it again. MADV_FREE and the native
// decommit refuse a shared range (EINVAL), changing nothing. The private map
// is the control: DONTNEED still releases its page.
void test_shared_anon_dontneed_keeps_contents(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    u64 sva = sa_map(p, true), pva = sa_map(p, false);
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    struct Burrow *pb = pva ? sa_burrow(p, pva) : NULL;
    enum fault_result r0 = sva ? sa_fault(p, sva, true) : FAULT_UNHANDLED_USER;
    struct page *pg = sb ? burrow_lazy_slot_for_test(sb, 0) : NULL;
    if (pg) *(volatile u64 *)pa_to_kva(page_to_pa(pg)) = SA_PATTERN;
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = (pg && pva) ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false, child_leaf_gone = false, parent_leaf = false, kept = false, back = false;
    u32 c0 = 0, dc1 = 0, dc2 = 0, res = 0;
    s64 dn = -1, fr = 0, nat = 0;
    enum fault_result r1 = FAULT_UNHANDLED_USER, r2 = FAULT_UNHANDLED_USER;
    if (c) {
        cfl = sa_floor(c);
        c0 = sa_data(c);
        r1 = sa_fault(q, sva, false);
        dc1 = sa_data(c);
        dn = sys_burrow_dontneed_core(q, sva, PAGE_SIZE);
        child_leaf_gone = sa_leaf(c->pgtable_root, sva) == 0;
        dc2 = sa_data(c);
        res = burrow_lazy_resident_count(sb);
        parent_leaf = sa_leaf(p->as->pgtable_root, sva) != 0;
        kept = *(volatile u64 *)pa_to_kva(page_to_pa(pg)) == SA_PATTERN;
        fr  = sys_burrow_decommit_core(q, sva, PAGE_SIZE);
        nat = sys_burrow_decommit_for_proc(q, sva, PAGE_SIZE);
        r2 = sa_fault(q, sva, false);
        back = sa_leaf_pa(sa_leaf(c->pgtable_root, sva)) == page_to_pa(pg);
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    // The control, in the parent: a private page's DONTNEED releases it.
    enum fault_result rp = pva ? sa_fault(p, pva, true) : FAULT_UNHANDLED_USER;
    u32 pres0 = pb ? burrow_lazy_resident_count(pb) : 0;
    s64 pdn = pva ? sys_burrow_dontneed_core(p, pva, PAGE_SIZE) : -1;
    u32 pres1 = pb ? burrow_lazy_resident_count(pb) : 99;
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && pva != 0 && pg != NULL, "the mints and the shared page");
    TEST_EXPECT_EQ(r0, FAULT_HANDLED, "the payer mints");
    TEST_ASSERT(c != NULL && cfl, "the fork, and the floor under the child");
    TEST_EXPECT_EQ(r1, FAULT_HANDLED, "the child's hit");
    TEST_EXPECT_EQ(dc1, c0 + 1u, "the child paid its leaf");
    TEST_EXPECT_EQ(dn, (s64)0, "MADV_DONTNEED over a shared range: 0");
    TEST_ASSERT(child_leaf_gone, "the child's view of the page is gone");
    TEST_EXPECT_EQ(dc2, c0, "and its leaf refunded");
    TEST_EXPECT_EQ(res, 1u, "the page stays in the Burrow");
    TEST_ASSERT(parent_leaf, "the parent's leaf is untouched");
    TEST_ASSERT(kept, "the contents are kept");
    TEST_EXPECT_EQ(fr, -(s64)T_E_INVAL, "MADV_FREE's core refuses a shared range: EINVAL");
    TEST_EXPECT_EQ(nat, (s64)-1, "and so does the native decommit");
    TEST_EXPECT_EQ(r2, FAULT_HANDLED, "the next touch re-faults");
    TEST_ASSERT(back, "and reads the page that is there");
    TEST_EXPECT_EQ(rp, FAULT_HANDLED, "control: the private page faults in");
    TEST_EXPECT_EQ(pres0, 1u, "control: one private page resident");
    TEST_EXPECT_EQ(pdn, (s64)0, "control: DONTNEED over the private range");
    TEST_EXPECT_EQ(pres1, 0u, "control: DONTNEED still releases a private page");
}

// The mint's refusals after its charge refund it, so the record stays what is
// resident (I-32): a pool with no room for the data page; a pool with room for
// the page but none for the map's first node (the probe parks the rest after
// the page is allocated; a map past PAGEMAP_INLINE_MAX slots is a radix whose
// root is a node, absent until the first install); and a payer whose cap has
// room for the page but not for that node, which the record charges too (vote
// 121). The control is the same fault with room again: it mints the page and
// the root, and the payer pays both.
#define SA_RADIX_PAGES (PAGEMAP_INLINE_MAX * 2u)

static u32 g_sa_park;

static void sa_park_probe(struct Proc *p, struct Burrow *v, size_t slot) {
    (void)p; (void)v; (void)slot;
    g_shared_mint_probe_for_test = NULL;            // once
    g_sa_park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(g_sa_park);
}

void test_shared_anon_refused_mint_refunds(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    (void)image_cache_evict_idle_for_test();         // a full pool reclaims idle images first
    s64 va = sys_mmap_anon_core(p, (u64)SA_RADIX_PAGES * PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true);
    struct Burrow *sb = va > 0 ? sa_burrow(p, (u64)va) : NULL;
    const bool exempt = proc_resource_exempt(p);
    const bool pfl = sa_floor(p->as);
    const u32 d0 = sa_data(p->as);
    enum fault_result r1 = FAULT_HANDLED, r2 = FAULT_HANDLED, r3 = FAULT_UNHANDLED_USER;
    enum fault_result r4 = FAULT_HANDLED;
    u32 rec1 = 99, d1 = 0, res2 = 99, rec2 = 99, d2 = 0, rec3 = 0, d3 = 0, n3 = 0;
    u32 res4 = 99, rec4 = 99, d4 = 0;
    g_sa_park = 0;
    if (sb && !exempt) {
        // 1. No room for the data page.
        const u32 room = capacity_pool_pages() - capacity_pool_charged();
        capacity_pool_park_for_test(room);
        r1 = sa_fault(p, (u64)va, true);
        capacity_pool_unpark_for_test(room);
        rec1 = burrow_payer_charge_pages_for_test(sb);
        d1   = sa_data(p->as);
        // 2. Room for the page, none for the node.
        g_shared_mint_probe_for_test = sa_park_probe;
        r2 = sa_fault(p, (u64)va, true);
        g_shared_mint_probe_for_test = NULL;
        capacity_pool_unpark_for_test(g_sa_park);
        res2 = burrow_lazy_resident_count(sb);
        rec2 = burrow_payer_charge_pages_for_test(sb);
        d2   = sa_data(p->as);
        // 3. Room for the page under the payer's cap, none for the node.
        const u32 budget0 = p->as->page_budget;
        p->as->page_budget = p->as->page_count + 1u;
        r4 = sa_fault(p, (u64)va, true);
        p->as->page_budget = budget0;
        res4 = burrow_lazy_resident_count(sb);
        rec4 = burrow_payer_charge_pages_for_test(sb);
        d4   = sa_data(p->as);
        // The control.
        r3   = sa_fault(p, (u64)va, true);
        rec3 = burrow_payer_charge_pages_for_test(sb);
        n3   = pagemap_node_count(&sb->pm);
        d3   = sa_data(p->as);
    }
    sa_unfloor(p->as, pfl);
    sa_drop(p);

    TEST_ASSERT(va > 0 && sb != NULL, "a shared mint past the inline size");
    TEST_ASSERT(!exempt, "a faulter the pool can refuse");
    TEST_ASSERT(pfl, "the floor under the payer's count");
    TEST_EXPECT_EQ(r1, FAULT_UNHANDLED_USER, "no room for the page: the fault is refused");
    TEST_EXPECT_EQ(rec1, 0u, "and the mint taken back from the record");
    TEST_EXPECT_EQ(d1, d0, "and from the payer");
    TEST_ASSERT(g_sa_park > 0, "the probe parked the pool after the page");
    TEST_EXPECT_EQ(r2, FAULT_UNHANDLED_USER, "no room for the map's node: refused");
    TEST_EXPECT_EQ(res2, 0u, "no page resident");
    TEST_EXPECT_EQ(rec2, 0u, "the mint taken back from the record");
    TEST_EXPECT_EQ(d2, d0, "and from the payer");
    TEST_EXPECT_EQ(r4, FAULT_UNHANDLED_USER, "no headroom for the node: refused");
    TEST_EXPECT_EQ(res4, 0u, "no page resident");
    TEST_EXPECT_EQ(rec4, 0u, "the mint taken back from the record");
    TEST_EXPECT_EQ(d4, d0, "and from the payer");
    TEST_EXPECT_EQ(r3, FAULT_HANDLED, "control: with room the same fault mints");
    TEST_EXPECT_EQ(n3, 1u, "control: the map's root is its one node");
    TEST_EXPECT_EQ(rec3, 2u, "control: the record holds the page and the root");
    TEST_EXPECT_EQ(d3, d0 + 2u, "control: the payer pays both");
}

// Vote 121: the nodes a mint's slot path lacks are charged through the record,
// so the payer pays them whoever faults, and the free refunds them with the
// pages. Past 512 slots the map is a two-level radix: slot 0 needs the root and
// a leaf node, slot 512 a second leaf node, and the child's slot 1024 a third
// -- for which the child pays only its leaf. Were the nodes charged to the
// faulter instead, they would show in the child's count.
#define SA_DEEP_PAGES (PAGEMAP_NODE_ENTRIES * 3u)

void test_shared_anon_nodes_paid_by_record(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    const u64 len  = (u64)SA_DEEP_PAGES * PAGE_SIZE;
    const u64 span = (u64)PAGEMAP_NODE_ENTRIES * PAGE_SIZE;   // one leaf node's slots
    s64 va = sys_mmap_anon_core(p, len, VMA_PROT_RW, VMA_PROT_RW, true);
    u64 sva = va > 0 ? (u64)va : 0;
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    const bool pfl = sa_floor(p->as);
    const u32 d0 = sa_data(p->as);
    enum fault_result r0 = FAULT_UNHANDLED_USER, r1 = FAULT_UNHANDLED_USER,
                      r2 = FAULT_UNHANDLED_USER;
    u32 n0 = 0, rec0 = 0, d1 = 0, n1 = 0, rec1 = 0, d2 = 0;
    if (sb) {
        r0 = sa_fault(p, sva, true);                    // slot 0: root + leaf node
        n0 = pagemap_node_count(&sb->pm);
        rec0 = burrow_payer_charge_pages_for_test(sb);
        d1 = sa_data(p->as);
        r1 = sa_fault(p, sva + span, true);             // slot 512: a second leaf node
        n1 = pagemap_node_count(&sb->pm);
        rec1 = burrow_payer_charge_pages_for_test(sb);
        d2 = sa_data(p->as);
    }
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = r1 == FAULT_HANDLED ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false;
    u32 c0 = 0, dpf = 0, n2 = 0, rec2 = 0, dp3 = 0, dc1 = 0, dc2 = 0, dp4 = 0;
    s64 m1 = -1, m2 = -1;
    if (c) {
        cfl = sa_floor(c);
        c0 = sa_data(c); dpf = sa_data(p->as);
        r2 = sa_fault(q, sva + 2u * span, true);        // the child's slot 1024: a third
        n2 = pagemap_node_count(&sb->pm);
        rec2 = burrow_payer_charge_pages_for_test(sb);
        dp3 = sa_data(p->as); dc1 = sa_data(c);
        m1 = sys_munmap_range_for_proc(q, sva, len);    // the child's leaf comes back
        dc2 = sa_data(c);
        m2 = sys_munmap_range_for_proc(p, sva, len);    // the last mapping: the free
        dp4 = sa_data(p->as);
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_unfloor(p->as, pfl);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && sb != NULL, "a shared mint past one leaf node");
    TEST_ASSERT(pfl, "the floor under the payer's count");
    TEST_EXPECT_EQ(r0, FAULT_HANDLED, "slot 0 mints");
    TEST_EXPECT_EQ(n0, 2u, "premise: slot 0's path is two nodes, the root and a leaf node");
    TEST_EXPECT_EQ(rec0, 3u, "the record holds the page and both nodes");
    TEST_EXPECT_EQ(d1, d0 + 3u, "the payer pays all three");
    TEST_EXPECT_EQ(r1, FAULT_HANDLED, "slot 512 mints");
    TEST_EXPECT_EQ(n1, 3u, "premise: slot 512 needed one more leaf node");
    TEST_EXPECT_EQ(rec1, 5u, "the record: two pages, three nodes");
    TEST_EXPECT_EQ(d2, d0 + 5u, "the payer pays the record");
    TEST_ASSERT(c != NULL && cfl, "the fork, and the floor under the child");
    TEST_EXPECT_EQ(r2, FAULT_HANDLED, "the child's mint is served");
    TEST_EXPECT_EQ(n2, 4u, "premise: the child's slot needed a third leaf node");
    TEST_EXPECT_EQ(rec2, 7u, "the record: three pages, four nodes");
    TEST_EXPECT_EQ(dp3, dpf + 2u, "the payer paid the child's page and its node");
    TEST_EXPECT_EQ(dc1, c0 + 1u, "the child paid its one leaf, no node");
    TEST_EXPECT_EQ(m1, (s64)0, "the child's munmap");
    TEST_EXPECT_EQ(dc2, c0, "the child's leaf refunded");
    TEST_EXPECT_EQ(m2, (s64)0, "the payer's munmap, the last mapping");
    TEST_EXPECT_EQ(dp4, d0, "the free refunded the pages and the nodes");
}

// The node charge can make the hand-over: the payer's space dies (the probe
// lapses its records, as its teardown on another CPU would) after the mint's
// charge and before the install charges the slot's first node, so that node
// charge makes the faulter the payer. The fault adopts again before deciding
// the leaf: the new payer's mapping is a payer mapping, no leaf is charged, and
// its count is the record -- the page it minted and the root.
static struct AddrSpace *g_sa_lapse_as;
static int               g_sa_lapse_fired;

static void sa_lapse_probe(struct Proc *p, struct Burrow *v, size_t slot) {
    (void)p; (void)v; (void)slot;
    g_shared_mint_probe_for_test = NULL;            // once
    g_sa_lapse_fired++;
    burrow_payers_lapse(g_sa_lapse_as);
}

void test_shared_anon_node_charge_hand_over_adopts(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    s64 va = sys_mmap_anon_core(p, (u64)SA_RADIX_PAGES * PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true);
    u64 sva = va > 0 ? (u64)va : 0;
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = sb ? sa_fork(p, q, &qown) : NULL;
    bool cfl = false, handed = false, flagged = false, creator_paid = false;
    u32 c0 = 0, nodes = 0, rec = 0, dc = 0;
    enum fault_result r = FAULT_UNHANDLED_USER;
    g_sa_lapse_fired = 0;
    if (c) {
        cfl = sa_floor(c);
        c0 = sa_data(c);
        struct Vma *cv = vma_lookup(q, sva);
        creator_paid = burrow_payer_for_test(sb) == p->as;
        g_sa_lapse_as = p->as;
        g_shared_mint_probe_for_test = sa_lapse_probe;
        r = sa_fault(q, sva, true);                     // mint to the payer, the lapse, the node
        g_shared_mint_probe_for_test = NULL;
        g_sa_lapse_as = NULL;
        handed  = burrow_payer_for_test(sb) == c;
        nodes   = pagemap_node_count(&sb->pm);
        rec     = burrow_payer_charge_pages_for_test(sb);
        flagged = cv && vma_pays(cv);
        dc = sa_data(c);
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && sb != NULL, "a shared mint past the inline size");
    TEST_ASSERT(c != NULL && cfl, "the fork, and the floor under the child");
    TEST_ASSERT(creator_paid, "premise: the creator was the payer when the child faulted");
    TEST_EXPECT_EQ(r, FAULT_HANDLED, "the child's mint is served");
    TEST_EXPECT_EQ(g_sa_lapse_fired, 1, "the payer lapsed inside the mint");
    TEST_ASSERT(handed, "the node charge made the child the payer");
    TEST_EXPECT_EQ(nodes, 1u, "premise: the slot's path was the root alone");
    TEST_EXPECT_EQ(rec, 2u, "the record: the page and the root");
    TEST_ASSERT(flagged, "the new payer's mapping became a payer mapping");
    TEST_EXPECT_EQ(dc, c0 + 2u, "the new payer pays the record, and no leaf");
}

// Vote 121 (round 36 F2): a path's nodes are charged whole or not at all. A
// payer with headroom for the page and ONE node faults a slot whose path lacks
// two (the root and a leaf node of a two-level map): the node charge is
// refused whole, the fault with it, and neither the record nor the payer keeps
// any part of it. The control is the same fault with the headroom back.
void test_shared_anon_node_charge_takes_all_or_none(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 va = sys_mmap_anon_core(p, (u64)SA_DEEP_PAGES * PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true);
    u64 sva = va > 0 ? (u64)va : 0;
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    const bool exempt = proc_resource_exempt(p);
    const bool pfl = sa_floor(p->as);
    const u32 d0 = sa_data(p->as);
    enum fault_result r1 = FAULT_HANDLED, r2 = FAULT_UNHANDLED_USER;
    u32 n1 = 99, rec1 = 99, d1 = 0, n2 = 0, rec2 = 0, d2 = 0;
    if (sb && !exempt) {
        const u32 budget0 = p->as->page_budget;
        p->as->page_budget = p->as->page_count + 2u;    // the page and one node
        r1 = sa_fault(p, sva, true);
        p->as->page_budget = budget0;
        n1   = pagemap_node_count(&sb->pm);
        rec1 = burrow_payer_charge_pages_for_test(sb);
        d1   = sa_data(p->as);
        r2   = sa_fault(p, sva, true);                  // the control
        n2   = pagemap_node_count(&sb->pm);
        rec2 = burrow_payer_charge_pages_for_test(sb);
        d2   = sa_data(p->as);
    }
    sa_unfloor(p->as, pfl);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && sb != NULL, "a shared mint past one leaf node");
    TEST_ASSERT(!exempt, "a payer the cap can refuse");
    TEST_ASSERT(pfl, "the floor under the payer's count");
    TEST_EXPECT_EQ(r1, FAULT_UNHANDLED_USER, "room for one of the path's two nodes: refused");
    TEST_EXPECT_EQ(n1, 0u, "no node linked");
    TEST_EXPECT_EQ(rec1, 0u, "the record keeps no part of the charge");
    TEST_EXPECT_EQ(d1, d0, "and neither does the payer");
    TEST_EXPECT_EQ(r2, FAULT_HANDLED, "control: with the headroom back the fault mints");
    TEST_EXPECT_EQ(n2, 2u, "control: the root and the leaf node");
    TEST_EXPECT_EQ(rec2, 3u, "control: the record holds the page and both nodes");
    TEST_EXPECT_EQ(d2, d0 + 3u, "control: the payer pays all three");
}

// Vote 121 (round 36 F2): an installer that finds its path already built
// returns the nodes it allocated, and their charge to the record. The pagemap
// probe runs where the first installer's shortfall is charged and allocated
// and the map lock is dropped; there the child faults the neighbouring slot,
// whose path is the same root and leaf node. The first installer then links
// none of its nodes and refunds both: the record is two pages and two nodes.
static struct pagemap   *g_sa_left_pm;
static struct Proc      *g_sa_left_rival;
static u64               g_sa_left_va;
static enum fault_result g_sa_left_r;
static int               g_sa_left_fired;

static void sa_left_probe(struct pagemap *pm, size_t idx) {
    (void)idx;
    if (pm != g_sa_left_pm) return;                 // another map's install
    g_pagemap_install_probe_for_test = NULL;        // once
    g_sa_left_fired++;
    g_sa_left_r = sa_fault(g_sa_left_rival, g_sa_left_va, true);
}

void test_shared_anon_node_leftovers_refunded(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    s64 va = sys_mmap_anon_core(p, (u64)SA_DEEP_PAGES * PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true);
    u64 sva = va > 0 ? (u64)va : 0;
    struct Burrow *sb = sva ? sa_burrow(p, sva) : NULL;
    const bool pfl = sa_floor(p->as);
    struct AddrSpace *qown = NULL;
    struct AddrSpace *c = sb ? sa_fork(p, q, &qown) : NULL;
    const u32 d0 = sa_data(p->as);
    bool cfl = false;
    u32 c0 = 0, nodes = 0, rec = 0, d1 = 0, dc = 0;
    enum fault_result r = FAULT_UNHANDLED_USER;
    g_sa_left_fired = 0;
    g_sa_left_r = FAULT_UNHANDLED_USER;
    if (c) {
        cfl = sa_floor(c);
        c0 = sa_data(c);
        g_sa_left_pm    = &sb->pm;
        g_sa_left_rival = q;
        g_sa_left_va    = sva + PAGE_SIZE;
        g_pagemap_install_probe_for_test = sa_left_probe;
        r = sa_fault(p, sva, true);                     // slot 0; the child builds the path first
        g_pagemap_install_probe_for_test = NULL;
        g_sa_left_pm    = NULL;
        g_sa_left_rival = NULL;
        nodes = pagemap_node_count(&sb->pm);
        rec   = burrow_payer_charge_pages_for_test(sb);
        d1    = sa_data(p->as);
        dc    = sa_data(c);
        sa_unfloor(c, cfl);
    }
    sa_unfork(q, qown, c);
    sa_unfloor(p->as, pfl);
    sa_drop(q);
    sa_drop(p);

    TEST_ASSERT(sva != 0 && sb != NULL, "a shared mint past one leaf node");
    TEST_ASSERT(pfl, "the floor under the payer's count");
    TEST_ASSERT(c != NULL && cfl, "the fork, and the floor under the child");
    TEST_EXPECT_EQ(g_sa_left_fired, 1, "the probe ran in the first installer's window");
    TEST_EXPECT_EQ(g_sa_left_r, FAULT_HANDLED, "the child's mint built the path");
    TEST_EXPECT_EQ(r, FAULT_HANDLED, "the first installer's mint is served");
    TEST_EXPECT_EQ(nodes, 2u, "premise: one root and one leaf node, built once");
    TEST_EXPECT_EQ(rec, 4u, "the record: two pages and two nodes, the spare nodes refunded");
    TEST_EXPECT_EQ(d1, d0 + 4u, "the payer pays the record");
    TEST_EXPECT_EQ(dc, c0 + 1u, "the child paid its one leaf");
}

// SHARED-MEMORY-ACCOUNTING.md section 16, step (d): a fork's child is on its parent's account,
// so pages that the two share are paid for once, where they were allocated, whichever space
// goes first, and need no retention claim. Run by a Proc with an account of its own, because
// a page's sponsor is the account of the thread that faults it.
static struct MemoryAccount *volatile g_sa_payer;
static const char *volatile g_sa_error;
static void sa_one_account(void *arg) {
    (void)arg;
    const char *error = NULL;
    struct MemoryAccount *a = g_sa_payer;
    test_proc_adopt(current_thread()->proc, a);
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    struct AddrSpace *qown = NULL, *c = NULL;
    // The two empty spaces have tables of their own, which stay to the end.
    u64 va = p && q ? sa_map(p, true) : 0, before = account_used(a, CLASS_ALLOC);
    if (!va || sa_fault(p, va, true) != FAULT_HANDLED || sa_fault(p, va + PAGE_SIZE, true) != FAULT_HANDLED)
        error = "two shared pages";
    u64 two = account_used(a, CLASS_ALLOC);
    if (!error && two < before + 2u) error = "on the account of who faulted them";
    if (!error && !(c = sa_fork(p, q, &qown))) error = "a fork";
    u64 forked = account_used(a, CLASS_ALLOC);
    if (!error && forked - two >= 2u) error = "costs its tables and not the pages again";
    if (!error && (sa_fault(q, va, true) != FAULT_HANDLED || sa_burrow(q, va) != sa_burrow(p, va)))
        error = "the child writes the same page";
    if (!error && account_used(a, CLASS_RETAIN) != 0u) error = "with nothing claimed";
    struct Burrow *b = error ? NULL : sa_burrow(q, va);
    sa_drop(p);
    if (!error && (pagemap_resident(&b->pm) != 2u || account_used(a, CLASS_ALLOC) < 2u))
        error = "the parent's end leaves them, and their price";
    if (q) {
        if (c) sa_unfork(q, qown, c);
        sa_drop(q);
    }
    g_sa_error = error;
    exits(error ? error : "ok");
}
void test_shared_anon_one_account_pays_for_a_fork(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    g_sa_payer = a;
    g_sa_error = "it never ran";
    int status = -1, pid = rfork(RFPROC, sa_one_account, NULL);
    bool ended = pid > 0 && wait_pid(&status) == pid;
    u64 left = account_used(a, CLASS_ALLOC);
    account_unref(a);
    TEST_ASSERT(ended, "a Proc of its own");
    TEST_ASSERT(g_sa_error == NULL, g_sa_error);
    TEST_EXPECT_EQ(left, 0u, "and the last space gives everything back");
}

// A hand-over costs a fault the same however many pages the new payer has mapped and into
// however many pieces it has cut its view: it walks neither the mappings nor the page
// tables. It refunds every leaf, those of the pieces with them, and leaves each mapped.
#define SA_HELD   1100u
#define SA_CUTS   1024u
#define SA_WIDE   (SA_HELD + SA_CUTS + 8u)
void test_shared_anon_hand_over_in_one_step(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) { sa_drop(q); sa_drop(p); TEST_ASSERT(false, "proc_alloc"); }
    s64 at = sys_mmap_anon_core(p, (u64)SA_WIDE * PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true);
    const u64 va = at > 0 ? (u64)at : 0, cuts = va + SA_HELD * PAGE_SIZE;
    bool ok = va != 0;
    for (u32 i = 0; ok && i < SA_HELD; i++) ok = sa_fault(p, va + i * PAGE_SIZE, true) == FAULT_HANDLED;
    struct AddrSpace *qown = NULL, *c = ok ? sa_fork(p, q, &qown) : NULL;
    ok = ok && c;
    bool floored = false, all_payer = true, mapped = true, handed = false;
    u32 c0 = 0, hits = 0, then = 0, record = 0, pieces = 0, out = 0;
    u64 steps = 0, walks = 0;
    if (ok) {
        floored = sa_floor(c);
        c0 = sa_data(c);
        for (u32 i = 0; ok && i < SA_HELD; i++) ok = sa_fault(q, va + i * PAGE_SIZE, false) == FAULT_HANDLED;
        for (u32 i = SA_CUTS; ok && i > 0; i -= 2)
            ok = burrow_protect(q, cuts + (i - 1) * PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ, false) == 0;
        // Of what it holds: a page in a piece of its own, and ten that are unmapped.
        ok = ok && burrow_protect(q, va + 20 * PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ, false) == 0 &&
             sa_fault(q, va + 20 * PAGE_SIZE, false) == FAULT_HANDLED &&
             burrow_detach_range(q, va + 30 * PAGE_SIZE, 10 * PAGE_SIZE) == 0;
        hits = sa_data(c) - c0;
        struct Burrow *b = sa_burrow(q, va);
        sa_drop(p);                                     // the payer dies
        p = NULL;
        steps = vma_scan_steps();
        walks = mmu_root_walks();
        ok = ok && sa_fault(q, va + (SA_WIDE - 1u) * PAGE_SIZE, true) == FAULT_HANDLED;
        steps = vma_scan_steps() - steps;
        walks = mmu_root_walks() - walks;
        then   = sa_data(c) - c0;
        record = b ? burrow_payer_charge_pages_for_test(b) : 0;
        handed = b && burrow_payer_for_test(b) == c;
        for (struct Vma *v = c->vmas; v; v = v->next) {
            pieces++;
            all_payer = all_payer && vma_pays(v);
        }
        for (u32 i = 0; i < SA_HELD; i++)
            mapped = mapped && !sa_leaf(c->pgtable_root, va + i * PAGE_SIZE) == (i >= 30 && i < 40);
        ok  = ok && burrow_detach_range(q, va, SA_HELD * PAGE_SIZE) == 0;
        out = sa_data(c) - c0;
        sa_unfloor(c, floored);
    }
    sa_unfork(q, qown, c);
    sa_drop(q);
    sa_drop(p);
    TEST_ASSERT(ok && floored && handed, "fixture: a sharer of 1100 pages takes the record over");
    TEST_EXPECT_EQ(hits, SA_HELD - 10u, "it paid for each leaf it had");
    TEST_ASSERT(pieces > SA_CUTS, "fixture: its view is in more than 1024 pieces");
    TEST_EXPECT_EQ(steps, 0ull, "the hand-over goes through no mapping");
    TEST_EXPECT_EQ(walks, 0ull, "and through no page table");
    TEST_ASSERT(all_payer, "every piece is a payer's");
    TEST_ASSERT(mapped, "every page stays mapped");
    TEST_EXPECT_EQ(then, record, "it pays the record, and for no leaf");
    TEST_EXPECT_EQ(out, record, "nor is one refunded again when it goes");
}

// The dead mapping's record is back in the budget before the hold ends, whoever frees the
// memory afterwards.
void test_shared_anon_the_budget_is_back_in_the_hold(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 sva = sa_map(p, true);
    enum fault_result r = sva ? sa_fault(p, sva, true) : FAULT_UNHANDLED_USER;
    const u32 paid = sa_data(p->as);
    struct vma_dead dead = { 0 };
    spin_lock(&p->as->lock);
    int rc = vma_detach_range_in(p->as, true, p, sva, SA_LEN, 0, &dead);
    const u32 then = sa_data(p->as);
    spin_unlock(&p->as->lock);
    const bool had = dead.burrows != NULL;
    vma_dead_finish(&dead);
    const u32 after = sa_data(p->as);
    sa_drop(p);
    TEST_ASSERT(r == FAULT_HANDLED && rc == 0 && had && paid > 0, "fixture: a touched shared mapping goes");
    TEST_EXPECT_EQ(then, 0u, "nothing is paid for any more, though the memory is still to be freed");
    TEST_EXPECT_EQ(after, 0u, "and the free takes no second refund");
}

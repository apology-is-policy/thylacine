// LINEAGE L-1: struct AddrSpace lifecycle tests.
//
//   addrspace.alloc_shape
//     A fresh AddrSpace has ref 1, a real page table, an empty VMA list, an
//     unassigned ASID context and zeroed I-32 axes.
//
//   addrspace.refcount
//     ref/unref balance: the object survives while a second reference is held
//     and frees only on the last drop. (At L-1 nothing in the tree shares an
//     address space -- this pins the mechanism L-3's RFMEM and L-5's fork use.)
//
//   addrspace.kproc_has_none
//     kproc has NO address space. This is the equivalence the whole refactor
//     rests on: `as == NULL` replaced the old `pgtable_root == 0` test, so if
//     kproc ever acquired one, every kernel-Proc gate in the tree would start
//     answering the wrong question.
//
//   addrspace.charge_helpers_refuse_without_as
//     The I-32 charge helpers refuse (and the uncharges no-op) on a Proc with
//     no address space, instead of dereferencing NULL. The reachable readers of
//     this property are the Proc-table walkers -- `/ctl/procs` and `/proc/<pid>`
//     walk a tree whose ROOT is kproc -- and the boot itself proves it: removing
//     the guard in devctl.c makes the kernel extinct during boot with an
//     unhandled translation fault at 0x20, which is page_count's offset in
//     struct AddrSpace.

// LINEAGE L-3 adds:
//
//   addrspace.share_drains_at_last_ref
//     THE I-44 claim, and the reason the drain moved out of proc_free: a
//     non-final unref must leave the mappings alone, and the final one must
//     take them. Draining at a Proc's death and draining at the last reference
//     were the same event only while nothing shared.
//
//   addrspace.proc_alloc_in_shares
//     proc_alloc_in(as, proc_default_page_budget()) gives the Proc that exact space and takes a reference,
//     so the Proc's later death drops a reference rather than the space. This
//     is the mechanism rfork(RFPROC|RFMEM) is built from.
//
//   proc.rfork_rfmem_refuses_without_addrspace
//     RFMEM from a Proc with no address space is refused rather than silently
//     downgraded to a private one -- driven through the real rfork.
//
// NOT covered here, deliberately: a SUCCESSFUL rfork(RFPROC|RFMEM) end to end.
// The only Proc a kernel test runs on is kproc, which has no address space by
// construction (addrspace.kproc_has_none above), and lending it one for the
// duration would make every `as == NULL` kernel-Proc gate in the tree answer
// the wrong question while a real child thread was running against it. So the
// mechanism is pinned at the two layers a kernel test CAN reach, and the
// end-to-end proof lands with the EL0 surface at L-3c -- the same split L-2a
// made, where the detached build was unit-tested and the swap needed
// /exec-probe.

#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/vdso.h>
#include <thylacine/vma.h>

// A payer's charge record, read WITHOUT settling it: the kernel has no
// stand-alone claim (AS-R9), so a test peeks under the record's leaf lock.
static u32 charge_held(struct Burrow *v, const struct AddrSpace *as) {
    spin_lock(&v->lock);
    u32 held = (v->charge_pages != 0 && v->charge_as_id == as->id) ? v->charge_pages : 0;
    spin_unlock(&v->lock);
    return held;
}

void test_addrspace_alloc_shape(void) {
    struct AddrSpace *as = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(as != NULL, "addrspace_alloc returned NULL");
    TEST_ASSERT(__atomic_load_n(&as->ref, __ATOMIC_ACQUIRE) == 1,
                "a fresh AddrSpace starts at ref 1");
    TEST_ASSERT(as->pgtable_root != 0, "a fresh AddrSpace has a page table");
    TEST_ASSERT(as->vmas == NULL, "a fresh AddrSpace has an empty VMA list");
    TEST_ASSERT(as->context_id == 0,
                "context_id starts 0 == never assigned (the rolling allocator "
                "stamps it at the first context switch, not at create)");
    TEST_ASSERT(as->page_count == 0 && as->vma_count == 0 &&
                as->shared_map_pages == 0,
                "the three I-32 axes start zeroed");
    addrspace_unref(as);
}

// A descriptor pin is not a Proc sharing the image. The last Proc still
// drains mappings; independently pinned anonymous buffers survive that drain.
static void test_addrspace_kernel_pin_lifetime(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "pin fixture Proc");
    struct AddrSpace *as = p->as;
    struct Burrow *b = burrow_create_anon(PAGE_SIZE, false);
    if (!b) {
        p->state = PROC_STATE_ZOMBIE; proc_free(p);
        TEST_ASSERT(false, "pin fixture buffer");
    }
    int rc = burrow_map_in(as, true, b, 0x40000000ull, PAGE_SIZE, VMA_PROT_RW);
    if (rc != 0) {
        burrow_unref(b); p->state = PROC_STATE_ZOMBIE; proc_free(p);
        TEST_ASSERT(false, "pin fixture mapping");
    }
    spin_lock(&as->lock);
    bool charged = addrspace_charge_pages(as, 1, false);
    spin_unlock(&as->lock);
    if (!charged) {
        burrow_unref(b); p->state = PROC_STATE_ZOMBIE; proc_free(p);
        TEST_ASSERT(false, "pin fixture page charge");
    }
    burrow_charge_record(b, p, 1);
    addrspace_pin(as);
    bool distinct = addrspace_ref_count(as) == 2 && addrspace_owner_count(as) == 1;
    proc_test_link(p);
    irq_state_t lock = proc_table_lock_acquire();
    bool sole_allowed = proc_elevation_allowed_locked(p);
    proc_table_lock_release(lock);

    struct Proc *peer = proc_alloc_in(as, proc_default_page_budget());
    bool peer_allocated = peer != NULL;
    bool shared_refused = false;
    if (peer) {
        proc_test_link(peer);
        lock = proc_table_lock_acquire();
        shared_refused = !proc_elevation_allowed_locked(p);
        proc_table_lock_release(lock);
        proc_test_unlink(peer);
        peer->state = PROC_STATE_ZOMBIE;
        proc_free(peer);
    }
    lock = proc_table_lock_acquire();
    bool sole_again = proc_elevation_allowed_locked(p);
    proc_table_lock_release(lock);
    proc_test_unlink(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    // No Proc pointer is touched after this point. Our descriptor and buffer
    // pins are independent, exactly as a pending async operation requires.
    bool descriptor_live = addrspace_ref_count(as) == 1 && addrspace_owner_count(as) == 0;
    bool mappings_gone = as->vmas == NULL && burrow_mapping_count(b) == 0;
    bool buffer_live = burrow_handle_count(b) == 1;
    struct AddrSpace *replacement = addrspace_alloc(proc_default_page_budget());
    bool wrong_payer_refused = replacement && charge_held(b, replacement) == 0;
    addrspace_unref(replacement);
    bool exact_payer = charge_held(b, as) == 1;
    // AS-R9: settle THROUGH the drop. This is the case the exact-payer form
    // exists for -- the paying Proc is gone and only an AddrSpace pin names the
    // payer -- and it is exactly the shape the old claim-drop-restore sequence
    // made racy: a sibling holder's final drop between the drop and the restore
    // left this path writing through freed storage.
    u32 before = __atomic_load_n(&as->page_count, __ATOMIC_ACQUIRE);
    u32 settled = 0;
    bool freed = burrow_unref_settled_in(b, as, &settled);
    if (settled) addrspace_uncharge_pages(as, settled);
    bool refunded = freed && settled == 1 && before >= 1 &&
        __atomic_load_n(&as->page_count, __ATOMIC_ACQUIRE) == before - 1;
    addrspace_unpin(as);
    TEST_ASSERT(wrong_payer_refused && exact_payer, "after Proc death the record names only the exact payer");
    TEST_ASSERT(refunded, "last buffer release refunds its pinned payer after Proc death");
    TEST_ASSERT(distinct, "kernel pin retains descriptor without another owner");
    TEST_ASSERT(sole_allowed && sole_again, "kernel pin does not block a sole image's elevation");
    TEST_ASSERT(peer_allocated && shared_refused, "real live Proc sharing still blocks elevation");
    TEST_ASSERT(descriptor_live, "descriptor survives the creator Proc");
    TEST_ASSERT(mappings_gone, "last owner drains mappings before final kernel unpin");
    TEST_ASSERT(buffer_live, "independent buffer pin survives last-owner mapping drain");
}

void test_addrspace_refcount(void) {
    struct AddrSpace *as = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(as != NULL, "addrspace_alloc returned NULL");

    addrspace_ref(as);
    TEST_ASSERT(__atomic_load_n(&as->ref, __ATOMIC_ACQUIRE) == 2,
                "a second reference took the count to 2");

    // The first drop must NOT free -- read a field afterwards to prove the
    // object is still live (a premature free would trip SLUB's poison or the
    // magic check on the next use).
    addrspace_unref(as);
    TEST_ASSERT(__atomic_load_n(&as->ref, __ATOMIC_ACQUIRE) == 1,
                "the non-final unref left the object live at ref 1");
    TEST_ASSERT(as->pgtable_root != 0,
                "the page table survives a non-final unref");

    addrspace_unref(as);   // last drop: destroys the page table + frees

    // NULL-safe by contract: a kernel-only Proc, or a proc_alloc rollback that
    // failed before addrspace_alloc ran, reaches proc_free with as == NULL.
    addrspace_unref(NULL);
    addrspace_unpin(NULL);
    test_addrspace_kernel_pin_lifetime();
}

void test_addrspace_share_drains_at_last_ref(void) {
    struct AddrSpace *as = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(as != NULL, "addrspace_alloc returned NULL");

    struct Burrow *b = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(b != NULL, "burrow_create_anon failed");
    int mapped_before = burrow_mapping_count(b);

    // Map into the address space directly. exempt=true: there is no Proc here
    // to ask for an I-32 verdict, and the cap is not what this test is about.
    int rc = burrow_map_in(as, true, b, 0x40000000ull, PAGE_SIZE, VMA_PROT_RW);
    TEST_EXPECT_EQ(rc, 0, "burrow_map_in should map into a bare AddrSpace");
    TEST_ASSERT(as->vmas != NULL, "precondition: the map installed a VMA");
    TEST_EXPECT_EQ(burrow_mapping_count(b), mapped_before + 1,
                   "precondition: the map took a Burrow mapping ref");

    // A second sharer -- what rfork(RFPROC|RFMEM) produces.
    addrspace_ref(as);
    TEST_EXPECT_EQ(addrspace_ref_count(as), 2, "two Procs now hold this space");

    // The first sharer dies. This MUST NOT touch the mappings: the survivor is
    // still translating through them. Pre-L-3, proc_free drained here
    // unconditionally and this is the assertion that would have failed.
    addrspace_unref(as);
    TEST_EXPECT_EQ(addrspace_ref_count(as), 1,
                   "the non-final unref left one holder");
    TEST_ASSERT(as->vmas != NULL,
                "a non-final unref must NOT drain -- the surviving sharer is "
                "still using these mappings");
    TEST_EXPECT_EQ(burrow_mapping_count(b), mapped_before + 1,
                   "and the Burrow mapping ref survives with them");

    // The last sharer dies: now the mappings are nobody's, and go.
    addrspace_unref(as);
    TEST_EXPECT_EQ(burrow_mapping_count(b), mapped_before,
                   "the LAST unref drained the VMA list and released the "
                   "Burrow mapping ref");

    burrow_unref(b);
}

static const char *private_ring_sharing_failure(void) {
    struct AddrSpace *as = addrspace_alloc(proc_default_page_budget());
    if (!as) return "private sharing AS";
    bool first = addrspace_private_begin(as);
    bool second = first && addrspace_private_begin(as);
    if (!second) {
        if (first) addrspace_private_end(as);
        addrspace_unref(as);
        return "two private rings on one owner";
    }
    u64 created = proc_total_created(), destroyed = proc_total_destroyed();
    struct Proc *blocked = proc_alloc_in(as, proc_default_page_budget());
    bool refused = blocked == NULL;
    if (blocked) { blocked->state = PROC_STATE_ZOMBIE; proc_free(blocked); }
    bool rollback = proc_total_created() - created == proc_total_destroyed() - destroyed;
    addrspace_private_end(as);
    bool still_guarded = !addrspace_try_ref(as);
    if (!still_guarded) addrspace_unref(as);
    addrspace_private_end(as);
    struct Proc *allowed = proc_alloc_in(as, proc_default_page_budget());
    bool sharing_resumed = allowed && allowed->as == as;
    bool shared_refused = !addrspace_private_begin(as);
    if (!shared_refused) addrspace_private_end(as);
    if (allowed) { allowed->state = PROC_STATE_ZOMBIE; proc_free(allowed); }
    bool exit_guard = addrspace_private_begin(as);
    addrspace_unref(as);
    // A guard is a descriptor pin, never another user mapping owner.
    bool ownerless = exit_guard && addrspace_owner_count(as) == 0 && as->vmas == NULL;
    if (exit_guard) addrspace_private_end(as);
    if (!(refused && rollback)) return "real Proc allocation refuses private sharing without leaks";
    if (!(still_guarded && sharing_resumed)) return "last retired guard releases sharing exclusion";
    if (!shared_refused) return "two real owners refuse a private ring";
    if (!ownerless) return "private retirement guard survives last owner safely";
    return NULL;
}

void test_addrspace_proc_alloc_in_shares(void) {
    const char *private_failure = private_ring_sharing_failure();
    TEST_ASSERT(private_failure == NULL, private_failure);
    struct AddrSpace *as = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(as != NULL, "addrspace_alloc returned NULL");

    struct Proc *p = proc_alloc_in(as, proc_default_page_budget());
    TEST_ASSERT(p != NULL, "proc_alloc_in returned NULL");
    TEST_ASSERT(p->as == as,
                "proc_alloc_in must adopt the space it was handed, not a copy "
                "of it -- sharing is pointer identity, not equal contents");
    TEST_EXPECT_EQ(addrspace_ref_count(as), 2,
                   "proc_alloc_in took a reference for the new Proc");

    // The Proc dies; the space does not.
    p->state = 2;   // PROC_STATE_ZOMBIE
    proc_free(p);
    TEST_EXPECT_EQ(addrspace_ref_count(as), 1,
                   "the Proc's death dropped ITS reference, leaving the space "
                   "alive for the holder that is still here");

    addrspace_unref(as);

    // The counterpart: the NULL form is the old behaviour exactly -- a fresh
    // space of its own, which is what every pre-L-3 caller wants and gets.
    struct Proc *q = proc_alloc_in(NULL, proc_default_page_budget());
    TEST_ASSERT(q != NULL, "proc_alloc_in(NULL, proc_default_page_budget()) returned NULL");
    TEST_ASSERT(q->as != NULL, "proc_alloc_in(NULL, proc_default_page_budget()) allocates a fresh space");
    TEST_EXPECT_EQ(addrspace_ref_count(q->as), 1,
                   "a fresh space is held by exactly its one Proc");
    q->state = 2;
    proc_free(q);
}

// A child that exits immediately. Only reached if the guard under test is
// GONE -- which is the point: a regression must leave something reapable
// rather than wedging the suite.
static void rfmem_spawn_thunk(void *arg) { (void)arg; exits("ok"); }

void test_proc_rfork_rfmem_refuses_without_addrspace(void) {
    struct Proc *me = kproc();
    TEST_ASSERT(me != NULL, "kproc()");
    TEST_ASSERT(me->as == NULL,
                "precondition: the Proc a kernel test runs on has no address "
                "space, which is exactly the case under test");

    // Control: RFPROC alone still spawns. Without this leg the test below would
    // also pass if rfork had broken outright, which is the shape where a green
    // assertion means nothing.
    int cpid = rfork(RFPROC, rfmem_spawn_thunk, NULL);
    TEST_ASSERT(cpid > 0, "RFPROC alone still spawns a child");
    int cst = -1;
    TEST_EXPECT_EQ(wait_pid_for(cpid, 0, &cst), cpid, "reap the control child");

    // Driven through the REAL rfork, so this pins the entry point rather than a
    // helper. The refusal lands before proc_alloc, so a pass leaves nothing to
    // reap; a REGRESSION spawns a child that shares nothing, which the pid
    // assertion below catches (and the thunk above lets exit cleanly).
    int pid = rfork(RFPROC | RFMEM, rfmem_spawn_thunk, NULL);

    // Reap BEFORE asserting, not after. TEST_ASSERT *returns* on failure, so a
    // cleanup placed below the assertion never runs on precisely the path that
    // needs it: the child would leak, an unrelated later test's reap-any would
    // collect it, and the visible symptom would be "wait_pid pid mismatch"
    // somewhere else entirely. (Found by the revert probe for this very guard,
    // which is what a probe is for -- it exercises the failure path that the
    // green run by definition never takes.)
    if (pid > 0) {
        int st = -1;
        (void)wait_pid_for(pid, 0, &st);
    }

    TEST_EXPECT_EQ(pid, -1,
                   "RFMEM from a Proc with no address space must be REFUSED, "
                   "not silently downgraded to a private space -- otherwise "
                   "'the flag worked' and 'the flag was ignored' look alike");
}

void test_addrspace_kproc_has_none(void) {
    struct Proc *kp = kproc();
    TEST_ASSERT(kp != NULL, "kproc() returned NULL");
    TEST_ASSERT(kp->as == NULL,
                "kproc must have NO address space -- `as == NULL` IS the "
                "kernel-only test that replaced `pgtable_root == 0`");
}

void test_addrspace_charge_helpers_refuse_without_as(void) {
    struct Proc *kp = kproc();
    TEST_ASSERT(kp->as == NULL, "precondition: kproc has no address space");

    // Refuse rather than deref. Refusing fails CLOSED -- a caller that somehow
    // reached here rolls back instead of charging an address space that does
    // not exist.
    TEST_ASSERT(proc_page_charge(kp, 1) == false,
                "proc_page_charge must refuse a Proc with no address space");
    TEST_ASSERT(proc_vma_charge(kp) == false,
                "proc_vma_charge must refuse a Proc with no address space");
    TEST_ASSERT(proc_shared_map_charge(kp, 1) == false,
                "proc_shared_map_charge must refuse a Proc with no address space");

    // The uncharges are void; reaching them without a fault is the assertion.
    proc_page_uncharge(kp, 1);
    proc_vma_uncharge(kp);
    proc_shared_map_uncharge(kp, 1);
}

// Every count floors at zero, so a refund past it would pass as a smaller number;
// each of the five is counted, and an exact refund is not (the control, one
// variable away). Each site is isolated: page_count stays above the refund
// where the file and table counts are the ones short.
void test_addrspace_overrefund_is_counted(void) {
    struct AddrSpace *as = addrspace_alloc(16);
    TEST_ASSERT(as != NULL, "a space");
    u64 o0 = addrspace_overrefunds();

    spin_lock(&as->lock);                     // the counter ops' stated precondition
    bool charged = addrspace_charge_pages(as, 2, false);
    addrspace_uncharge_pages(as, 2);
    bool vcharged = addrspace_charge_vma(as, false);
    addrspace_uncharge_vma(as);
    u64 exact  = addrspace_overrefunds() - o0;
    addrspace_uncharge_pages(as, 1);
    u64 pages  = addrspace_overrefunds() - o0 - exact;
    addrspace_uncharge_vma(as);
    u64 vmas   = addrspace_overrefunds() - o0 - exact - pages;
    addrspace_uncharge_shared_map(as, 1);
    u64 shared = addrspace_overrefunds() - o0 - exact - pages - vmas;
    bool two   = addrspace_charge_pages(as, 2, false);
    addrspace_uncharge_file(as, 1);           // page_count 2 -> 1; file_pages short
    u64 file   = addrspace_overrefunds() - o0 - exact - pages - vmas - shared;
    addrspace_uncharge_table(as);             // page_count 1 -> 0; pgtable_pages short
    u64 table  = addrspace_overrefunds() - o0 - exact - pages - vmas - shared - file;
    u32 pc = as->page_count, vc = as->vma_count, sm = as->shared_map_pages;
    u32 fp = as->file_pages, pt = as->pgtable_pages;
    spin_unlock(&as->lock);
    u64 all = addrspace_overrefunds() - o0;
    addrspace_overrefunds_forgive_for_test(all < 5u ? all : 5u);   // the five it made
    addrspace_unref(as);

    TEST_ASSERT(charged && vcharged && two, "the charges land under the budget");
    TEST_EXPECT_EQ(exact, 0u, "an exact refund is not counted");
    TEST_EXPECT_EQ(pages, 1u, "page_count refunded past zero is counted");
    TEST_EXPECT_EQ(vmas, 1u, "vma_count refunded past zero is counted");
    TEST_EXPECT_EQ(shared, 1u, "shared_map_pages refunded past zero is counted");
    TEST_EXPECT_EQ(file, 1u, "file_pages refunded past zero is counted (page_count covered it)");
    TEST_EXPECT_EQ(table, 1u, "pgtable_pages refunded past zero is counted (page_count covered it)");
    TEST_EXPECT_EQ(pc + vc + sm + fp + pt, 0u, "every count still floors at zero");
}

// One eager block, and the spaces that paid for it.
#define BK_PAGES 5u                     // the buddy gives 8
#define BK_CLOCK 0x50000000ull
#define BK_GUEST 0x60000000ull

// What `as` pays for, its page tables apart: they come and go with the leaves.
static u32 bk_count(struct AddrSpace *as) {
    return as ? __atomic_load_n(&as->page_count, __ATOMIC_ACQUIRE) -
                __atomic_load_n(&as->pgtable_pages, __ATOMIC_ACQUIRE) : 0;
}

// What `as` is given back when it detaches `pages` pages at `va`.
static u32 bk_back(struct AddrSpace *as, u64 va, u32 pages) {
    struct vma_dead dead = { 0 };
    const u32 before = bk_count(as);
    spin_lock(&as->lock);
    const int rc = vma_detach_range_in(as, false, current_thread()->proc, va,
                                       (u64)pages * PAGE_SIZE, 0, &dead);
    spin_unlock(&as->lock);
    vma_dead_finish(&dead);
    return rc == 0 ? before - bk_count(as) : 0xffffffffu;
}

// A block as SYS_BURROW_ATTACH makes it, cut into pages 0, 1 and 2 to 4. `sealed`: never to
// be written again, so a fork shares it.
static struct Burrow *bk_attach(struct Proc *p, bool sealed, u64 *va) {
    const s64 at = sys_burrow_attach_for_proc(p, (u64)BK_PAGES * PAGE_SIZE);
    if (at <= 0) return NULL;
    *va = (u64)at;
    if (sealed && burrow_protect_in(p->as, false, *va, (u64)BK_PAGES * PAGE_SIZE,
                                    VMA_PROT_READ, true) != 0) return NULL;
    if (burrow_protect_in(p->as, false, *va + PAGE_SIZE, PAGE_SIZE,
                          sealed ? 0u : VMA_PROT_READ, false) != 0) return NULL;
    struct Vma *v = vma_lookup(p, *va);
    return v && v->vaddr_end == *va + PAGE_SIZE ? v->burrow : NULL;
}

// Whoever paid for a block, an attach or a fork's child, has it back when its last mapping of
// it goes: not with an earlier piece, once with several, whoever maps the block besides. Who
// attached it waits for a handle, which may be his own ring's; a child's is never its own.
void test_addrspace_a_block_goes_back_with_the_last_mapping(void) {
    const u32 block = (u32)burrow_backing_pages((size_t)BK_PAGES * PAGE_SIZE);
    const u64 o0 = addrspace_overrefunds();
    struct AddrSpace *kid[6] = { NULL, NULL, NULL, NULL, NULL, NULL };
    u64 va = 0;
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    TEST_ASSERT(p != NULL && q != NULL && vdso_clock_burrow() != NULL, "two Procs, and the clock page");
    struct Burrow *b = bk_attach(p, true, &va);
    bool ok = b && burrow_map(p, vdso_clock_burrow(), BK_CLOCK, PAGE_SIZE, VMA_PROT_READ) == 0;
    for (u32 i = 0; i < 4u && ok; i++) ok = (kid[i] = addrspace_clone(p->as, false)) != NULL;
    u32 paid = 0, head = 1, inside = 1, clock = 1, mid = 1, tail = 0, once = 0, held = 0;
    u32 mine = 0, first = 1, all = 0, kept = 0, grown = 0, kids = 0, grand1 = 1, grand = 0, holed = 0;
    if (ok) {
        paid   = bk_count(kid[0]);
        head   = bk_back(kid[0], va, 1);
        mid    = bk_back(kid[0], va + PAGE_SIZE, 2);
        clock  = bk_back(kid[0], BK_CLOCK, 1);
        tail   = bk_back(kid[0], va + 3u * PAGE_SIZE, 2);
        inside = bk_back(kid[1], va + 3u * PAGE_SIZE, 1);
        kid[5] = addrspace_clone(kid[1], false);
        holed  = kid[5] ? bk_count(kid[5]) : 0;
        once   = bk_back(kid[1], va, BK_PAGES);
        burrow_ref(b);
        held   = bk_back(kid[2], va, BK_PAGES);
        burrow_unref(b);
        mine   = bk_count(p->as);
        first  = bk_back(p->as, va, 1);
        all    = bk_back(p->as, va, BK_PAGES);
        kept   = bk_count(kid[3]);
        kid[4] = addrspace_clone(kid[3], false);
        grown  = bk_count(kid[4]);
        kids   = bk_back(kid[3], va, BK_PAGES);
        grand1 = kid[4] ? bk_back(kid[4], va + PAGE_SIZE, 1) : 1;
        grand  = kid[4] ? bk_back(kid[4], va, BK_PAGES) : 0;
    }
    // A block put together again after the cuts is one mapping; and one that a handle holds.
    u64 vq = 0;
    struct Burrow *bq = bk_attach(q, false, &vq);
    u32 hole = 1, waits = 1, stays = 0;
    bool merged = false;
    if (bq) {
        merged = burrow_protect_in(q->as, false, vq + PAGE_SIZE, PAGE_SIZE, VMA_PROT_RW, false) == 0;
        struct Vma *v = vma_lookup(q, vq);
        merged = merged && v && v->vaddr_end == vq + (u64)BK_PAGES * PAGE_SIZE;
        hole   = bk_back(q->as, vq + 2u * PAGE_SIZE, 1);
        burrow_ref(bq);
        waits  = bk_back(q->as, vq, BK_PAGES);
        stays  = bk_count(q->as);
        burrow_unref(bq);
    }
    for (u32 i = 0; i < 6u; i++)
        if (kid[i]) { vma_drain_in(kid[i]); addrspace_unref(kid[i]); }
    p->state = q->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    proc_free(q);
    const u64 over = addrspace_overrefunds() - o0;

    TEST_ASSERT(ok, "a sealed block in three pieces, and four children");
    TEST_ASSERT(block > BK_PAGES && mine == block, "the parent paid for what the buddy gave");
    TEST_EXPECT_EQ(paid, block, "and so did a child");
    TEST_EXPECT_EQ(head, 0u, "a piece that goes gives nothing back");
    TEST_EXPECT_EQ(mid, 0u, "nor a piece and the head of the next");
    TEST_EXPECT_EQ(clock, 0u, "nor the clock page, which is the kernel's");
    TEST_EXPECT_EQ(tail, block, "what is left of the last piece gives back the block");
    TEST_EXPECT_EQ(inside, 0u, "a page from the middle of a piece gives nothing back");
    TEST_EXPECT_EQ(holed, block, "and a child of what is left, in four pieces, pays for it once");
    TEST_EXPECT_EQ(once, block, "and all four pieces at once do, once");
    TEST_EXPECT_EQ(held, block, "though a handle holds the block, which is never a child's own");
    TEST_EXPECT_EQ(first, 0u, "the parent's first piece gives nothing back");
    TEST_EXPECT_EQ(all, block, "its last does, though a child maps the block yet");
    TEST_ASSERT(kept == block && grown == block, "which goes on paying, and so does its own child");
    TEST_ASSERT(kids == block && grand1 == 0 && grand == block, "until each has let go of all of it");
    TEST_ASSERT(bq != NULL && merged, "a second block, in one piece again");
    TEST_EXPECT_EQ(hole, 0u, "a page from its middle gives nothing back");
    TEST_ASSERT(waits == 0 && stays == block, "and who attached it pays on while a handle holds it");
    TEST_EXPECT_EQ(over, 0u, "nobody was given back what he had not paid");
}

// A region shared out is paid for as long as the sharer maps any of it.
void test_addrspace_a_region_shared_out_is_paid_for_to_the_last(void) {
    const u32 block = (u32)burrow_backing_pages((size_t)BK_PAGES * PAGE_SIZE);
    u64 va = 0;
    struct Proc *p = proc_alloc(), *guest = proc_alloc();
    TEST_ASSERT(p != NULL && guest != NULL, "two Procs");
    struct Burrow *b = bk_attach(p, false, &va);
    int shared = -1;
    if (b) {
        burrow_ref(b);                              // the share's own
        spin_lock(&guest->as->lock);
        shared = burrow_share_into(guest, b, BK_GUEST, VMA_PROT_RW);
        spin_unlock(&guest->as->lock);
    }
    int own = -1;
    if (b) {                                        // and into the sharer itself, as a guest
        spin_lock(&p->as->lock);
        own = burrow_share_into(p, b, BK_GUEST, VMA_PROT_RW);
        spin_unlock(&p->as->lock);
    }
    const u32 mine = own == 0 ? bk_back(p->as, BK_GUEST, BK_PAGES) : 1;
    const u32 one  = b ? bk_back(p->as, va + PAGE_SIZE, 1) : 1;
    const u32 rest = b ? bk_back(p->as, va, BK_PAGES) : 0;
    const u32 theirs = b ? bk_back(guest->as, BK_GUEST, BK_PAGES) : 1;
    if (b) burrow_unref(b);
    p->state = guest->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    proc_free(guest);

    TEST_ASSERT(b != NULL && shared == 0, "a block in three pieces, shared into another Proc");
    TEST_ASSERT(own == 0 && mine == 0, "a share of one's own block is a guest's, and gives nothing back");
    TEST_EXPECT_EQ(one, 0u, "a page of it that goes gives nothing back");
    TEST_EXPECT_EQ(rest, block, "the rest gives back the block, though the other maps it yet");
    TEST_EXPECT_EQ(theirs, 0u, "and the other, which paid nothing, gets nothing");
}

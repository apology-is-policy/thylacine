// #65 (invariant I-32): the per-Proc resource floor.
//
// The floor caps a non-TCB Proc's anonymous pages (SYS_BURROW_ATTACH), threads
// (SYS_THREAD_SPAWN), and direct children (rfork) so a fork/thread/memory bomb
// is bounded, not box-extincting. The TCB (PRINCIPAL_SYSTEM) is exempt, and the
// exemption is unforgeable. These tests cover the cap LOGIC (the predicate
// helpers), the counter maintenance, and a light syscall-path integration that
// hits the page cap WITHOUT allocating 256 MiB (it pre-sets page_count near the
// cap and attaches a 1-/2-page request across the boundary).
//
//   resource.exempt_only_system
//     proc_resource_exempt is true ONLY for PRINCIPAL_SYSTEM -- a real user,
//     PRINCIPAL_NONE, PRINCIPAL_INVALID, and NULL are all non-exempt.
//   resource.page_charge_caps
//     proc_page_charge refuses a non-exempt Proc over its budget (charging
//     nothing), uncharge clamps at 0, and the overflow guard refuses a wrapping
//     charge. proc_page_charge on an exempt Proc bypasses the cap.
//   resource.thread_cap_ok / resource.child_cap_ok
//     the spawn-gate predicates: non-exempt below the cap OK, at/over the cap
//     refused; exempt always OK; NULL refused (fail-closed).
//   resource.child_count_tracks_list
//     proc_link_child / proc_unlink_child keep child_count == the children-list
//     length (driven via proc_test_link / proc_test_unlink on kproc).
//   resource.page_cap_attach_enforced
//     the REAL sys_burrow_attach_for_proc path: a 2-page attach one-below-cap
//     returns -ENOMEM and allocates nothing; a 1-page attach at the boundary
//     succeeds and charges; detach uncharges; an exempt Proc bypasses the cap.

#include "test.h"

#include <thylacine/burrow.h>       // #106/#122: burrow_backing_pages + share_into
#include <thylacine/exec.h>         // #122: EXEC_USER_BURROW_BASE/TOP for the gap search
#include <thylacine/extinction.h>
#include <thylacine/notes.h>        // C3: NOTE_SIG_KILL for the claim leg
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>       // C3: thread_alloc_user + proc_thread_admit
#include <thylacine/types.h>
#include <thylacine/vma.h>          // #122: vma_find_gap + VMA_PROT_RW

#include "../include/thylacine/errno.h"
#include "../../mm/phys.h"         // C6: the thread budget's hard max is the pool's

#define A_REAL_USER 1000u

static struct Proc *res_make(u32 principal) {
    struct Proc *p = proc_alloc();
    if (!p) extinction("test_resource: proc_alloc failed");
    p->principal_id = principal;       // immutable-on-running; safe to set on a
                                       // detached test Proc before any use.
    return p;
}

static void res_drop(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

static void res_child_thunk(void *arg) { (void)arg; exits("ok"); }

void test_resource_exempt_only_system(void) {
    struct Proc *sys  = res_make((u32)PRINCIPAL_SYSTEM);
    struct Proc *user = res_make(A_REAL_USER);
    struct Proc *none = res_make((u32)PRINCIPAL_NONE);
    struct Proc *inv  = res_make((u32)PRINCIPAL_INVALID);

    TEST_ASSERT(proc_resource_exempt(sys),   "PRINCIPAL_SYSTEM must be exempt");
    TEST_ASSERT(!proc_resource_exempt(user), "a real user must NOT be exempt");
    TEST_ASSERT(!proc_resource_exempt(none), "PRINCIPAL_NONE must NOT be exempt");
    TEST_ASSERT(!proc_resource_exempt(inv),  "PRINCIPAL_INVALID must NOT be exempt");
    TEST_ASSERT(!proc_resource_exempt(NULL), "NULL must be non-exempt (fail-closed)");

    res_drop(sys); res_drop(user); res_drop(none); res_drop(inv);
}

void test_resource_page_charge_caps(void) {
    // B-1a': the default budget is the user pool, which every other live
    // address space also draws on, so the cap is exercised on a NARROWED
    // budget (the parent-narrowing shape): "to the cap" is then a figure this
    // Proc alone controls. proc_page_charge only moves the COUNTER -- no real
    // allocation.
    const u32 CAP = 4096u;
    struct Proc *p = proc_alloc_in(NULL, CAP);
    if (!p) extinction("test_resource: proc_alloc_in(narrowed) failed");
    p->principal_id = A_REAL_USER;            // non-exempt
    TEST_EXPECT_EQ(p->as->page_budget, CAP, "the narrowed cap reached the space");

    // Charge exactly to the cap, then one more must be refused (charging nothing).
    TEST_ASSERT(proc_page_charge(p, CAP), "charge to the cap must succeed");
    TEST_EXPECT_EQ(p->as->page_count, CAP, "page_count == cap after full charge");
    TEST_ASSERT(!proc_page_charge(p, 1u), "charge past the cap must be refused");
    TEST_EXPECT_EQ(p->as->page_count, CAP, "a refused charge charges nothing");

    // Uncharge, then re-charge the freed pages.
    proc_page_uncharge(p, 100u);
    TEST_EXPECT_EQ(p->as->page_count, CAP - 100u, "uncharge 100");
    TEST_ASSERT(proc_page_charge(p, 100u), "re-charge the freed 100 pages");
    TEST_EXPECT_EQ(p->as->page_count, CAP, "back at the cap");

    // Uncharge everything, then an over-uncharge clamps at 0 (no underflow).
    proc_page_uncharge(p, CAP);
    TEST_EXPECT_EQ(p->as->page_count, 0u, "full uncharge -> 0");
    u64 o0 = addrspace_overrefunds();
    proc_page_uncharge(p, 50u);
    u64 over = addrspace_overrefunds() - o0;
    addrspace_overrefunds_forgive_for_test(over < 1u ? over : 1u);
    TEST_EXPECT_EQ(p->as->page_count, 0u, "over-uncharge clamps at 0 (no underflow)");
    TEST_EXPECT_EQ(over, 1u, "and the over-uncharge is counted");

    // Overflow guard: a charge whose sum would wrap u32 is refused even though
    // it is "under the cap" arithmetic-wise after wrap.
    TEST_ASSERT(proc_page_charge(p, 1u), "charge 1");
    TEST_ASSERT(!proc_page_charge(p, 0xFFFFFFFFu), "overflowing charge refused");
    TEST_EXPECT_EQ(p->as->page_count, 1u, "the overflowing charge charged nothing");

    // Exempt Procs bypass the cap entirely (the same narrowed cap, so the
    // bypass is what the second charge proves).
    struct Proc *sys = proc_alloc_in(NULL, CAP);
    if (!sys) extinction("test_resource: proc_alloc_in(narrowed, system) failed");
    sys->principal_id = (u32)PRINCIPAL_SYSTEM;
    TEST_ASSERT(proc_page_charge(sys, CAP), "exempt charge to cap");
    TEST_ASSERT(proc_page_charge(sys, CAP), "exempt charge PAST the cap");
    TEST_EXPECT_EQ(sys->as->page_count, 2u * CAP, "exempt is unbounded by the cap");
    proc_page_uncharge(sys, 2u * CAP);        // hand the pool's count back

    res_drop(p); res_drop(sys);
}

// CL-5: page_peak is the high-water mark of page_count -- the number the F4
// budget is sized against, and the one thing a poller structurally cannot
// measure on a short-lived process. It must rise with the peak, NEVER fall on
// an uncharge (that is what makes a post-mortem read of a ZOMBIE exact), and a
// REFUSED charge must not move it (it charged nothing).
void test_resource_page_peak_high_water(void) {
    struct Proc *p = res_make(A_REAL_USER);
    TEST_EXPECT_EQ(p->as->page_peak, 0u, "a fresh Proc has no peak");

    TEST_ASSERT(proc_page_charge(p, 100u), "charge 100");
    TEST_EXPECT_EQ(p->as->page_peak, 100u, "peak tracks the first charge");

    TEST_ASSERT(proc_page_charge(p, 50u), "charge 50 more");
    TEST_EXPECT_EQ(p->as->page_peak, 150u, "peak follows page_count up");

    // The load-bearing property: releasing memory does NOT lower the peak.
    proc_page_uncharge(p, 140u);
    TEST_EXPECT_EQ(p->as->page_count, 10u, "uncharge lowered the live count");
    TEST_EXPECT_EQ(p->as->page_peak, 150u, "peak does NOT follow page_count down");

    // A re-charge below the previous peak leaves the peak alone.
    TEST_ASSERT(proc_page_charge(p, 20u), "charge back up to 30");
    TEST_EXPECT_EQ(p->as->page_count, 30u, "live count 30");
    TEST_EXPECT_EQ(p->as->page_peak, 150u, "peak unchanged below the high-water");

    // ...and one that exceeds it raises it.
    TEST_ASSERT(proc_page_charge(p, 200u), "charge past the old peak");
    TEST_EXPECT_EQ(p->as->page_peak, 230u, "peak rises past the old high-water");

    // A REFUSED charge charges nothing, so it must not move the peak either --
    // otherwise a Proc that merely ASKED for the cap would report having used it.
    u32 before = p->as->page_peak;
    TEST_ASSERT(!proc_page_charge(p, p->as->page_budget), "over-cap charge refused");
    TEST_EXPECT_EQ(p->as->page_peak, before, "a refused charge does not move the peak");
    TEST_ASSERT(!proc_page_charge(p, 0xFFFFFFFFu), "overflowing charge refused");
    TEST_EXPECT_EQ(p->as->page_peak, before, "a refused overflow does not move the peak");

    res_drop(p);
}

// CL-5: the spawn-time budget resolver -- the single authority decision.
// Rules: 0 inherits; <= the parent's own budget needs no authority (monotonic
// reduction, the I-2 shape); above it needs PROC_FLAG_MAY_RAISE_PAGE_BUDGET;
// over the hard maximum is refused for EVERYONE. B-1a': the default AND the
// hard maximum are the user pool (free RAM minus the reserve), so a fresh Proc
// already carries the maximum and the authority path is exercised from a
// NARROWED parent, which is the only parent a raise can matter to.
void test_resource_spawn_budget_resolve(void) {
    const u32 hard = proc_page_budget_hard_max();
    const u32 dflt = proc_default_page_budget();
    TEST_ASSERT(hard != 0 && dflt == hard, "the default budget IS the hard maximum (the pool)");

    struct Proc *plain = res_make(A_REAL_USER);      // no raise authority
    TEST_EXPECT_EQ(plain->page_budget, dflt,
                   "a fresh Proc carries the default budget");
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(plain, 0u), dflt,
                   "0 inherits the parent's budget");
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(plain, hard), hard,
                   "exactly the maximum needs no authority when the parent holds it");

    // A NARROWED parent: the authority decision has room to bite, on a small machine too.
    const u32 NARROW = hard / 2u;
    struct Proc *narrow = proc_alloc_in(NULL, NARROW);
    if (!narrow) extinction("test_resource: proc_alloc_in(narrow) failed");
    narrow->principal_id = A_REAL_USER;

    // 0 == inherit. This is the compatibility contract: every pre-CL-5 caller
    // zero-fills sys_spawn_args, so it MUST resolve to the parent's budget.
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(narrow, 0u), NARROW,
                   "0 inherits the parent's budget");

    // Reduction is always allowed -- a free sandboxing primitive.
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(narrow, 1024u), 1024u,
                   "a smaller budget needs no authority");
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(narrow, NARROW), NARROW,
                   "exactly the parent's budget needs no authority");

    // A RAISE without authority is refused (0 == refuse the spawn).
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(narrow, NARROW + 1u), 0u,
                   "raising without authority is refused");

    // With the flag, the raise is granted...
    struct Proc *raiser = proc_alloc_in(NULL, NARROW);
    if (!raiser) extinction("test_resource: proc_alloc_in(raiser) failed");
    raiser->principal_id = A_REAL_USER;
    proc_mark_may_raise_page_budget(raiser);
    TEST_ASSERT(proc_may_raise_page_budget(raiser), "the raise flag reads back");
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(raiser, NARROW + 1u), NARROW + 1u,
                   "an authorized raise past the parent's own budget");
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(raiser, hard), hard,
                   "an authorized raise to the hard maximum");

    // ...but NEVER past the hard maximum, flag or not: no Proc can be granted
    // more than the machine has.
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(raiser, hard + 1u), 0u,
                   "even an authorized raise cannot exceed the hard maximum");
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(plain, 0xFFFFFFFFu), 0u,
                   "a wild budget is refused, not clamped");

    // Fail-closed on a NULL parent.
    TEST_EXPECT_EQ(proc_spawn_budget_resolve(NULL, 0u), 0u,
                   "NULL parent is refused (fail-closed)");

    res_drop(plain); res_drop(narrow); res_drop(raiser);
}

// CL-5: the measurement that motivated the budget mechanism, pinned as a
// test. The clade gate measured a 1959-byte template-heavy C++ TU at 64066
// pages (250 MiB) through cc1 -- see the CL-5 probe in usr/joey/joey.c -- and a
// real project TU projects to 500-650 MiB, which did not fit the old 256 MiB
// default. B-1a' (ARCH 6.5 "Capacity"): the default is the user pool, RAM
// minus the reserve, so BOTH fit it now, and the narrowing half of the
// mechanism (a parent's cap reaching the child's space) is what remains to
// prove. Note the gate runs cc1 as PRINCIPAL_SYSTEM (joey's child), which is
// resource-EXEMPT, so that boot never consults a budget at all.
#define CL5_MEASURED_CC1_PEAK_PAGES 64066u

void test_resource_measured_compile_needs_raise(void) {
    struct Proc *p = res_make(A_REAL_USER);          // NOT exempt -- a real user

    // A REAL project TU is larger than the measured stressor of 1959 bytes:
    // DAGCombiner.cpp is 1.2 MB and measured 735 MiB RSS on the host, ~500-650
    // MiB of device anon at the measured 0.70 anon fraction; 2x the stressor is
    // the conservative bottom of that range. Under the old 256 MiB default this
    // was the refusal that motivated CL-5's raise authority.
    const u32 real_tu = CL5_MEASURED_CC1_PEAK_PAGES * 2u;   // ~500 MiB

    // The default is the pool, and the pool is most of the machine (a 2 GiB
    // guest: some 1640 MiB), so both fit from 1 GiB of RAM on. A smaller machine
    // gives what it has and refuses the rest.
    const u32 pool = proc_default_page_budget();
    TEST_ASSERT(real_tu <= pool || phys_total_pages() < (1ull << 30) / PAGE_SIZE,
                "a real TU fits the default budget of a machine with 1 GiB");
    for (u32 k = 1u; k <= 2u; k++) {
        const u32 want = CL5_MEASURED_CC1_PEAK_PAGES * k, peak = p->as->page_peak;
        const bool fits = want <= pool;
        TEST_EXPECT_EQ(proc_page_charge(p, want), fits,
                       "the default budget gives what the pool has, and no more");
        TEST_EXPECT_EQ(p->as->page_count, fits ? want : 0u, "the charge committed in full, or not at all");
        TEST_EXPECT_EQ(p->as->page_peak, fits ? want : peak,
                       "the high-water recorded the measured peak, and no refusal");
        if (fits) proc_page_uncharge(p, want);
    }

    // ...and for a Proc CREATED with an explicit budget the SEEDING path is
    // what carries it -- driven through proc_alloc_in's page_budget parameter
    // (what rfork hands the parent's authorization to) rather than by writing
    // p->page_budget.
    //
    // I-32 (A) makes that distinction load-bearing: Proc.page_budget is the
    // AUTHORIZATION, AddrSpace.page_budget is the cap addrspace_charge_pages
    // actually reads, and the space is seeded from the authorization AT
    // CREATION. So a mid-life write to the Proc field models no reachable
    // state and charges against the stale default. Writing BOTH fields would
    // make this test pass while leaving the production path broken -- which is
    // precisely the state this test caught after the L-1 extraction.
    u32 raised = real_tu + 32768u;                   // +128 MiB of headroom
    struct Proc *big = proc_alloc_in(NULL, raised);
    if (!big) extinction("test_resource: proc_alloc_in(raised) failed");
    big->principal_id = A_REAL_USER;                 // NOT exempt
    TEST_EXPECT_EQ(big->as->page_budget, raised,
                   "creation seeds the ENFORCED cap, not just the authorization");
    TEST_ASSERT(proc_page_charge(big, real_tu),
                "a real project TU fits a raised budget");
    TEST_EXPECT_EQ(big->as->page_count, real_tu, "the raised charge committed in full");
    res_drop(big);

    // The converse, and the half with teeth: a NARROWED authorization must
    // reach the space too, or a restricted parent's child silently runs with
    // the full default. Same seeding path, opposite direction.
    struct Proc *small = proc_alloc_in(NULL, 64u);
    if (!small) extinction("test_resource: proc_alloc_in(narrow) failed");
    small->principal_id = A_REAL_USER;
    TEST_EXPECT_EQ(small->as->page_budget, 64u, "a narrowed cap reaches the space");
    TEST_ASSERT(!proc_page_charge(small, 65u),
                "a charge above the narrowed cap is refused");
    TEST_ASSERT(proc_page_charge(small, 64u), "a charge at the narrowed cap fits");
    res_drop(small);

    // The TCB is exempt regardless of budget -- which is exactly why the clade
    // gate's own clang++ (spawned by joey, PRINCIPAL_SYSTEM) does not hit this.
    struct Proc *sys = res_make((u32)PRINCIPAL_SYSTEM);
    sys->page_budget = 1u;                            // absurdly small
    TEST_ASSERT(proc_page_charge(sys, CL5_MEASURED_CC1_PEAK_PAGES),
                "PRINCIPAL_SYSTEM ignores the budget entirely");

    res_drop(p); res_drop(sys);
}

// The cap reads the live count (ARCH 7.3.2, vote 7); the counts are set at the
// boundary without that many real threads, and both are zeroed for proc_free.
void test_resource_thread_cap_ok(void) {
    struct Proc *p = res_make(A_REAL_USER);   // non-exempt

    // The budget a Proc is born with (ARCH 7.3.5): 4096, or fewer if the pool
    // cannot hold that many threads.
    const u32 max = proc_thread_budget_hard_max();
    TEST_EXPECT_EQ(p->thread_budget,
                   max < PROC_THREAD_BUDGET_DEFAULT ? max : PROC_THREAD_BUDGET_DEFAULT,
                   "a Proc is seeded with min(4096, the hard max)");
    TEST_EXPECT_EQ(max, capacity_pool_pages() / THREAD_POOL_PAGES,
                   "the hard max is as many threads as the pool holds");
    const int cap = (int)p->thread_budget;

    p->thread_count = p->live_threads = cap - 1;
    TEST_ASSERT(proc_thread_cap_ok(p), "below the thread cap -> ok");
    p->thread_count = p->live_threads = cap;
    TEST_ASSERT(!proc_thread_cap_ok(p), "at the thread cap -> refused");
    p->thread_count = p->live_threads = cap + 5;
    TEST_ASSERT(!proc_thread_cap_ok(p), "over the thread cap -> refused");
    // Exited threads awaiting their reapers stay on the list but do not count.
    p->thread_count = cap + 3;
    p->live_threads = cap - 1;
    TEST_ASSERT(proc_thread_cap_ok(p), "exited threads not yet freed are not charged");
    // The cap is the Proc's own budget, read at each decision.
    p->thread_budget = 7u;
    p->thread_count = p->live_threads = 6;
    TEST_ASSERT(proc_thread_cap_ok(p), "below a lowered budget -> ok");
    p->thread_count = p->live_threads = 7;
    TEST_ASSERT(!proc_thread_cap_ok(p), "at a lowered budget -> refused");

    struct Proc *sys = res_make((u32)PRINCIPAL_SYSTEM);
    sys->thread_count = sys->live_threads = (int)sys->thread_budget + 100;
    TEST_ASSERT(proc_thread_cap_ok(sys), "exempt is unbounded by the thread cap");

    TEST_ASSERT(!proc_thread_cap_ok(NULL), "NULL -> refused (fail-closed)");

    p->thread_count = p->live_threads = 0;
    sys->thread_count = sys->live_threads = 0;
    res_drop(p); res_drop(sys);
}

// The admit decides the cap and the claim in the hold that links (ARCH 7.3.1,
// thread_reap.tla CapExact / NoAdmitAfterClaim). Each leg replays a race in
// sequence: spawn A's lockless pre-check passes, a rival then changes the
// answer, and A's admit must refuse -- the split shape linked A on the
// pre-check's word. The rival's own admit is the positive control.
static void res_admit_free(struct Thread *t, bool admitted) {
    if (admitted) thread_free(t);
    else          thread_free_unlinked(t);
}

void test_resource_thread_admit_exact(void) {
    struct Proc *p = res_make(A_REAL_USER);   // non-exempt

    // Cap: A and B both pre-check at cap-1; B is admitted, A is refused. The
    // cap reads the live count, set at the boundary without that many threads.
    const int cap = (int)p->thread_budget;
    p->thread_count = p->live_threads = cap - 1;
    struct Thread *a = thread_alloc_user(p, 0x1000u, 0x2000u, 0u, 0u);
    struct Thread *b = thread_alloc_user(p, 0x1000u, 0x2000u, 0u, 0u);
    TEST_ASSERT(a && b, "two unlinked threads built for p");
    bool pre_a = proc_thread_cap_ok(p);
    bool pre_b = proc_thread_cap_ok(p);
    bool adm_b = proc_thread_admit(p, b);
    bool adm_a = proc_thread_admit(p, a);
    int  cap_count = p->thread_count, cap_live = p->live_threads;
    res_admit_free(a, adm_a);
    res_admit_free(b, adm_b);

    // Claim: A pre-checks no claim, a kill claims, A's admit is refused.
    p->thread_count = p->live_threads = 0;
    struct Thread *c = thread_alloc_user(p, 0x1000u, 0x2000u, 0u, 0u);
    TEST_ASSERT(c != NULL, "an unlinked thread built for p");
    bool pre_c = __atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) == NULL;
    irq_state_t s = proc_table_lock_acquire();
    proc_group_terminate(p, NOTE_SIG_KILL, "killed");
    proc_table_lock_release(s);
    bool adm_c = proc_thread_admit(p, c);
    int  claim_count = p->thread_count, claim_live = p->live_threads;
    res_admit_free(c, adm_c);

    TEST_ASSERT(pre_a && pre_b, "premise: both pre-checks passed at cap-1");
    TEST_ASSERT(adm_b, "control: the first admit at cap-1 links");
    TEST_ASSERT(!adm_a, "the second admit at the cap is refused, whatever its pre-check said");
    TEST_EXPECT_EQ(cap_count, cap, "exactly the cap is linked");
    TEST_EXPECT_EQ(cap_live, cap, "exactly the cap is counted live");
    TEST_ASSERT(pre_c, "premise: the pre-check read no claim");
    TEST_ASSERT(!adm_c, "an admit after the claim is refused, whatever its pre-check said");
    TEST_EXPECT_EQ(claim_count, 0, "nothing linked into the claimed Proc");
    TEST_EXPECT_EQ(claim_live, 0, "nothing counted live in the claimed Proc");

    p->thread_count = p->live_threads = 0;   // reset for proc_free's gate
    res_drop(p);
}

void test_resource_child_cap_ok(void) {
    struct Proc *p = res_make(A_REAL_USER);   // non-exempt

    p->child_count = PROC_CHILD_MAX - 1;
    TEST_ASSERT(proc_child_cap_ok(p), "below the child cap -> ok");
    p->child_count = PROC_CHILD_MAX;
    TEST_ASSERT(!proc_child_cap_ok(p), "at the child cap -> refused");

    struct Proc *sys = res_make((u32)PRINCIPAL_SYSTEM);
    sys->child_count = PROC_CHILD_MAX + 100;
    TEST_ASSERT(proc_child_cap_ok(sys), "exempt is unbounded by the child cap");

    TEST_ASSERT(!proc_child_cap_ok(NULL), "NULL -> refused (fail-closed)");

    p->child_count = 0; sys->child_count = 0;
    res_drop(p); res_drop(sys);
}

void test_resource_child_count_tracks_list(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u32 base = __atomic_load_n(&kproc()->child_count, __ATOMIC_ACQUIRE);
    proc_test_link(p);    // -> proc_link_child(kproc(), p): child_count++
    TEST_EXPECT_EQ(__atomic_load_n(&kproc()->child_count, __ATOMIC_ACQUIRE), base + 1u,
                   "link bumps child_count");
    proc_test_unlink(p);  // manual splice + child_count--
    TEST_EXPECT_EQ(__atomic_load_n(&kproc()->child_count, __ATOMIC_ACQUIRE), base,
                   "unlink restores child_count");

    res_drop(p);
}

// Exercises the PRODUCTION child_count maintenance through a real rfork + reap
// (proc_link_child ++ at rfork, proc_unlink_child -- at the reap) -- not just the
// test-only proc_test_unlink. The harness runs as a kproc thread, so the child
// is kproc's; kproc is exempt (the cap never fires), but the counter is
// maintained regardless. wait_pid_for(pid) reaps exactly our child, so a stray
// zombie from another test cannot perturb the delta.
void test_resource_child_count_rfork_reap(void) {
    struct Proc *kp = kproc();
    u32 base = __atomic_load_n(&kp->child_count, __ATOMIC_ACQUIRE);

    int pid = rfork(RFPROC, res_child_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork failed");
    TEST_EXPECT_EQ(__atomic_load_n(&kp->child_count, __ATOMIC_ACQUIRE), base + 1u,
                   "rfork bumps kproc child_count (proc_link_child)");

    int st = -1;
    int reaped = wait_pid_for(pid, 0, &st);
    TEST_EXPECT_EQ(reaped, pid, "reap the rforked child by pid");
    TEST_EXPECT_EQ(__atomic_load_n(&kp->child_count, __ATOMIC_ACQUIRE), base,
                   "reap restores child_count (proc_unlink_child)");
}

void test_resource_page_cap_attach_enforced(void) {
    struct Proc *p = res_make((u32)PRINCIPAL_INVALID);   // non-exempt (bare default)
    TEST_ASSERT(test_tables_first(p), "page tables for what follows");

    // Pre-charge one below the cap so the boundary is exercised WITHOUT a
    // budget-sized allocation (a direct store: the pool's count is untouched).
    // The 2-page attach would push to cap+1 -> refused at the cap check, which
    // precedes burrow_create_anon (nothing allocated).
    const u32 cap = p->as->page_budget;
    const u32 pc0 = __atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE);
    __atomic_store_n(&p->as->page_count, cap - 1u, __ATOMIC_RELEASE);
    s64 over = sys_burrow_attach_for_proc(p, 2u * PAGE_SIZE);
    TEST_EXPECT_EQ(over, (s64)(-T_E_NOMEM), "over-cap attach -> -ENOMEM");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), cap - 1u,
                   "an over-cap attach charges/allocates nothing");

    // A 1-page attach fits exactly (page_count + 1 == cap) -> succeeds + charges.
    s64 fit = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(fit >= 0, "the boundary-fitting attach succeeds");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), cap,
                   "the fitting attach charged 1 page");

    // Detach uncharges exactly.
    s64 d = sys_burrow_detach_for_proc(p, (u64)fit, PAGE_SIZE);
    TEST_EXPECT_EQ(d, 0L, "detach ok");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), cap - 1u,
                   "detach uncharged 1 page");

    __atomic_store_n(&p->as->page_count, pc0, __ATOMIC_RELEASE);   // the parked count, undone
    res_drop(p);

    // An exempt Proc's attach bypasses the cap in the real syscall path.
    struct Proc *sys = res_make((u32)PRINCIPAL_SYSTEM);
    TEST_ASSERT(test_tables_first(sys), "page tables for what follows");
    const u32 scap = sys->as->page_budget;
    const u32 spc0 = __atomic_load_n(&sys->as->page_count, __ATOMIC_ACQUIRE);
    __atomic_store_n(&sys->as->page_count, scap - 1u, __ATOMIC_RELEASE);
    s64 ex = sys_burrow_attach_for_proc(sys, 2u * PAGE_SIZE);
    TEST_ASSERT(ex >= 0, "exempt attach past the cap succeeds");
    TEST_EXPECT_EQ(__atomic_load_n(&sys->as->page_count, __ATOMIC_ACQUIRE), scap + 1u,
                   "exempt charged past the cap");
    (void)sys_burrow_detach_for_proc(sys, (u64)ex, 2u * PAGE_SIZE);
    __atomic_store_n(&sys->as->page_count, spc0, __ATOMIC_RELEASE);
    res_drop(sys);
}

// I-32 FOURTH axis (overcommit, ARCH section 6.5): proc_vma_charge bounds live VMAs
// at PROC_VMA_MAX -- the DoS a free SYS_BURROW_ATTACH_LAZY reservation would open.
// Mirrors the page-charge cap test (no 65536 real VMAs; pre-set vma_count near the
// boundary). proc_vma_charge requires p->as->lock in production for EXACTNESS under
// contention; this single-threaded test calls it directly (the __atomic ops are
// coherent without the lock when no peer races).
void test_resource_vma_cap(void) {
    struct Proc *p = res_make(A_REAL_USER);   // non-exempt
    const u32 vc0 = __atomic_load_n(&p->as->vma_count, __ATOMIC_ACQUIRE);

    // Boundary: charge at MAX-1 succeeds (-> MAX), the next is refused (no over-cap).
    __atomic_store_n(&p->as->vma_count, PROC_VMA_MAX - 1u, __ATOMIC_RELEASE);
    TEST_ASSERT(proc_vma_charge(p),  "charge at MAX-1 succeeds (-> MAX)");
    TEST_EXPECT_EQ(p->as->vma_count, PROC_VMA_MAX, "vma_count == cap after the boundary charge");
    TEST_ASSERT(!proc_vma_charge(p), "charge at the cap is refused");
    TEST_EXPECT_EQ(p->as->vma_count, PROC_VMA_MAX, "a refused charge charges nothing");

    // Uncharge re-opens a slot; charge then succeeds again.
    proc_vma_uncharge(p);
    TEST_EXPECT_EQ(p->as->vma_count, PROC_VMA_MAX - 1u, "uncharge re-opens a slot");
    TEST_ASSERT(proc_vma_charge(p), "charge succeeds again after uncharge");

    // Over-uncharge clamps at 0 (no underflow), and is counted.
    __atomic_store_n(&p->as->vma_count, 0u, __ATOMIC_RELEASE);
    u64 o0 = addrspace_overrefunds();
    proc_vma_uncharge(p);
    u64 over = addrspace_overrefunds() - o0;
    addrspace_overrefunds_forgive_for_test(over < 1u ? over : 1u);
    TEST_EXPECT_EQ(p->as->vma_count, 0u, "over-uncharge clamps at 0 (no underflow)");
    TEST_EXPECT_EQ(over, 1u, "and the over-uncharge is counted");

    // Saturation guard: a charge on a maxed counter is refused (no wrap).
    __atomic_store_n(&p->as->vma_count, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    TEST_ASSERT(!proc_vma_charge(p), "saturated counter refuses a charge");
    __atomic_store_n(&p->as->vma_count, vc0, __ATOMIC_RELEASE);

    // Exempt Procs (PRINCIPAL_SYSTEM) bypass the cap; the count is still maintained.
    struct Proc *sys = res_make((u32)PRINCIPAL_SYSTEM);
    const u32 svc0 = __atomic_load_n(&sys->as->vma_count, __ATOMIC_ACQUIRE);
    __atomic_store_n(&sys->as->vma_count, PROC_VMA_MAX, __ATOMIC_RELEASE);
    TEST_ASSERT(proc_vma_charge(sys), "exempt charges past the cap");
    TEST_EXPECT_EQ(sys->as->vma_count, PROC_VMA_MAX + 1u, "exempt is unbounded by the cap");
    __atomic_store_n(&sys->as->vma_count, svc0, __ATOMIC_RELEASE);

    res_drop(p); res_drop(sys);
}

// #106: the eager attach must charge what the BUDDY takes, not what was asked.
//
// Every pre-#106 test on this path used PAGE_SIZE or 2*PAGE_SIZE -- both exact
// powers of two -- so the whole suite was structurally blind to the rounding:
// the charge and the occupancy agree for precisely the sizes it exercised.
// This one attaches 3 pages, the smallest request whose buddy order rounds up,
// and asserts the charge is 4. Under the old `length / PAGE_SIZE` it is 3.
void test_resource_attach_charges_buddy_rounded(void) {
    struct Proc *p = res_make(A_REAL_USER);          // non-exempt

    // 3 pages -> order 2 -> 4 pages actually taken out of the buddy.
    const u64 kLen  = 3u * PAGE_SIZE;
    const u32 kWant = 4u;
    TEST_EXPECT_EQ((u32)burrow_backing_pages((size_t)kLen), kWant,
                   "3 pages must round to 4 (the helper agrees before we attach)");

    TEST_ASSERT(test_tables_first(p), "page tables for what follows");
    const u32 base = __atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE);
    s64 va = sys_burrow_attach_for_proc(p, kLen);
    TEST_ASSERT(va >= 0, "the 3-page attach succeeds");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), base + kWant,
                   "#106: attach charges the buddy-rounded occupancy, not length/PAGE_SIZE");

    // And the refund must MATCH -- an uncharge computed the old way would leave
    // a permanent +1 residue per attach/detach cycle, which is the same floor
    // corruption in the opposite direction.
    s64 d = sys_burrow_detach_for_proc(p, (u64)va, kLen);
    TEST_EXPECT_EQ(d, 0L, "detach ok");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), base,
                   "#106: detach refunds exactly the rounded charge (no residue)");

    res_drop(p);
}

// #106-audit F1 [P1]: SYS_BURROW_DETACH must not refund page_count when the
// unmap does not RELEASE the pages.
//
// The Loom ring is the one eager charger whose Burrow keeps a second owner
// past the VMA: loom_create holds a handle_count ref for the Loom's life. Its
// ring is mapped in the burrow-attach window and its (ring_va, ring_size) are
// handed to EL0 in loom_params, so an unprivileged Proc can detach it -- and
// pre-fix collected the full refund while the pages stayed allocated on the
// Loom's ref. Loop that over the handle table and the per-Proc floor is
// ~1.5x breached with no capability at all.
//
// This test stands the shape up WITHOUT a Loom: an ANON Burrow whose
// construction handle is deliberately RETAINED across the map, which is exactly
// the Loom's refcount posture. The pre-charge is load-bearing for the same
// reason as the #122 test below -- proc_page_uncharge clamps at 0, so
// "unchanged" is only falsifiable above 0.
//
// It covers ONE half of the pairing: the detach must not refund. The OTHER half
// -- that the drop which does free the pages settles the charge -- needs a real
// charger to pair against, so it lives in loom.{ring,regbuf}_charge_balance.
// #130 is why that split is spelled out rather than assumed: the first version
// of this test ended by STORING page_count to 0 before res_drop, and that store
// existed only because the accounting was left unbalanced at that point. A test
// whose teardown has to correct the state under test is reporting a defect, not
// cleaning up.
//
// Revert-probe: make the ANON arm refund unconditionally (drop the `freed`
// term) and the refund assert fails (page_count returns to kPre).
void test_resource_detach_retained_handle_keeps_page_count(void) {
    struct Proc *p = res_make(A_REAL_USER);          // non-exempt

    const u32 kPre = 100u;
    TEST_ASSERT(proc_page_charge(p, kPre), "pre-charge the page floor");

    // 3 pages -> the buddy rounds to 4; the charge and any refund are both
    // burrow_backing_pages(length), so a non-power-of-two also keeps this test
    // honest about the #106 unit.
    struct Burrow *v = burrow_create_anon(3u * PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon failed");
    size_t vsize = burrow_get_size(v);
    u32    vpages = (u32)burrow_backing_pages(vsize);

    spin_lock(&p->as->lock);
    u64 va;
    int gap = vma_find_gap(p, vsize, EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP, &va);
    int charged = (gap == 0) ? (proc_page_charge(p, vpages) ? 0 : -1) : -1;
    int mapped  = (charged == 0) ? burrow_map(p, v, va, vsize, VMA_PROT_RW) : -1;
    spin_unlock(&p->as->lock);
    TEST_EXPECT_EQ(gap, 0,     "found a gap for the ring stand-in");
    TEST_EXPECT_EQ(charged, 0, "charged the ring pages");
    TEST_EXPECT_EQ(mapped, 0,  "mapped the ring stand-in");
    // NOTE: no burrow_unref here -- unlike SYS_BURROW_ATTACH, we KEEP the
    // construction handle. That single difference is the whole finding.
    TEST_EXPECT_EQ(burrow_handle_count(v), 1,
                   "the stand-in retains its handle ref (the Loom's posture)");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), kPre + vpages,
                   "the ring charge landed");

    s64 d = sys_burrow_detach_for_proc(p, va, (u64)vsize);
    TEST_EXPECT_EQ(d, 0L, "detach of the ring stand-in ok");
    // The pages did NOT free (our handle still holds them), so the charge must
    // stand. A refund here is the I-32 bypass.
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), kPre + vpages,
                   "#106-F1: no refund while another owner still holds the pages");

    // Drop the retained handle. THIS is the drop that frees the pages, so this
    // is where the charge is settled -- and the test settles it exactly the way
    // a production charger does, pairing the uncharge to the freed report. (In
    // the tree that pairing lives in loom_free / loom_register_buffers; here
    // the test IS the charge's owner.) The counter must land back on kPre with
    // no manual correction.
    if (burrow_unref_freed(v))
        proc_page_uncharge(p, vpages);
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), kPre,
                   "the drop that freed the pages settled the charge exactly");

    proc_page_uncharge(p, kPre);                      // undo the scene-setting pre-charge
    res_drop(p);
}

// #122: SYS_BURROW_DETACH must not refund page_count for a VMA that charged a
// DIFFERENT axis. burrow_share_into (the SYS_WEFT_MAP substrate) charges the
// client's shared_map_pages and deliberately leaves page_count alone, but it
// places the VMA in the burrow-attach window, so the detach path sees it.
//
// The pre-charge below is LOAD-BEARING, not scene-setting: proc_page_uncharge
// clamps at 0, so on a Proc whose page_count is already 0 the spurious refund
// is invisible and this test would pass against the broken code. Starting at a
// nonzero count is what makes "unchanged" a claim that can fail.
void test_resource_detach_shared_in_keeps_page_count(void) {
    struct Proc *p = res_make(A_REAL_USER);          // non-exempt

    const u32 kPre = 100u;                            // the residue a bad refund eats into
    TEST_ASSERT(proc_page_charge(p, kPre), "pre-charge the page floor");

    // A 3-page ANON Burrow standing in for a sharer's ring. burrow_share_into
    // maps the WHOLE Burrow, so the share length is v->size.
    struct Burrow *v = burrow_create_anon(3u * PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon failed");
    size_t vsize = burrow_get_size(v);

    spin_lock(&p->as->lock);
    u64 va;
    int gap = vma_find_gap(p, vsize, EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP, &va);
    int shared = (gap == 0) ? burrow_share_into(p, v, va, VMA_PROT_RW) : -1;
    spin_unlock(&p->as->lock);
    TEST_EXPECT_EQ(gap, 0, "found a gap for the share");
    TEST_EXPECT_EQ(shared, 0, "burrow_share_into succeeded");

    // The share charged the FIFTH axis only -- this is the invariant the detach
    // must respect, asserted here so a change to burrow_share_into that started
    // charging page_count would land as a failure here rather than silently
    // making the detach refund correct again.
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), kPre,
                   "the share does not touch page_count");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->shared_map_pages, __ATOMIC_ACQUIRE),
                   (u32)(vsize / PAGE_SIZE),
                   "the share charges shared_map_pages (the mapping extent)");

    s64 d = sys_burrow_detach_for_proc(p, va, (u64)vsize);
    TEST_EXPECT_EQ(d, 0L, "detach of the shared-in region ok");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE), kPre,
                   "#122: detaching a SHARED_IN VMA must not refund page_count");
    TEST_EXPECT_EQ(__atomic_load_n(&p->as->shared_map_pages, __ATOMIC_ACQUIRE), 0u,
                   "the shared-in charge IS refunded (by burrow_unmap, off the flag)");

    burrow_unref(v);                                  // drop our construction ref
    proc_page_uncharge(p, kPre);                      // undo the load-bearing pre-charge
    res_drop(p);
}

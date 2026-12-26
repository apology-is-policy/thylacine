// Handle table tests (P2-Fc).
//
// Six tests:
//
//   handles.alloc_close_smoke
//     Allocate a fresh Proc; alloc several handles of different kinds;
//     verify counts increment; close them all; verify counts back to 0.
//     Cumulative allocated/freed counters tracked.
//
//   handles.rights_monotonic
//     Alloc a parent handle with rights={READ, WRITE}; dup with subset
//     rights={READ} succeeds; dup with elevated rights={READ, MAP}
//     returns -1 (would fabricate MAP bit). Models impl-side enforcement
//     of the spec's RightsCeiling invariant.
//
//   handles.dup_lifecycle
//     Dup a handle; close the parent; verify dup remains valid.
//     Dup again; close the child; verify the original remains valid.
//     Independent close ordering.
//
//   handles.full_table_oom
//     Alloc handles up to HANDLE_TEST_LIMIT; verify slot indices 0..MAX-1.
//     Alloc one more; expect -1 (table full). Close one mid-range; alloc
//     again; verify the freed slot is reused.
//
//   handles.kind_classifiers
//     Truth table: kobj_kind_is_transferable / kobj_kind_is_hw /
//     kobj_kind_is_srv for every enum value (KOBJ_INVALID, PROCESS,
//     THREAD, BURROW, SPOOR, MMIO, IRQ, DMA, INTERRUPT, SRV). Pins the
//     spec's TxKObjs / HwKObjs / SrvKObjs partition.
//
//   handles.srv_kind
//     KObj_Srv (P5-corvus-srv): classifies into the srv partition
//     (non-transferable, non-hardware); a KObj_Srv handle allocs +
//     closes normally but cannot be dup'd (NoSrvDup — exactly one /srv
//     connection Spoor per Proc, CORVUS-DESIGN.md §6.2).
//
// Maps to specs/handles.tla state invariants:
//   - RightsCeiling: rights_monotonic
//   - HwHandlesAtOrigin / TransferableTypes: kind_classifiers (the runtime
//     side of the structurally-prevented bug class is the classifier
//     truth table)
//   - HandleAlloc / HandleClose / HandleDup mechanics: alloc_close_smoke
//     + dup_lifecycle + full_table_oom
//   - SrvHandlesAtOrigin: srv_kind (the runtime side of KObj_Srv non-
//     transferability is the classifier truth table + the NoSrvDup
//     rejection in handle_dup)

#include "test.h"

#include <thylacine/allowance.h>
#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/territory.h>
#include <thylacine/proc.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/types.h>

// Shared test helper: allocate a Proc, exercise it, then transition to
// ZOMBIE + free. proc_alloc has already allocated a fresh empty handle
// table; proc_free will release it (closing any straggler handles).
static struct Proc *test_proc_make(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    // proc_alloc leaves territory = NULL; proc_free's territory_unref(NULL) is a
    // no-op, so that's fine for tests that don't exercise territory.
    return p;
}

static void test_proc_drop(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

void test_handles_alloc_close_smoke(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    TEST_EXPECT_EQ(handle_table_count(p->handles), 0,
        "fresh Proc must have 0 handles");

    u64 alloc_before = handle_total_allocated();
    u64 freed_before = handle_total_freed();

    // Alloc a Process handle with READ + TRANSFER rights.
    hidx_t h1 = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    TEST_ASSERT(h1 >= 0, "handle_alloc returned -1");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 1, "count should be 1");

    // Alloc a Thread handle with READ rights.
    hidx_t h2 = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(h2 >= 0, "handle_alloc(THREAD) returned -1");
    TEST_ASSERT(h2 != h1, "second alloc must yield distinct slot");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 2, "count should be 2");

    // handle_get returns the right kind + rights.
    struct Handle got1;
    TEST_ASSERT(handle_get(p, h1, &got1) == 0, "handle_get(h1) returned -1");
    TEST_EXPECT_EQ((int)got1.kind, (int)KOBJ_PROCESS, "h1 kind mismatch");
    TEST_EXPECT_EQ(got1.rights, (rights_t)(RIGHT_READ | RIGHT_TRANSFER),
        "h1 rights mismatch");
    handle_put(&got1);

    // Reject KOBJ_INVALID at alloc.
    hidx_t bad_kind = handle_alloc(p, KOBJ_INVALID, RIGHT_READ, NULL);
    TEST_EXPECT_EQ(bad_kind, -1, "alloc with KOBJ_INVALID must fail");

    // Reject empty rights.
    hidx_t bad_rights = handle_alloc(p, KOBJ_THREAD, RIGHT_NONE, NULL);
    TEST_EXPECT_EQ(bad_rights, -1, "alloc with RIGHT_NONE must fail");

    // Reject rights bits outside RIGHT_ALL.
    hidx_t bad_bits = handle_alloc(p, KOBJ_THREAD, 0xff00u, NULL);
    TEST_EXPECT_EQ(bad_bits, -1, "alloc with out-of-range rights must fail");

    // Close h1.
    TEST_EXPECT_EQ(handle_close(p, h1), 0, "handle_close(h1)");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 1, "count should be 1");
    struct Handle closed_tmp;
    TEST_EXPECT_EQ(handle_get(p, h1, &closed_tmp), -1,
        "handle_get on closed slot must return -1");

    // Double-close returns -1.
    TEST_EXPECT_EQ(handle_close(p, h1), -1, "double-close must return -1");

    // Out-of-range close returns -1.
    TEST_EXPECT_EQ(handle_close(p, -1), -1, "close of -1 must return -1");
    TEST_EXPECT_EQ(handle_close(p, HANDLE_TEST_LIMIT), -1,
        "close of MAX must return -1");

    // Close h2.
    TEST_EXPECT_EQ(handle_close(p, h2), 0, "handle_close(h2)");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 0, "count should be 0");

    // Cumulative counters incremented.
    u64 alloc_after = handle_total_allocated();
    u64 freed_after = handle_total_freed();
    TEST_EXPECT_EQ(alloc_after - alloc_before, (u64)2,
        "two successful allocs must increment the counter by 2");
    TEST_EXPECT_EQ(freed_after - freed_before, (u64)2,
        "two closes must increment the freed counter by 2");

    test_proc_drop(p);
}

void test_handles_rights_monotonic(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    // Parent has READ + WRITE.
    hidx_t parent = handle_alloc(p, KOBJ_BURROW, RIGHT_READ | RIGHT_WRITE, NULL);
    TEST_ASSERT(parent >= 0, "parent alloc failed");

    // Dup with subset rights = READ. Succeeds.
    hidx_t child_read = handle_dup(p, parent, RIGHT_READ);
    TEST_ASSERT(child_read >= 0, "dup with subset rights must succeed");
    struct Handle got;
    TEST_ASSERT(handle_get(p, child_read, &got) == 0, "child_read handle_get -1");
    TEST_EXPECT_EQ(got.rights, (rights_t)RIGHT_READ,
        "child_read rights must be exactly READ");
    TEST_EXPECT_EQ((int)got.kind, (int)KOBJ_BURROW,
        "child_read kind preserved from parent");
    handle_put(&got);   // #844: KOBJ_BURROW -> the snapshot held a burrow_ref

    // Dup with same rights = READ + WRITE. Succeeds (subset of self is self).
    hidx_t child_full = handle_dup(p, parent, RIGHT_READ | RIGHT_WRITE);
    TEST_ASSERT(child_full >= 0, "dup with same rights must succeed");

    // Dup with elevated rights = READ + WRITE + MAP. Fails: MAP not in
    // parent's rights. The impl-side enforcement of RightsCeiling
    // invariant: BuggyDupElevate produces a counterexample at the spec
    // level; the impl rejects at runtime.
    hidx_t bad_dup = handle_dup(p, parent, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP);
    TEST_EXPECT_EQ(bad_dup, -1,
        "dup with elevated rights must return -1 (elevation rejected)");

    // Dup with completely different rights bits = MAP. Also rejected
    // (MAP not in parent's rights).
    hidx_t bad_dup_2 = handle_dup(p, parent, RIGHT_MAP);
    TEST_EXPECT_EQ(bad_dup_2, -1,
        "dup with disjoint rights must return -1 (not subset)");

    // Dup with empty rights returns -1.
    hidx_t bad_empty = handle_dup(p, parent, RIGHT_NONE);
    TEST_EXPECT_EQ(bad_empty, -1, "dup with RIGHT_NONE must fail");

    // Dup of an empty slot returns -1.
    hidx_t bad_h = handle_dup(p, 99, RIGHT_READ);
    TEST_EXPECT_EQ(bad_h, -1, "dup of out-of-range slot must fail");

    // Cleanup.
    handle_close(p, parent);
    handle_close(p, child_read);
    handle_close(p, child_full);

    test_proc_drop(p);
}

void test_handles_dup_lifecycle(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    hidx_t parent = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    TEST_ASSERT(parent >= 0, "parent alloc failed");

    hidx_t dup = handle_dup(p, parent, RIGHT_READ);
    TEST_ASSERT(dup >= 0, "dup failed");
    TEST_ASSERT(dup != parent, "dup must yield a distinct slot");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 2, "count should be 2");

    // Close parent. Dup should still be valid.
    TEST_EXPECT_EQ(handle_close(p, parent), 0, "close parent");
    struct Handle parent_tmp;
    TEST_EXPECT_EQ(handle_get(p, parent, &parent_tmp), -1, "parent slot now empty");

    struct Handle dup_got;
    TEST_ASSERT(handle_get(p, dup, &dup_got) == 0, "dup must remain valid after parent close");
    TEST_EXPECT_EQ(dup_got.rights, (rights_t)RIGHT_READ,
        "dup rights unchanged after parent close");
    handle_put(&dup_got);
    TEST_EXPECT_EQ(handle_table_count(p->handles), 1, "count should be 1");

    // Now dup again from the surviving handle, then close it; original
    // dup remains.
    hidx_t dup2 = handle_dup(p, dup, RIGHT_READ);
    TEST_ASSERT(dup2 >= 0, "second dup failed");
    TEST_EXPECT_EQ(handle_close(p, dup2), 0, "close dup2");
    struct Handle dup_tmp;
    TEST_ASSERT(handle_get(p, dup, &dup_tmp) == 0,
        "first dup must remain valid after second dup is closed");
    handle_put(&dup_tmp);

    // Cleanup.
    handle_close(p, dup);

    test_proc_drop(p);
}

void test_handles_full_table_oom(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);

    hidx_t slots[HANDLE_TEST_LIMIT];
    for (int i = 0; i < HANDLE_TEST_LIMIT; i++) {
        slots[i] = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
        TEST_ASSERT(slots[i] >= 0, "alloc within table capacity must succeed");
    }
    TEST_EXPECT_EQ(handle_table_count(p->handles), HANDLE_TEST_LIMIT,
        "count should be HANDLE_TEST_LIMIT");

    // One more — table full: EMFILE.
    hidx_t overflow = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_EXPECT_EQ(overflow, -T_E_MFILE, "alloc past HANDLE_TEST_LIMIT must answer EMFILE");

    // Close a mid-range slot; alloc again; verify the freed slot is
    // reused (handle_alloc scans linearly).
    int mid = HANDLE_TEST_LIMIT / 2;
    TEST_EXPECT_EQ(handle_close(p, slots[mid]), 0, "close mid slot");
    hidx_t reused = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_EXPECT_EQ(reused, slots[mid],
        "alloc after partial close must reuse the freed slot");

    // Cleanup all handles.
    for (int i = 0; i < HANDLE_TEST_LIMIT; i++) {
        if (i == mid) continue;     // closed above; reuse alloc'd here
        TEST_EXPECT_EQ(handle_close(p, slots[i]), 0, "close slot[i]");
    }
    TEST_EXPECT_EQ(handle_close(p, reused), 0, "close reused slot");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 0, "all closed");

    test_proc_drop(p);
}

// Every installer answers EMFILE for a full table, and so do the syscall cores
// that install through them (operator vote M75); an invalid kind is checked
// first and still answers -1, a kernel caller's bug. The control, one variable
// away: with one slot freed, each installs again.
void test_handles_full_table_answers_emfile(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    // Slot 0 is one handle_dup may copy (the dup lifecycle test's kind).
    hidx_t src = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    int filled = src == 0 ? 1 : 0;
    while (filled && handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) filled++;
    u64    i0  = handle_table_installs(p);

    hidx_t a   = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    hidx_t ac  = handle_alloc_cloexec(p, KOBJ_THREAD, RIGHT_READ, NULL, true);
    hidx_t bad = handle_alloc(p, KOBJ_INVALID, RIGHT_READ, NULL);
    hidx_t r   = handle_reserve(p, 0);
    hidx_t d   = handle_dup(p, 0, RIGHT_READ);
    hidx_t rd  = -1, wr = -1;
    int    pr  = sys_pipe_for_proc(p, &rd, &wr);
    hidx_t co  = sys_console_open_for_proc(p);
    hidx_t al  = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    u64    i_no = handle_table_installs(p) - i0;

    int    freed = handle_close(p, 0);
    hidx_t co2   = freed == 0 ? sys_console_open_for_proc(p) : -1;
    if (co2 >= 0) (void)handle_close(p, co2);
    hidx_t r2    = handle_reserve(p, 0);
    if (r2 >= 0) handle_unreserve(p, r2);
    hidx_t a2    = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);

    for (int i = 0; i < HANDLE_TEST_LIMIT; i++) (void)handle_close(p, (hidx_t)i);
    test_proc_drop(p);

    TEST_EXPECT_EQ(filled, HANDLE_TEST_LIMIT, "the fill took every slot");
    TEST_EXPECT_EQ(a, -T_E_MFILE, "handle_alloc on a full table answers EMFILE");
    TEST_EXPECT_EQ(ac, -T_E_MFILE, "handle_alloc_cloexec too");
    TEST_EXPECT_EQ(bad, -1, "an invalid kind is refused before the table is looked at");
    TEST_EXPECT_EQ(r, -T_E_MFILE, "handle_reserve too");
    TEST_EXPECT_EQ(d, -T_E_MFILE, "handle_dup too");
    TEST_EXPECT_EQ(pr, -T_E_MFILE, "the pipe core too");
    TEST_EXPECT_EQ(co, -T_E_MFILE, "the console open core too");
    TEST_EXPECT_EQ(al, -T_E_MFILE, "a broad allowance's commit too");
    TEST_EXPECT_EQ(i_no, (u64)0, "no refusal installed anything");
    TEST_EXPECT_EQ(freed, 0, "control: one slot freed");
    TEST_ASSERT(co2 == 0, "control: the console open installs in the freed slot");
    TEST_EXPECT_EQ(r2, 0, "control: and a reservation takes it");
    TEST_EXPECT_EQ(a2, 0, "control: and an alloc");
}

void test_handles_kind_classifiers(void) {
    // Transferable: PROCESS, THREAD, BURROW, CHAN.
    TEST_ASSERT(kobj_kind_is_transferable(KOBJ_PROCESS),
        "PROCESS must be transferable");
    TEST_ASSERT(kobj_kind_is_transferable(KOBJ_THREAD),
        "THREAD must be transferable");
    TEST_ASSERT(kobj_kind_is_transferable(KOBJ_BURROW),
        "BURROW must be transferable");
    TEST_ASSERT(kobj_kind_is_transferable(KOBJ_SPOOR),
        "CHAN must be transferable");

    // Hardware: MMIO, IRQ, DMA, INTERRUPT.
    TEST_ASSERT(kobj_kind_is_hw(KOBJ_MMIO),       "MMIO must be hw");
    TEST_ASSERT(kobj_kind_is_hw(KOBJ_IRQ),        "IRQ must be hw");
    TEST_ASSERT(kobj_kind_is_hw(KOBJ_DMA),        "DMA must be hw");
    TEST_ASSERT(kobj_kind_is_hw(KOBJ_INTERRUPT),  "INTERRUPT must be hw");

    // Srv: the /srv connection-Spoor partition (P5-corvus-srv) — a
    // third disjoint set, non-transferable AND non-hardware.
    TEST_ASSERT(kobj_kind_is_srv(KOBJ_SRV),       "SRV must classify as srv");
    TEST_ASSERT(!kobj_kind_is_transferable(KOBJ_SRV),
        "SRV must NOT be transferable");
    TEST_ASSERT(!kobj_kind_is_hw(KOBJ_SRV),       "SRV must NOT be hw");
    TEST_ASSERT(!kobj_kind_is_srv(KOBJ_PROCESS),  "PROCESS must NOT be srv");
    TEST_ASSERT(!kobj_kind_is_srv(KOBJ_SPOOR),    "SPOOR must NOT be srv");
    TEST_ASSERT(!kobj_kind_is_srv(KOBJ_MMIO),     "MMIO must NOT be srv");
    TEST_ASSERT(!kobj_kind_is_srv(KOBJ_INVALID),  "KOBJ_INVALID must NOT be srv");
    TEST_ASSERT(!kobj_kind_is_srv((enum kobj_kind)99),
        "out-of-range kind must NOT be srv");

    // Disjoint: nothing is both.
    TEST_ASSERT(!kobj_kind_is_hw(KOBJ_PROCESS),
        "PROCESS must NOT be hw");
    TEST_ASSERT(!kobj_kind_is_transferable(KOBJ_MMIO),
        "MMIO must NOT be transferable");

    // MM-1c: an account's control stays with the Proc that holds it.
    TEST_ASSERT(!kobj_kind_is_transferable(KOBJ_ACCOUNT),
        "ACCOUNT must NOT be transferable");
    TEST_ASSERT(!kobj_kind_is_hw(KOBJ_ACCOUNT),  "ACCOUNT must NOT be hw");
    TEST_ASSERT(!kobj_kind_is_srv(KOBJ_ACCOUNT), "ACCOUNT must NOT be srv");
    TEST_ASSERT(!kobj_kind_is_transferable(KOBJ_ACCOUNT_WATCH),
        "nor a watch on one, which reads its holder's own");
    TEST_ASSERT(!kobj_kind_is_hw(KOBJ_ACCOUNT_WATCH) && !kobj_kind_is_srv(KOBJ_ACCOUNT_WATCH),
        "and it is no other kind that stays");

    // KOBJ_INVALID is neither.
    TEST_ASSERT(!kobj_kind_is_transferable(KOBJ_INVALID),
        "KOBJ_INVALID must NOT be transferable");
    TEST_ASSERT(!kobj_kind_is_hw(KOBJ_INVALID),
        "KOBJ_INVALID must NOT be hw");

    // Out-of-range value rejected by both classifiers (defensive).
    TEST_ASSERT(!kobj_kind_is_transferable((enum kobj_kind)99),
        "out-of-range kind must NOT be transferable");
    TEST_ASSERT(!kobj_kind_is_hw((enum kobj_kind)99),
        "out-of-range kind must NOT be hw");
}

// handles.srv_kind — KObj_Srv (P5-corvus-srv-impl-a1).
//
// KObj_Srv is the kobj kind for a /srv/<name> connection Spoor. It is
// non-transferable and non-hardware — specs/handles.tla's third
// partition, SrvKObjs. This test pins:
//   - classification: srv, not transferable, not hw;
//   - a KObj_Srv handle allocs, looks up, and closes like any kind;
//   - NoSrvDup: handle_dup of a KObj_Srv handle returns -1 — the
//     runtime side of SrvHandlesAtOrigin (one connection Spoor per
//     Proc; handles.tla's HandleDup precondition `h.kobj \in TxKObjs`).
void test_handles_srv_kind(void) {
    // Classification: KObj_Srv is in exactly the srv partition.
    TEST_ASSERT(kobj_kind_is_srv(KOBJ_SRV),
        "KOBJ_SRV must classify as srv");
    TEST_ASSERT(!kobj_kind_is_transferable(KOBJ_SRV),
        "KOBJ_SRV must NOT be transferable (SrvHandlesAtOrigin)");
    TEST_ASSERT(!kobj_kind_is_hw(KOBJ_SRV),
        "KOBJ_SRV is non-transferable but NOT hardware");

    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    // A KObj_Srv handle allocates + looks up like any kind. obj is
    // NULL here (the underlying /srv connection object lands in
    // -impl-a3); handle_alloc accepts NULL obj on test paths.
    hidx_t h = handle_alloc(p, KOBJ_SRV, RIGHT_READ | RIGHT_WRITE, NULL);
    TEST_ASSERT(h >= 0, "handle_alloc(KOBJ_SRV) must succeed");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 1, "count should be 1");

    struct Handle got;
    TEST_ASSERT(handle_get(p, h, &got) == 0, "handle_get(srv) returned -1");
    TEST_EXPECT_EQ((int)got.kind, (int)KOBJ_SRV, "srv handle kind mismatch");
    handle_put(&got);

    // NoSrvDup: dup of a KObj_Srv handle is rejected — exactly as a
    // hardware handle's dup is. A subset-rights request is still
    // rejected: the kind, not the rights, is what forbids the dup.
    hidx_t dup = handle_dup(p, h, RIGHT_READ);
    TEST_EXPECT_EQ(dup, -1,
        "handle_dup of a KObj_Srv handle must return -1 (NoSrvDup)");
    hidx_t dup_same = handle_dup(p, h, RIGHT_READ | RIGHT_WRITE);
    TEST_EXPECT_EQ(dup_same, -1,
        "handle_dup of a KObj_Srv handle must return -1 even at same rights");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 1,
        "a rejected dup must not consume a slot");

    // Close releases the slot cleanly.
    TEST_EXPECT_EQ(handle_close(p, h), 0, "handle_close(srv)");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 0, "srv handle closed");

    test_proc_drop(p);
}

// =============================================================================
// handle_replace (VIVARIUM V-5). The three gates that make this primitive
// auditable are the whole test: the index is preserved, rights come from the
// caller rather than the outgoing slot, and every kind but KOBJ_SPOOR is
// refused on BOTH sides.
// =============================================================================
void test_handles_replace(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    // A KOBJ_SPOOR slot with a NULL obj: handle_alloc permits NULL for test
    // paths, and handle_release_obj's Spoor arm is NULL-safe, so this exercises
    // the slot mechanics without needing a live Dev.
    hidx_t h = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, NULL);
    TEST_ASSERT(h >= 0, "handle_alloc(SPOOR) returned -1");
    int count_before = handle_table_count(p->handles);

    // THE INDEX IS PRESERVED. That is the entire reason the primitive exists --
    // the guest is holding this number across connect().
    TEST_ASSERT(handle_replace(p, h, NULL, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, NULL) == 0,
                "replace of a live Spoor slot succeeds");
    TEST_EXPECT_EQ(handle_table_count(p->handles), count_before,
        "replace does not change the number of live handles");

    // RIGHTS COME FROM THE CALLER, NOT THE OUTGOING SLOT. A slot that was
    // READ-only is now R|W because the caller said so -- and, more importantly,
    // the reverse direction narrows rather than OR-ing.
    struct Handle got;
    TEST_ASSERT(handle_get(p, h, &got) == 0, "handle_get after replace");
    TEST_EXPECT_EQ(got.rights, (u64)(RIGHT_READ | RIGHT_WRITE),
        "rights are the caller's, exactly");
    handle_put(&got);

    TEST_ASSERT(handle_replace(p, h, NULL, KOBJ_SPOOR, RIGHT_READ, NULL) == 0, "narrowing replace");
    TEST_ASSERT(handle_get(p, h, &got) == 0, "handle_get after narrowing");
    TEST_EXPECT_EQ(got.rights, (u64)RIGHT_READ,
        "rights NARROWED -- the outgoing R|W was discarded, never inherited or "
        "OR'd (an inherited right would be an I-6 monotonicity break)");
    handle_put(&got);

    // THE INCOMING KIND IS GATED. Every non-Spoor kind is refused, so no path
    // here can make a hardware handle appear at an arbitrary fd (I-5).
    TEST_ASSERT(handle_replace(p, h, NULL, KOBJ_MMIO, RIGHT_READ, NULL) < 0,
                "incoming KOBJ_MMIO refused (I-5)");
    TEST_ASSERT(handle_replace(p, h, NULL, KOBJ_BURROW, RIGHT_READ, NULL) < 0,
                "incoming KOBJ_BURROW refused");
    TEST_ASSERT(handle_replace(p, h, NULL, KOBJ_PROCESS, RIGHT_READ, NULL) < 0,
                "incoming KOBJ_PROCESS refused -- the gate is an ALLOW-list of "
                "one kind, not a deny-list of hardware");

    // THE SWAP IS KEYED ON THE CALLER'S OBJECT. connect() sleeps between taking
    // the socket and the swap; a number a peer thread closed and reused in that
    // time names another object, and replacing it would release that thread's
    // file. The successful replaces above, expecting the slot's own object, are
    // the control one variable away.
    static int s_peer_file;
    TEST_ASSERT(handle_replace(p, h, &s_peer_file, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE,
                               NULL) < 0,
                "a slot that no longer names the caller's object is refused");

    // The refusals left the slot exactly as it was.
    TEST_ASSERT(handle_get(p, h, &got) == 0, "slot survives a refused replace");
    TEST_EXPECT_EQ(got.kind, KOBJ_SPOOR, "kind unchanged by refusal");
    TEST_EXPECT_EQ(got.rights, (u64)RIGHT_READ, "rights unchanged by refusal");
    handle_put(&got);

    // THE OUTGOING KIND IS GATED TOO. A non-Spoor slot cannot be replaced --
    // quietly dropping a hardware handle out of a live fd is a lifetime event
    // I-5 gives no path for.
    hidx_t hp = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ, p);
    TEST_ASSERT(hp >= 0, "handle_alloc(PROCESS) returned -1");
    TEST_ASSERT(handle_replace(p, hp, p, KOBJ_SPOOR, RIGHT_READ, NULL) < 0,
                "outgoing KOBJ_PROCESS refused");
    TEST_ASSERT(handle_get(p, hp, &got) == 0, "the PROCESS slot survives");
    TEST_EXPECT_EQ(got.kind, KOBJ_PROCESS, "outgoing kind unchanged");
    handle_put(&got);

    // Argument validation, all fail-closed.
    TEST_ASSERT(handle_replace(p, -1, NULL, KOBJ_SPOOR, RIGHT_READ, NULL) < 0, "negative fd");
    TEST_ASSERT(handle_replace(p, HANDLE_TEST_LIMIT, NULL, KOBJ_SPOOR, RIGHT_READ, NULL) < 0,
                "out-of-range fd");
    TEST_ASSERT(handle_replace(p, h, NULL, KOBJ_SPOOR, RIGHT_NONE, NULL) < 0,
                "RIGHT_NONE refused (valid_alloc_args)");
    TEST_ASSERT(handle_replace(p, h, NULL, KOBJ_INVALID, RIGHT_READ, NULL) < 0,
                "KOBJ_INVALID refused");

    // An empty slot is not replaceable -- replace is not a back-door alloc.
    hidx_t hfree = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, NULL);
    TEST_ASSERT(hfree >= 0, "third alloc");
    TEST_ASSERT(handle_close(p, hfree) == 0, "close it");
    TEST_ASSERT(handle_replace(p, hfree, NULL, KOBJ_SPOOR, RIGHT_READ, NULL) < 0,
                "replacing a CLOSED slot is refused -- replace never creates");

    test_proc_drop(p);
}

// =============================================================================
// #151 close-on-exec. Four tests, one per obligation the flag carries: it is
// ESTABLISHED at install and never inherited; exec CONSUMES exactly the flagged
// slots; fork PRESERVES it; and the dup family sets it per POSIX (clear for
// dup/F_DUPFD, set for F_DUPFD_CLOEXEC).
// =============================================================================

void test_handles_cloexec_lifecycle(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    hidx_t h = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ, p);
    TEST_ASSERT(h >= 0, "alloc failed");

    // Born CLEAR. An fd is not close-on-exec unless something asks.
    TEST_EXPECT_EQ(handle_get_cloexec(p, h), 0, "a fresh handle is not cloexec");

    TEST_ASSERT(handle_set_cloexec(p, h, true) == 0, "set failed");
    TEST_EXPECT_EQ(handle_get_cloexec(p, h), 1, "set then get reads back 1");
    TEST_ASSERT(handle_set_cloexec(p, h, false) == 0, "clear failed");
    TEST_EXPECT_EQ(handle_get_cloexec(p, h), 0, "cleared reads back 0");

    // THE REUSED-INDEX PROPERTY. Flag it, close it, and allocate again: the new
    // occupant lands on the same index (it is the lowest free one) and must NOT
    // inherit a close-on-exec it never asked for. This is the class the tree
    // keeps meeting -- a reused identity serving the previous occupant's state
    // (L1f F1's reused inode, the net-3d slot re-mint).
    //
    // WHAT THIS CANNOT DO, measured rather than assumed: it cannot attribute the
    // property to a SITE. Two places clear the bit (handle_fill_locked and
    // slot_vacate_locked) and the #151 revert probes showed they overlap completely --
    // removing either one alone leaves the whole suite green, and only removing
    // BOTH trips this assertion. So it pins the property and nothing finer, which
    // is the honest reading of a redundancy rather than a defect in the test.
    TEST_ASSERT(handle_set_cloexec(p, h, true) == 0, "set before close");
    TEST_ASSERT(handle_close(p, h) == 0, "close failed");
    hidx_t h2 = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(h2 == h, "the reused index is the one just freed");
    TEST_EXPECT_EQ(handle_get_cloexec(p, h2), 0,
                   "a REUSED slot does not inherit the previous fd's cloexec");

    // A free or out-of-range slot has no flag to read or write. Refusing rather
    // than silently succeeding matters: a set on a free index would be a promise
    // about an fd that does not exist, and the next open would inherit it.
    TEST_ASSERT(handle_close(p, h2) == 0, "close h2");
    TEST_ASSERT(handle_get_cloexec(p, h2) < 0, "get on a free slot refuses");
    TEST_ASSERT(handle_set_cloexec(p, h2, true) < 0, "set on a free slot refuses");
    TEST_ASSERT(handle_get_cloexec(p, -1) < 0, "get on a negative index refuses");
    TEST_ASSERT(handle_set_cloexec(p, HANDLE_TEST_LIMIT, true) < 0,
                "set past the table refuses");

    test_proc_drop(p);
}

void test_handles_cloexec_exec_sweep(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    hidx_t keep1 = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ, p);
    hidx_t go1   = handle_alloc(p, KOBJ_THREAD,  RIGHT_READ, NULL);
    hidx_t keep2 = handle_alloc(p, KOBJ_THREAD,  RIGHT_READ, NULL);
    hidx_t go2   = handle_alloc(p, KOBJ_THREAD,  RIGHT_READ, NULL);
    TEST_ASSERT(keep1 >= 0 && go1 >= 0 && keep2 >= 0 && go2 >= 0, "allocs failed");

    TEST_ASSERT(handle_set_cloexec(p, go1, true) == 0, "flag go1");
    TEST_ASSERT(handle_set_cloexec(p, go2, true) == 0, "flag go2");

    TEST_EXPECT_EQ(handle_table_count(p->handles), 4, "four open before exec");
    TEST_EXPECT_EQ(handle_close_on_exec(p), 2, "exec closes exactly the two flagged");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 2, "two survive");

    // The SURVIVORS are the right ones -- a sweep that closed the complement
    // would report the same count.
    struct Handle got;
    TEST_ASSERT(handle_get(p, keep1, &got) == 0, "keep1 survived");
    handle_put(&got);
    TEST_ASSERT(handle_get(p, keep2, &got) == 0, "keep2 survived");
    handle_put(&got);
    TEST_ASSERT(handle_get(p, go1, &got) < 0, "go1 is gone");
    TEST_ASSERT(handle_get(p, go2, &got) < 0, "go2 is gone");

    // Idempotent: a second sweep finds nothing, because the bits went with the
    // descriptors. A sweep that left them set would close whatever landed on
    // those indices next.
    TEST_EXPECT_EQ(handle_close_on_exec(p), 0, "a second sweep closes nothing");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 2, "and disturbs nothing");

    // A Proc with no flagged fds is untouched -- which is EVERY native Proc,
    // since nothing outside the phenotype can set the flag. That is what makes
    // the exec sweep byte-neutral for native programs.
    hidx_t fresh = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(fresh >= 0, "fresh alloc");
    TEST_EXPECT_EQ(handle_close_on_exec(p), 0, "an unflagged table loses nothing");
    TEST_EXPECT_EQ(handle_table_count(p->handles), 3, "all three still open");

    test_proc_drop(p);
}

void test_handles_cloexec_fork_preserves(void) {
    struct Proc *parent = test_proc_make();
    struct Proc *child  = test_proc_make();
    TEST_ASSERT(parent != NULL && child != NULL, "test_proc_make returned NULL");

    hidx_t plain = handle_alloc(parent, KOBJ_PROCESS, RIGHT_READ, parent);
    hidx_t flagged = handle_alloc(parent, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(plain >= 0 && flagged >= 0, "parent allocs failed");
    TEST_ASSERT(handle_set_cloexec(parent, flagged, true) == 0, "flag it");

    TEST_ASSERT(handle_table_copy_into(child, parent) == 2, "both slots copied");

    // POSIX: fork PRESERVES close-on-exec. A shell sets it once on a bookkeeping
    // fd and then forks per command -- clearing it here would leak that fd into
    // every child, which is exactly what it was set to prevent.
    TEST_EXPECT_EQ(handle_get_cloexec(child, flagged), 1,
                   "the child inherits the flag with the fd");
    TEST_EXPECT_EQ(handle_get_cloexec(child, plain), 0,
                   "and inherits its absence too");

    // The parent is unchanged -- the copy reads, it does not move.
    TEST_EXPECT_EQ(handle_get_cloexec(parent, flagged), 1, "parent keeps its flag");

    // The child's exec then consumes what it inherited, which is the pair of
    // behaviours together: fork preserves, exec consumes.
    TEST_EXPECT_EQ(handle_close_on_exec(child), 1, "the child's exec closes it");
    TEST_EXPECT_EQ(handle_table_count(child->handles), 1, "the plain fd survives");

    test_proc_drop(child);
    test_proc_drop(parent);
}

void test_handles_dup_posix(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);

    hidx_t src = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    TEST_ASSERT(src >= 0, "src alloc failed");

    // THE MINIMUM IS THE POINT. A shell's savefd() does F_DUPFD_CLOEXEC(fd, 10)
    // precisely to move its bookkeeping fd out of the low range a user
    // redirection could collide with; returning the first free slot regardless
    // would hand back a low fd and break the guarantee the call was made to get.
    hidx_t d = handle_dup_posix(p, src, 10, /*cloexec=*/true);
    TEST_ASSERT(d >= 10, "F_DUPFD_CLOEXEC(fd, 10) lands at or above 10");
    TEST_EXPECT_EQ(handle_get_cloexec(p, d), 1, "and comes out close-on-exec");

    // Rights come across VERBATIM -- POSIX dup gives the new descriptor the same
    // access as the old.
    struct Handle got;
    TEST_ASSERT(handle_get(p, d, &got) == 0, "get the dup");
    TEST_EXPECT_EQ((u64)got.rights, (u64)(RIGHT_READ | RIGHT_TRANSFER),
                   "the dup carries the parent's rights unchanged");
    TEST_EXPECT_EQ((int)got.kind, (int)KOBJ_PROCESS, "and its kind");
    handle_put(&got);

    // The plain form: lowest free slot, flag CLEAR. POSIX dup(2) explicitly
    // clears close-on-exec on the new descriptor.
    hidx_t d2 = handle_dup_posix(p, src, 0, /*cloexec=*/false);
    TEST_ASSERT(d2 >= 0 && d2 < 10, "F_DUPFD(fd, 0) takes a low free slot");
    TEST_EXPECT_EQ(handle_get_cloexec(p, d2), 0, "dup clears close-on-exec");

    // The rights-REDUCING handle_dup is unchanged by all this, including its
    // flag: it is the capability-surface form and has no POSIX flag to carry.
    TEST_ASSERT(handle_set_cloexec(p, src, true) == 0, "flag the source");
    hidx_t d3 = handle_dup(p, src, RIGHT_READ);
    TEST_ASSERT(d3 >= 0, "handle_dup failed");
    TEST_EXPECT_EQ(handle_get_cloexec(p, d3), 0,
                   "handle_dup's child is not close-on-exec even from a flagged parent");

    // Refusals, fail-closed.
    TEST_ASSERT(handle_dup_posix(p, src, -1, false) < 0, "a negative minimum refuses");
    TEST_ASSERT(handle_dup_posix(p, src, HANDLE_TEST_LIMIT, false) < 0,
                "a minimum past the table refuses");
    TEST_ASSERT(handle_dup_posix(p, HANDLE_TEST_LIMIT, 0, false) < 0,
                "an out-of-range source refuses");

    test_proc_drop(p);
}

// #157: dup onto a SPECIFIC index -- what dup2/dup3 needs and what none of the
// three neighbouring primitives does (dup_posix picks the index, replace demands
// a live one, the fork copy demands a free one).
void test_handles_dup_to(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);

    hidx_t src = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    TEST_ASSERT(src >= 0, "src alloc failed");

    // (1) INTO A FREE SLOT, at the EXACT index. 40 is far above the lowest free
    // one, so a handle_dup_posix-style "first free >= min" would also land at 40
    // and this leg alone cannot tell them apart -- leg (2) is what does.
    TEST_EXPECT_EQ((int)handle_dup_to(p, src, 40, /*cloexec=*/false), 40,
                   "dup_to returns the index it was given");
    struct Handle got;
    TEST_ASSERT(handle_get(p, 40, &got) == 0, "the target is live");
    TEST_EXPECT_EQ((u64)got.rights, (u64)(RIGHT_READ | RIGHT_TRANSFER),
                   "rights carried VERBATIM (POSIX: same access)");
    TEST_EXPECT_EQ((int)got.kind, (int)KOBJ_PROCESS, "and the kind");
    handle_put(&got);
    TEST_EXPECT_EQ(handle_get_cloexec(p, 40), 0, "cloexec=false was honoured");

    // (2) ONTO A LIVE SLOT -- the leg that separates this from every neighbour.
    // Put a DIFFERENT kind at 41 first so the overwrite is visible in the
    // result rather than only in a refcount.
    hidx_t occ = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(occ >= 0, "occupant alloc failed");
    TEST_ASSERT(handle_dup_to(p, src, occ, /*cloexec=*/false) == occ,
                "dup_to overwrites a LIVE slot rather than refusing it");
    TEST_ASSERT(handle_get(p, occ, &got) == 0, "the overwritten slot is live");
    TEST_EXPECT_EQ((int)got.kind, (int)KOBJ_PROCESS,
                   "it now names the source, not the old occupant");
    handle_put(&got);

    // (3) THE COUNTER ARITHMETIC, which is the only thing that can catch a
    // one-sided bump. Over a LIVE slot one descriptor dies and one is born, so
    // the LIVE count (allocated - freed) must not move; over a FREE slot it
    // must go up by exactly one.
    u64 a0 = handle_total_allocated(), f0 = handle_total_freed();
    TEST_ASSERT(handle_dup_to(p, src, occ, false) == occ, "dup_to over live");
    TEST_EXPECT_EQ((handle_total_allocated() - a0) - (handle_total_freed() - f0),
                   (u64)0, "over a LIVE slot the live count is unchanged");
    u64 a1 = handle_total_allocated(), f1 = handle_total_freed();
    TEST_ASSERT(handle_dup_to(p, src, 42, false) == 42, "dup_to into free");
    TEST_EXPECT_EQ((handle_total_allocated() - a1) - (handle_total_freed() - f1),
                   (u64)1, "into a FREE slot the live count rises by one");

    // (4) close-on-exec is SET FROM THE ARGUMENT -- not inherited from the
    // source (the classic dup2 mistake; POSIX clears it) and not from the slot's
    // previous occupant (the reused-identity failure). Flag BOTH so a wrong
    // answer cannot come out right by accident.
    TEST_ASSERT(handle_set_cloexec(p, src, true) == 0, "flag the source");
    TEST_ASSERT(handle_set_cloexec(p, 40, true) == 0, "flag the occupant");
    TEST_ASSERT(handle_dup_to(p, src, 40, /*cloexec=*/false) == 40, "dup_to");
    TEST_EXPECT_EQ(handle_get_cloexec(p, 40), 0,
                   "cloexec=false wins over BOTH a flagged source and a flagged "
                   "previous occupant");
    TEST_ASSERT(handle_dup_to(p, src, 43, /*cloexec=*/true) == 43, "dup_to");
    TEST_EXPECT_EQ(handle_get_cloexec(p, 43), 1, "and cloexec=true is honoured");

    // (5) REFUSALS, fail-closed. old == new is refused rather than made a no-op:
    // serving it would set cloexec on a descriptor POSIX dup2 returns untouched.
    TEST_ASSERT(handle_dup_to(p, src, src, false) < 0, "old == new refuses");
    TEST_ASSERT(handle_dup_to(p, -1, 44, false) < 0, "a negative source refuses");
    TEST_ASSERT(handle_dup_to(p, src, -1, false) < 0, "a negative target refuses");
    TEST_ASSERT(handle_dup_to(p, HANDLE_TEST_LIMIT, 44, false) < 0,
                "an out-of-range source refuses");
    TEST_ASSERT(handle_dup_to(p, src, HANDLE_TEST_LIMIT, false) < 0,
                "an out-of-range target refuses");
    TEST_ASSERT(handle_dup_to(p, 45, 44, false) < 0, "an EMPTY source refuses");

    // Native checked errors are decided by the operation, not a racy re-query.
    TEST_EXPECT_EQ(handle_dup_to_checked(p, src, src, false), -22, "same slot EINVAL");
    TEST_EXPECT_EQ(handle_dup_to_checked(p, 45, 44, false), -9, "absent source EBADF");
    TEST_EXPECT_EQ(handle_dup_to_checked(p, -1, 44, false), -9, "negative EBADF");
    TEST_EXPECT_EQ(handle_dup_to_checked(p, src, HANDLE_TEST_LIMIT, false), -9, "bounds EBADF");

    // (6) THE ALIAS GATE, the same predicate handle_dup and the fork copy use:
    // a KOBJ_SRV connection Spoor is pinned to its Proc, so a second handle
    // naming it is refused here exactly as it is there. A target left untouched
    // by the refusal is part of the contract.
    hidx_t srv = handle_alloc(p, KOBJ_SRV, RIGHT_READ | RIGHT_WRITE, NULL);
    TEST_ASSERT(srv >= 0, "srv alloc failed");
    TEST_EXPECT_EQ(handle_dup_to_checked(p, srv, 40, true), -13, "forbidden alias EACCES");
    TEST_EXPECT_EQ(handle_get_cloexec(p, 40), 0, "failed alias preserves occupied target flag");
    TEST_ASSERT(handle_dup_to(p, srv, 44, false) < 0,
                "a non-aliasable source refuses (NoSrvDup)");
    TEST_ASSERT(handle_get(p, 44, &got) != 0,
                "and the refusal left the target slot alone");

    test_proc_drop(p);
}

// The reserved slot (vault dec-2026-10-14-descriptor-slot-reservation): not
// free, not live, and only its own call fills or returns it. Every operation
// that could otherwise reach the number is driven against it.
void test_handles_reservation(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    struct Proc *child = test_proc_make();
    if (!child) { test_proc_drop(p); TEST_ASSERT(false, "child proc"); }

    hidx_t src = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    u64    i0  = handle_table_installs(p);
    int    n0  = handle_table_count(p->handles);

    // (1) A reservation takes the lowest free number and publishes nothing.
    hidx_t r = handle_reserve(p, 0);
    bool   r_is   = handle_is_reserved(p, r);
    u64    i_res  = handle_table_installs(p) - i0;
    int    n_res  = handle_table_count(p->handles) - n0;
    struct Handle got;
    int    get_rc   = handle_get(p, r, &got);
    int    close_rc = handle_close(p, r);
    int    setcx_rc = handle_set_cloexec(p, r, true);
    int    getcx_rc = handle_get_cloexec(p, r);
    int    setnb_rc = handle_set_nonblock(p, r, true);
    bool   still_after_ops = handle_is_reserved(p, r);

    // (2) Nothing that looks for a free slot takes it.
    hidx_t a      = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    hidx_t r2     = handle_reserve(p, r);
    hidx_t dpos   = handle_dup_posix(p, src, r, false);
    hidx_t dto    = handle_dup_to(p, src, r, false);
    s64    dto_sys = sys_handle_dup_to_for_test(p, (u64)src, (u64)r, 0);
    bool   still_after_scans = handle_is_reserved(p, r);

    // (3) The fork copy and close-on-exec pass it by. A live slot carries the
    // bit, so the sweep closes something and its passing the reservation by
    // is a choice, not an empty table.
    int  copy_rc  = handle_table_copy_into(child, p);
    bool child_r  = handle_is_reserved(child, r);
    int  child_get = handle_get(child, r, &got);
    if (child_get == 0) handle_put(&got);
    int  dpos_cx  = handle_set_cloexec(p, dpos, true);
    int  coe_rc   = handle_close_on_exec(p);
    int  dpos_get = handle_get(p, dpos, &got);
    if (dpos_get == 0) handle_put(&got);
    bool still_after_coe = handle_is_reserved(p, r);

    // (4) The reserving call fills it: live, its kind, close-on-exec from the
    // argument, and the install counted once. Each fill and return below is
    // asked first whether the slot is still reserved: on a slot an earlier step
    // disturbed they extinct (by design), and the assertions then report which
    // step it was instead.
    u64 i_pre = handle_table_installs(p);
    if (handle_is_reserved(p, r))
        handle_install_reserved(p, r, KOBJ_THREAD, RIGHT_READ, NULL, /*cloexec=*/true);
    int  fill_get = handle_get(p, r, &got);
    int  fill_kind = fill_get == 0 ? (int)got.kind : -1;
    if (fill_get == 0) handle_put(&got);
    int  fill_cx  = handle_get_cloexec(p, r);
    u64  i_fill   = handle_table_installs(p) - i_pre;
    bool fill_res = handle_is_reserved(p, r);

    // (5) A returned reservation is free again, and returning it publishes nothing.
    u64  i_pre2 = handle_table_installs(p);
    if (handle_is_reserved(p, r2)) handle_unreserve(p, r2);
    bool r2_res = handle_is_reserved(p, r2);
    hidx_t back = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    u64  i_unres = handle_table_installs(p) - i_pre2;   // the alloc's one

    // (6) A dup fills a reservation; a refused dup keeps it.
    hidx_t d = handle_reserve(p, 0);
    int  dup_rc  = handle_dup_into_reserved(p, src, d, /*cloexec=*/true);
    int  dup_get = handle_get(p, d, &got);
    int  dup_kind = dup_get == 0 ? (int)got.kind : -1;
    rights_t dup_rights = dup_get == 0 ? got.rights : RIGHT_NONE;
    if (dup_get == 0) handle_put(&got);
    int  dup_cx = handle_get_cloexec(p, d);
    hidx_t e = handle_reserve(p, 0);
    int  bad_rc  = handle_dup_into_reserved(p, 60, e, false);   // 60: never opened
    bool e_kept  = handle_is_reserved(p, e);
    if (e_kept) handle_unreserve(p, e);

    test_proc_drop(child);
    test_proc_drop(p);

    TEST_EXPECT_EQ((int)r, 1, "the reservation takes the lowest free number");
    TEST_ASSERT(r_is, "and the slot reads reserved");
    TEST_EXPECT_EQ(i_res, (u64)0, "a reservation is not an install");
    TEST_EXPECT_EQ(n_res, 0, "nor a live handle");
    TEST_EXPECT_EQ(get_rc, -1, "get refuses a reserved number");
    TEST_EXPECT_EQ(close_rc, -1, "close refuses it (Linux: EBADF)");
    TEST_EXPECT_EQ(setcx_rc, -1, "the cloexec setter refuses it");
    TEST_EXPECT_EQ(getcx_rc, -1, "the cloexec getter refuses it");
    TEST_EXPECT_EQ(setnb_rc, -1, "the nonblock setter refuses it");
    TEST_ASSERT(still_after_ops, "and none of them disturbed it");
    TEST_EXPECT_EQ((int)a, 2, "an alloc skips the reserved number");
    TEST_EXPECT_EQ((int)r2, 3, "a second reservation skips it");
    TEST_EXPECT_EQ((int)dpos, 4, "a dup from min skips it");
    TEST_EXPECT_EQ((int)dto, (int)HANDLE_DUP_TO_BUSY, "dup3 onto it is BUSY");
    TEST_EXPECT_EQ(dto_sys, -(s64)T_E_BUSY, "and the native call answers the same errno");
    TEST_ASSERT(still_after_scans, "and it is still reserved");
    TEST_ASSERT(copy_rc >= 0, "the fork copy ran");
    TEST_ASSERT(!child_r, "the fork copy does not carry a reservation");
    TEST_EXPECT_EQ(child_get, -1, "the child has nothing at that number");
    TEST_EXPECT_EQ(dpos_cx, 0, "close-on-exec set on a live slot");
    TEST_EXPECT_EQ(coe_rc, 1, "close-on-exec closed that one slot");
    TEST_EXPECT_EQ(dpos_get, -1, "and it is gone");
    TEST_ASSERT(still_after_coe, "close-on-exec passed the reservation by");
    TEST_EXPECT_EQ(fill_get, 0, "the filled reservation is live");
    TEST_EXPECT_EQ(fill_kind, (int)KOBJ_THREAD, "with the kind installed");
    TEST_EXPECT_EQ(fill_cx, 1, "and close-on-exec set in the install");
    TEST_EXPECT_EQ(i_fill, (u64)1, "the fill is one install");
    TEST_ASSERT(!fill_res, "and the slot is no longer reserved");
    TEST_ASSERT(!r2_res, "a returned reservation is free");
    TEST_EXPECT_EQ((int)back, 3, "and the next alloc takes it");
    TEST_EXPECT_EQ(i_unres, (u64)1, "returning it published nothing");
    TEST_EXPECT_EQ(dup_rc, 0, "a dup fills a reservation");
    TEST_EXPECT_EQ(dup_kind, (int)KOBJ_PROCESS, "with the source's object");
    TEST_EXPECT_EQ((u64)dup_rights, (u64)(RIGHT_READ | RIGHT_TRANSFER),
                   "rights verbatim (I-6)");
    TEST_EXPECT_EQ(dup_cx, 1, "close-on-exec from the argument");
    TEST_EXPECT_EQ(bad_rc, -T_E_BADF, "a dup of a closed number is refused, and says why");
    TEST_ASSERT(e_kept, "and the reservation is kept for its caller to return");
}

// B-3b: the native lowest-free dup (SYS_HANDLE_DUP_TO + SYS_HANDLE_DUP_LOWEST),
// which Pouch's dup and F_DUPFD stand on. Each refusal is a DIFFERENT errno and
// the guest acts on which one it gets (a shell's redirect probe reads EBADF as
// "not open" and anything else as fatal), so every leg asserts the value.

void test_handles_dup_lowest(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);

    hidx_t src = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    TEST_ASSERT(src >= 0, "src alloc failed");

    // (1) THE FLOOR SKIPS OCCUPIED SLOTS: 10 and 11 are taken, so the lowest
    // free at or above 10 is 12 -- neither the floor itself (an exact-target
    // dup) nor the table's lowest free slot (a floorless dup).
    TEST_ASSERT(handle_dup_to(p, src, 10, false) == 10, "occupy 10");
    TEST_ASSERT(handle_dup_to(p, src, 11, false) == 11, "occupy 11");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, src, 10, false), 12,
                   "lowest free at or above the floor");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, 12, 12, false), 13,
                   "a source may be its own floor; the result never is");

    // (2) RIGHTS VERBATIM, CLOSE-ON-EXEC FROM THE ARGUMENT.
    TEST_ASSERT(handle_set_cloexec(p, src, true) == 0, "flag the source");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, src, 20, false), 20, "dup at 20");
    TEST_EXPECT_EQ(handle_get_cloexec(p, 20), 0,
                   "a flagged source does not flag the dup");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, src, 21, true), 21, "dup at 21");
    TEST_EXPECT_EQ(handle_get_cloexec(p, 21), 1, "cloexec=true is honoured");
    struct Handle got;
    TEST_ASSERT(handle_get(p, 21, &got) == 0, "get the dup");
    TEST_EXPECT_EQ((u64)got.rights, (u64)(RIGHT_READ | RIGHT_TRANSFER),
                   "the dup carries the source's rights unchanged");
    handle_put(&got);

    // (3) REFUSALS, each with its own errno. A free slot in range is EBADF
    // whatever the floor says: the source is decided first, as Linux's fcntl
    // looks the descriptor up before reading its argument.
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, 45, 0, false), -T_E_BADF,
                   "a free source is EBADF");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, 45, -1, false), -T_E_BADF,
                   "a free source with a bad floor is still EBADF");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, -1, 0, false), -T_E_BADF,
                   "a negative source is EBADF");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, HANDLE_TEST_LIMIT, 0, false), -T_E_BADF,
                   "a source past the table is EBADF");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, src, -1, false), -T_E_INVAL,
                   "a negative floor is EINVAL");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, src, HANDLE_TEST_LIMIT, false), -T_E_INVAL,
                   "a floor past the table is EINVAL");
    hidx_t srv = handle_alloc(p, KOBJ_SRV, RIGHT_READ | RIGHT_WRITE, NULL);
    TEST_ASSERT(srv >= 0, "srv alloc failed");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, srv, 0, false), -T_E_ACCES,
                   "a connection the alias rules pin is EACCES");

    // (4) EMFILE AT THE TOP, with the reference given back. A pipe end is the
    // source because a Spoor's refcount is observable: the refused dup's
    // acquire must be released, or every failed dup leaks one reference.
    hidx_t rd = -1, wr = -1;
    TEST_ASSERT(sys_pipe_for_proc(p, &rd, &wr) == 0, "pipe");
    struct Spoor *rs = (struct Spoor *)handle_peek_for_test(p, rd)->obj;
    int ref0 = __atomic_load_n(&rs->ref, __ATOMIC_ACQUIRE);
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, rd, HANDLE_TEST_LIMIT - 1, false),
                   HANDLE_TEST_LIMIT - 1, "the last slot is free and taken");
    TEST_EXPECT_EQ(__atomic_load_n(&rs->ref, __ATOMIC_ACQUIRE), ref0 + 1,
                   "a successful dup holds one more reference");
    u64 a0 = handle_total_allocated(), f0 = handle_total_freed();
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, rd, HANDLE_TEST_LIMIT - 1, false),
                   -T_E_MFILE, "nothing free at or above the last slot is EMFILE");
    TEST_EXPECT_EQ(__atomic_load_n(&rs->ref, __ATOMIC_ACQUIRE), ref0 + 1,
                   "the refused dup gave its reference back");
    TEST_EXPECT_EQ((handle_total_allocated() - a0) - (handle_total_freed() - f0),
                   (u64)0, "and installed nothing");

    // (5) THE SYSCALL HANDLER: the flag selects floor semantics, a floor out of
    // range is EINVAL where an exact target out of range is EBADF, and a huge
    // floor cannot narrow into range.
    const u64 low = SYS_HANDLE_DUP_LOWEST;
    const u64 cx  = SYS_HANDLE_CLOSE_ON_EXEC;
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, 10, low), (s64)14,
                   "LOWEST: 10..13 are taken, so 14");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, 30, low | cx), (s64)30,
                   "LOWEST|CLOSE_ON_EXEC at a free floor");
    TEST_EXPECT_EQ(handle_get_cloexec(p, 30), 1, "and the flag is set");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, (u64)HANDLE_TEST_LIMIT, low),
                   -(s64)T_E_INVAL, "a floor past the table is EINVAL");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, (1ull << 32) + 10, low),
                   -(s64)T_E_INVAL, "a floor that would narrow to 10 is EINVAL");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, 45, (u64)HANDLE_TEST_LIMIT, low),
                   -(s64)T_E_BADF, "a free source outranks a bad floor");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, (u64)HANDLE_TEST_LIMIT, 0),
                   -(s64)T_E_BADF, "an EXACT target past the table is EBADF");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, (u64)src, low) > (s64)src, 1,
                   "LOWEST permits source == floor");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, (u64)src, 0),
                   -(s64)T_E_INVAL, "an exact target equal to the source is EINVAL");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)src, 31, 16), -(s64)T_E_INVAL,
                   "an unknown flag bit is EINVAL");
    TEST_ASSERT(handle_get(p, 31, &got) != 0, "and the refusal installed nothing");

    test_proc_drop(p);
}

// SYS_HANDLE_DUP_TO + SYS_HANDLE_MOVE (operator vote 219): the object changes its
// number and nothing else does. A pipe end is the subject because both its counts can
// be read, and the other end tells whether it was closed on the way.
void test_handles_move(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    const u64 mv = SYS_HANDLE_MOVE;
    const u64 cx = SYS_HANDLE_CLOSE_ON_EXEC;

    hidx_t rd = -1, wr = -1, rd2 = -1, wr2 = -1;
    TEST_ASSERT(sys_pipe_for_proc(p, &rd, &wr) == 0, "pipe");
    TEST_ASSERT(sys_pipe_for_proc(p, &rd2, &wr2) == 0, "a second pipe");
    struct Spoor *ws = (struct Spoor *)handle_peek_for_test(p, wr)->obj;
    struct Spoor *rs2 = (struct Spoor *)handle_peek_for_test(p, rd2)->obj;
    rights_t wr_rights = handle_peek_for_test(p, wr)->rights;
    int ref0 = __atomic_load_n(&ws->ref, __ATOMIC_ACQUIRE);
    int fds0 = __atomic_load_n(&ws->fd_refs, __ATOMIC_ACQUIRE);

    // (1) INTO A FREE NUMBER: one descriptor before, one after.
    int n0 = handle_table_count(p->handles);
    u64 a0 = handle_total_allocated(), f0 = handle_total_freed();
    TEST_ASSERT(handle_set_cloexec(p, wr, true) == 0, "flag the source");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)wr, 40, mv), (s64)40, "moved to 40");
    struct Handle got;
    TEST_ASSERT(handle_get(p, wr, &got) != 0, "the old number names nothing");
    TEST_ASSERT(handle_get(p, 40, &got) == 0, "the new one is live");
    TEST_ASSERT(got.obj == (void *)ws, "and names the same object");
    TEST_EXPECT_EQ((u64)got.rights, (u64)wr_rights, "with its rights unchanged (I-6)");
    handle_put(&got);
    TEST_EXPECT_EQ(handle_get_cloexec(p, 40), 0, "close-on-exec is the argument's, not the source's");
    TEST_EXPECT_EQ(__atomic_load_n(&ws->ref, __ATOMIC_ACQUIRE), ref0, "no reference was taken or lost");
    TEST_EXPECT_EQ(__atomic_load_n(&ws->fd_refs, __ATOMIC_ACQUIRE), fds0, "nor a descriptor counted");
    TEST_EXPECT_EQ(handle_table_count(p->handles), n0, "the table holds as many handles");
    TEST_EXPECT_EQ((handle_total_allocated() - a0) - (handle_total_freed() - f0), (u64)0,
                   "and so do the counters");

    // (2) THE NUMBER LEFT BEHIND IS FREE AND CLEAN: the next descriptor takes it, without
    // the flag that stood there.
    hidx_t next = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_EXPECT_EQ((int)next, (int)wr, "the next descriptor takes the old number");
    TEST_EXPECT_EQ(handle_get_cloexec(p, next), 0, "and does not inherit its flag");

    // (3) ONTO A LIVE NUMBER: its occupant is closed, once. The occupant is the reading end
    // of the second pipe, so its writer sees the end.
    int  n1 = handle_table_count(p->handles);
    u64  a1 = handle_total_allocated(), f1 = handle_total_freed();
    spoor_ref(rs2);                                     // to look at it after its close
    int  rs2_ref = __atomic_load_n(&rs2->ref, __ATOMIC_ACQUIRE);
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, 40, (u64)rd2, mv | cx), (s64)rd2, "moved onto it");
    int  rs2_left = __atomic_load_n(&rs2->ref, __ATOMIC_ACQUIRE);
    int  rs2_fds  = __atomic_load_n(&rs2->fd_refs, __ATOMIC_ACQUIRE);
    spoor_clunk(rs2);
    TEST_EXPECT_EQ(rs2_left, rs2_ref - 1, "the occupant lost its descriptor's reference");
    TEST_EXPECT_EQ(rs2_fds, 0, "and has no descriptor left");
    TEST_ASSERT(handle_peek_for_test(p, rd2)->obj == (void *)ws, "the number names what was moved");
    TEST_EXPECT_EQ(handle_get_cloexec(p, rd2), 1, "close-on-exec as asked");
    TEST_ASSERT(handle_get(p, 40, &got) != 0, "and 40 is free again");
    TEST_EXPECT_EQ(__atomic_load_n(&ws->fd_refs, __ATOMIC_ACQUIRE), fds0, "still one descriptor");
    TEST_EXPECT_EQ(handle_table_count(p->handles), n1 - 1, "one handle fewer");
    TEST_EXPECT_EQ((handle_total_freed() - f1) - (handle_total_allocated() - a1), (u64)1,
                   "one descriptor died and none was born");

    // (4) A KIND THAT MAY HAVE NO SECOND HANDLE MAY BE MOVED: that is what this is for.
    hidx_t srv = handle_alloc(p, KOBJ_SRV, RIGHT_READ, NULL);
    TEST_ASSERT(srv >= 0, "srv alloc failed");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)srv, 41, 0), -(s64)T_E_ACCES, "a dup is refused");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)srv, 41, mv), (s64)41, "a move is not");
    TEST_EXPECT_EQ((int)handle_peek_for_test(p, 41)->kind, (int)KOBJ_SRV, "and it is the same kind there");
    TEST_ASSERT(handle_get(p, srv, &got) != 0, "with one handle still");

    // (5) REFUSALS LEAVE BOTH NUMBERS ALONE.
    hidx_t held = handle_reserve(p, 0);
    s64 busy = sys_handle_dup_to_for_test(p, 41, (u64)held, mv);
    bool still = handle_is_reserved(p, held);
    if (still) handle_unreserve(p, held);
    TEST_EXPECT_EQ(busy, -(s64)T_E_BUSY, "another call's number is EBUSY");
    TEST_ASSERT(still, "and stays that call's");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, 41, 41, mv), -(s64)T_E_INVAL, "onto itself is EINVAL");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, 45, 41, mv), -(s64)T_E_BADF, "a free source is EBADF");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, 41, (u64)HANDLE_NUMBER_MAX, mv), -(s64)T_E_BADF,
                   "a target past the table is EBADF");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, 41, 50, mv | SYS_HANDLE_DUP_LOWEST), -(s64)T_E_INVAL,
                   "a move names its target");
    TEST_ASSERT(handle_peek_for_test(p, 41) &&
                handle_peek_for_test(p, 41)->kind == KOBJ_SRV, "the source stands after every refusal");

    test_proc_drop(p);
}

// SYS_HANDLE_DUP_TO + SYS_HANDLE_EXPECT (operator vote 234): only the file that the
// caller means is replaced. Each refusal must leave both numbers as they were.
void test_handles_expect(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    const u64 mv = SYS_HANDLE_MOVE, ex = SYS_HANDLE_EXPECT, cx = SYS_HANDLE_CLOSE_ON_EXEC;

    hidx_t rd = -1, wr = -1, rd2 = -1, wr2 = -1;
    TEST_ASSERT(sys_pipe_for_proc(p, &rd, &wr) == 0, "pipe");
    TEST_ASSERT(sys_pipe_for_proc(p, &rd2, &wr2) == 0, "a second pipe");
    struct Spoor *target = (struct Spoor *)handle_peek_for_test(p, wr2)->obj;
    struct Spoor *source = (struct Spoor *)handle_peek_for_test(p, wr)->obj;
    struct t_stat st, other;
    TEST_ASSERT(sys_fstat_for_proc(p, (u64)wr2, &st) == 0, "fstat of the target");
    TEST_ASSERT(sys_fstat_for_proc(p, (u64)wr, &other) == 0, "fstat of the source");
    TEST_ASSERT(st.devno != other.devno || st.qid_path != other.qid_path,
                "fixture: the two pipes are two files");
    int held = handle_table_count(p->handles);
    int refs = __atomic_load_n(&target->ref, __ATOMIC_ACQUIRE);

    // (1) NOT THE FILE THAT IS THERE: another path, another device, and each of them with
    // the plain form too.
    for (u64 how = 0; how <= mv; how += mv) {
        TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, (u64)wr2, how | ex,
                           st.devno, st.qid_path + 1), -(s64)T_E_STALE, "another qid path");
        TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, (u64)wr2, how | ex,
                           st.devno + 1, st.qid_path), -(s64)T_E_STALE, "another device");
        TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, 40, how | ex,
                           st.devno, st.qid_path), -(s64)T_E_STALE, "a free number");
        TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, 700, how | ex,
                           st.devno, st.qid_path), -(s64)T_E_STALE, "one with no block yet");
    }
    TEST_ASSERT(handle_peek_for_test(p, wr)->obj == (void *)source, "the source stands");
    TEST_ASSERT(handle_peek_for_test(p, wr2)->obj == (void *)target, "and so does the target");
    TEST_EXPECT_EQ(handle_table_count(p->handles), held, "as many handles as before");
    TEST_EXPECT_EQ(__atomic_load_n(&target->ref, __ATOMIC_ACQUIRE), refs, "none let go");
    struct Handle got;
    TEST_ASSERT(handle_get(p, 40, &got) != 0, "and nothing was installed");

    // (2) What is no file is never the file that was meant.
    hidx_t th = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(th >= 0, "a handle that is no file");
    TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, (u64)th, mv | ex, 0, 0),
                   -(s64)T_E_STALE, "a thread handle");

    // (3) The lowest-free form has no target to compare, and a source that names nothing
    // is told as ever.
    TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, 0, SYS_HANDLE_DUP_LOWEST | ex,
                       st.devno, st.qid_path), -(s64)T_E_INVAL, "beside DUP_LOWEST");
    TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, 41, (u64)wr2, mv | ex,
                       st.devno, st.qid_path), -(s64)T_E_BADF, "a source that is closed");
    TEST_EXPECT_EQ(sys_handle_dup_to_for_test(p, (u64)wr, (u64)wr2, 16), -(s64)T_E_INVAL,
                   "control: the next bit is still unknown");

    // (4) THE FILE THAT IS THERE: the plain form leaves the source, the move does not.
    TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, (u64)wr2, ex | cx,
                       st.devno, st.qid_path), (s64)wr2, "a dup onto it");
    TEST_ASSERT(handle_peek_for_test(p, wr2)->obj == (void *)source, "names the source's object");
    TEST_ASSERT(handle_peek_for_test(p, wr)->obj == (void *)source, "whose number stands");
    TEST_EXPECT_EQ(handle_get_cloexec(p, wr2), 1, "close-on-exec as asked");
    TEST_ASSERT(sys_fstat_for_proc(p, (u64)rd2, &st) == 0, "fstat of the next target");
    TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)wr, (u64)rd2, mv | ex,
                       st.devno, st.qid_path), (s64)rd2, "a move onto it");
    TEST_ASSERT(handle_peek_for_test(p, rd2)->obj == (void *)source, "names the source's object");
    TEST_ASSERT(handle_get(p, wr, &got) != 0, "and its old number names nothing");

    // (5) The console, whose path SYS_FSTAT marks: what it told is the console, and the
    // path without the mark is not.
    struct Spoor *cons = devcons.attach(NULL);
    TEST_ASSERT(cons != NULL, "devcons attach");
    hidx_t ch = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cons);
    TEST_ASSERT(ch >= 0, "a console handle");
    TEST_ASSERT(sys_fstat_for_proc(p, (u64)ch, &st) == 0, "fstat of the console");
    TEST_ASSERT(st.qid_path != cons->qid.path, "fixture: the path is marked");
    TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)rd2, (u64)ch, ex,
                       st.devno, cons->qid.path), -(s64)T_E_STALE, "the bare path");
    TEST_EXPECT_EQ(sys_handle_dup_to_expect_for_test(p, (u64)rd2, (u64)ch, mv | ex,
                       st.devno, st.qid_path), (s64)ch, "a move onto the console's number");
    TEST_ASSERT(handle_peek_for_test(p, ch)->obj == (void *)source, "names the source's object");

    test_proc_drop(p);
}

// B-3b: everything F_GETFD and F_GETFL report, in one word read under one lock
// hold. A pipe is the fixture because its two ends are open for different
// access modes and its nonblock flag is real (devpipe acts on it).
void test_handles_status_word(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");

    hidx_t rd = -1, wr = -1;
    TEST_ASSERT(sys_pipe_for_proc(p, &rd, &wr) == 0, "pipe");
    hidx_t kobj = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ, p);
    TEST_ASSERT(kobj >= 0, "kobj alloc failed");

    // (1) THE PRIMITIVE.
    struct handle_status st;
    TEST_EXPECT_EQ(handle_get_status(p, wr, &st), 0, "status of the write end");
    TEST_EXPECT_EQ((int)st.omode, 1, "the write end is open OWRITE");
    TEST_EXPECT_EQ((int)st.nonblock, 0, "and blocking");
    TEST_EXPECT_EQ((int)st.cloexec, 0, "and not close-on-exec");
    TEST_ASSERT(handle_set_nonblock(p, wr, true) == 0, "set nonblock");
    TEST_ASSERT(handle_set_cloexec(p, wr, true) == 0, "set cloexec");
    TEST_EXPECT_EQ(handle_get_status(p, wr, &st), 0, "status again");
    TEST_EXPECT_EQ((int)st.nonblock, 1, "nonblock reads back");
    TEST_EXPECT_EQ((int)st.cloexec, 1, "cloexec reads back");
    TEST_EXPECT_EQ(handle_get_status(p, kobj, &st), 0, "status of a non-Spoor");
    TEST_EXPECT_EQ((int)st.omode, 0, "a non-Spoor reports no open mode");
    TEST_EXPECT_EQ(handle_get_status(p, 45, &st), -1, "a free slot refuses");
    TEST_EXPECT_EQ(handle_get_status(p, HANDLE_TEST_LIMIT, &st), -1,
                   "a slot past the table refuses");

    // (2) THE WORD. Each field at its own bit, so a field written to the wrong
    // place reads as a wrong value rather than a lucky one.
    s64 w = sys_handle_flags_get_for_test(p, (u64)wr);
    TEST_EXPECT_EQ(w, (s64)(SYS_HANDLE_CLOSE_ON_EXEC |
                            (1u << SYS_HANDLE_STATUS_OMODE_SHIFT) |
                            SYS_HANDLE_STATUS_NONBLOCK),
                   "write end: cloexec | OWRITE | nonblock");
    TEST_EXPECT_EQ(sys_handle_flags_get_for_test(p, (u64)rd), (s64)0,
                   "read end: nothing set, OREAD is zero");

    // APPEND rides the open mode; no Dev a kernel test can open honours it, so
    // the fixture stamps the read end's open-time mode and restores it. ORDWR
    // in the same stamp proves the access mode is masked, not shifted whole.
    struct Spoor *rs = (struct Spoor *)handle_peek_for_test(p, rd)->obj;
    int saved = rs->mode;
    rs->mode = 2 | (int)SYS_WALK_OPEN_OAPPEND | (int)SYS_WALK_OPEN_OTRUNC;
    s64 wa = sys_handle_flags_get_for_test(p, (u64)rd);
    rs->mode = saved;
    TEST_EXPECT_EQ(wa, (s64)((2u << SYS_HANDLE_STATUS_OMODE_SHIFT) |
                             SYS_HANDLE_STATUS_APPEND),
                   "ORDWR|OAPPEND|OTRUNC reads as ORDWR + APPEND, OTRUNC dropped");

    TEST_EXPECT_EQ(sys_handle_flags_get_for_test(p, 45), -(s64)T_E_BADF,
                   "a free slot is EBADF");
    TEST_EXPECT_EQ(sys_handle_flags_get_for_test(p, (1ull << 32) + (u64)wr),
                   -(s64)T_E_BADF, "an index that would narrow into range is EBADF");

    // (3) FLAGS_SET takes close-on-exec only: a status bit is not a descriptor
    // flag, and accepting one would promise an F_SETFL this call does not do.
    TEST_EXPECT_EQ(sys_handle_flags_set_for_test(p, (u64)wr, 0), (s64)0, "clear cloexec");
    TEST_EXPECT_EQ(handle_get_cloexec(p, wr), 0, "cleared");
    TEST_EXPECT_EQ(sys_handle_flags_set_for_test(p, (u64)wr, SYS_HANDLE_STATUS_NONBLOCK),
                   -(s64)T_E_INVAL, "a status bit is EINVAL");
    TEST_EXPECT_EQ(sys_handle_flags_set_for_test(p, 45, SYS_HANDLE_CLOSE_ON_EXEC),
                   -(s64)T_E_BADF, "a free slot is EBADF");

    test_proc_drop(p);
}

// ---------------------------------------------------------------------------
// A table that grows (operator vote M116): a block of numbers at a time, made
// with the table lock dropped.
// ---------------------------------------------------------------------------

#define GB HANDLE_BLOCK_SLOTS

static hidx_t grow_alloc(struct Proc *p) {
    return handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
}

// Takes numbers [from, to); true when they came in that order.
static bool grow_fill(struct Proc *p, int from, int to) {
    for (int i = from; i < to; i++)
        if (grow_alloc(p) != i) return false;
    return true;
}

void test_handles_grow_lowest_first(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    bool   one    = handle_block_present_for_test(p, GB - 1) &&
                    !handle_block_present_for_test(p, GB);
    u32    span0  = handle_table_span(p);
    hidx_t back   = handle_reserve(p, 0);
    if (back == 0) handle_unreserve(p, back);
    bool   first  = grow_fill(p, 0, GB);
    bool   still  = !handle_block_present_for_test(p, GB);
    bool   rest   = grow_fill(p, GB, 2 * GB + 10);
    int    closed = handle_close(p, 5) + handle_close(p, GB + 70);
    hidx_t a = grow_alloc(p), b = grow_alloc(p), c = grow_alloc(p);
    int    count  = handle_table_count(p->handles);
    u32    span   = handle_table_span(p);
    test_proc_drop(p);

    TEST_ASSERT(one, "a new table has its first block and no other");
    TEST_EXPECT_EQ(span0, (u32)GB, "and room for that block's numbers");
    TEST_EXPECT_EQ(back, 0, "a number taken and given back");
    TEST_ASSERT(first && still, "a block's numbers are used up before another is made");
    TEST_ASSERT(rest, "numbers go on in order across blocks");
    TEST_EXPECT_EQ(closed, 0, "one number freed in each of two blocks");
    TEST_EXPECT_EQ(a, 5, "the lowest free number is given first");
    TEST_EXPECT_EQ(b, GB + 70, "then the next, past a full block");
    TEST_EXPECT_EQ(c, 2 * GB + 10, "then a new one");
    TEST_EXPECT_EQ(count, 2 * GB + 11, "every one is counted");
    TEST_EXPECT_EQ(span, 3u * GB, "three blocks of room");
}

void test_handles_grow_far_number(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    const hidx_t far = 23 * GB + 56;
    hidx_t src  = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    int    to   = handle_dup_to_checked(p, src, far, true);
    bool   only = handle_block_present_for_test(p, far) &&
                  !handle_block_present_for_test(p, far - GB) &&
                  !handle_block_present_for_test(p, far + GB) &&
                  !handle_block_present_for_test(p, GB);
    u32    span = handle_table_span(p);
    int    cx   = handle_get_cloexec(p, far);
    struct Handle h;
    struct handle_status st;
    int    miss = handle_get(p, 5 * GB, &h) + handle_close(p, 5 * GB) +
                  handle_get_cloexec(p, 5 * GB) + handle_set_cloexec(p, 5 * GB, true) +
                  handle_get_status(p, 5 * GB, &st);
    bool   miss_res = handle_is_reserved(p, 5 * GB);
    int    fl   = handle_dup_posix_checked(p, src, far, false);
    hidx_t rs   = handle_reserve(p, 9 * GB);
    bool   rsb  = handle_block_present_for_test(p, 9 * GB);
    if (rs >= 0) handle_unreserve(p, rs);
    hidx_t low  = grow_alloc(p);
    int    gone = handle_close(p, far);
    test_proc_drop(p);

    TEST_EXPECT_EQ(src, 0, "the source");
    TEST_EXPECT_EQ(to, far, "a dup to a far number lands on it");
    TEST_ASSERT(only, "and makes the block that holds it and no other");
    TEST_EXPECT_EQ(span, 24u * GB, "the table's room ends at its highest block");
    TEST_EXPECT_EQ(cx, 1, "the flag is kept in that block");
    TEST_EXPECT_EQ(miss, -5, "a number no block holds is a closed one to every call");
    TEST_ASSERT(!miss_res, "and no reservation");
    TEST_EXPECT_EQ(fl, far + 1, "a floor in that block finds the next free number");
    TEST_EXPECT_EQ(rs, 9 * GB, "a reservation makes the block of its floor");
    TEST_ASSERT(rsb, "which is there");
    TEST_EXPECT_EQ(low, 1, "and the lowest free number is still the lowest");
    TEST_EXPECT_EQ(gone, 0, "the far number closes");
}

// A page that cannot be had is ENOMEM from every maker, and changes nothing.
void test_handles_grow_refused_page(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    hidx_t src  = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    bool   full = src == 0 && grow_fill(p, 1, GB);
    u64    i0   = handle_table_installs(p);
    hidx_t rd = -1, wr = -1;
    handle_grow_refuse_for_test(p);
    hidx_t a  = grow_alloc(p);
    handle_grow_refuse_for_test(p);
    hidx_t r  = handle_reserve(p, 0);
    handle_grow_refuse_for_test(p);
    hidx_t d  = handle_dup(p, src, RIGHT_READ);
    handle_grow_refuse_for_test(p);
    int    df = handle_dup_posix_checked(p, src, 0, false);
    handle_grow_refuse_for_test(p);
    int    dt = handle_dup_to_checked(p, src, 7 * GB, false);
    handle_grow_refuse_for_test(p);
    int    dv = handle_dup_to(p, src, 7 * GB, false);
    handle_grow_refuse_for_test(p);
    int    pr = sys_pipe_for_proc(p, &rd, &wr);
    u64    i_no  = handle_table_installs(p) - i0;
    int    count = handle_table_count(p->handles);
    bool   none  = !handle_block_present_for_test(p, GB) &&
                   !handle_block_present_for_test(p, 7 * GB);
    hidx_t a2 = grow_alloc(p);
    test_proc_drop(p);

    TEST_ASSERT(full, "the first block is full");
    TEST_EXPECT_EQ(a, -T_E_NOMEM, "handle_alloc answers ENOMEM");
    TEST_EXPECT_EQ(r, -T_E_NOMEM, "handle_reserve too");
    TEST_EXPECT_EQ(d, -T_E_NOMEM, "handle_dup too");
    TEST_EXPECT_EQ(df, -T_E_NOMEM, "a dup with a floor too");
    TEST_EXPECT_EQ(dt, -T_E_NOMEM, "a dup to a number too");
    TEST_EXPECT_EQ(dv, -T_E_NOMEM, "and through the flat wrapper");
    TEST_EXPECT_EQ(pr, -T_E_NOMEM, "the pipe core too");
    TEST_EXPECT_EQ(i_no, (u64)0, "no refusal installed anything");
    TEST_EXPECT_EQ(count, GB, "or lost anything");
    TEST_ASSERT(none, "or left a block");
    TEST_EXPECT_EQ(a2, GB, "control: with a page to be had the next number is given");
}

// A peer thread's turn while a call has the lock dropped to make a block.
struct grow_peer {
    struct Proc *p;
    hidx_t       close;    // -1: none
    int          allocs;
    hidx_t       got;      // the last number it took
};

static void grow_peer_turn(void *arg) {
    struct grow_peer *g = (struct grow_peer *)arg;
    if (g->close >= 0) (void)handle_close(g->p, g->close);
    for (int i = 0; i < g->allocs; i++) g->got = grow_alloc(g->p);
}

void test_handles_grow_peer_in_the_window(void) {
    struct Proc *p = test_proc_make(), *q = test_proc_make(), *s = test_proc_make();
    TEST_ASSERT(p && q && s, "test_proc_make returned NULL");

    // The peer makes the same block first, and takes its first number.
    bool pf = grow_fill(p, 0, GB);
    struct grow_peer g1 = { p, -1, 1, -1 };
    handle_grow_hook_for_test(p, grow_peer_turn, &g1);
    hidx_t a1 = grow_alloc(p);
    int    c1 = handle_table_count(p->handles);

    // The peer takes every number of the block, so another is made.
    bool qf = grow_fill(q, 0, GB);
    struct grow_peer g2 = { q, -1, GB, -1 };
    handle_grow_hook_for_test(q, grow_peer_turn, &g2);
    hidx_t a2 = grow_alloc(q);
    int    c2 = handle_table_count(q->handles);

    // The peer closes the source of a dup.
    hidx_t src = handle_alloc(s, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, s);
    struct grow_peer g3 = { s, src, 0, -1 };
    handle_grow_hook_for_test(s, grow_peer_turn, &g3);
    int    d3 = handle_dup_posix_checked(s, src, 3 * GB, false);
    int    c3 = handle_table_count(s->handles);
    src = handle_alloc(s, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, s);
    g3.close = src;
    handle_grow_hook_for_test(s, grow_peer_turn, &g3);
    int    d4 = handle_dup_to_checked(s, src, 5 * GB, false);
    int    c4 = handle_table_count(s->handles);
    test_proc_drop(p);
    test_proc_drop(q);
    test_proc_drop(s);

    TEST_ASSERT(pf && qf, "two full first blocks");
    TEST_EXPECT_EQ(g1.got, GB, "the peer has the new block's first number");
    TEST_EXPECT_EQ(a1, GB + 1, "and the call takes the next, not the same one");
    TEST_EXPECT_EQ(c1, GB + 2, "both are live");
    TEST_EXPECT_EQ(g2.got, 2 * GB - 1, "the peer took the whole block");
    TEST_EXPECT_EQ(a2, 2 * GB, "so the call makes one more");
    TEST_EXPECT_EQ(c2, 2 * GB + 1, "and every number is live once");
    TEST_EXPECT_EQ(d3, -T_E_BADF, "a source closed meanwhile is EBADF");
    TEST_EXPECT_EQ(c3, 0, "and nothing was made from it");
    TEST_EXPECT_EQ(d4, -T_E_BADF, "for a dup to a number too");
    TEST_EXPECT_EQ(c4, 0, "with nothing at the number");
}

static void grow_parent_opens(void *arg) {
    struct Proc *parent = (struct Proc *)arg;
    (void)handle_dup_to(parent, 0, 6 * GB + 1, true);
}

void test_handles_grow_fork_copy(void) {
    struct Proc *parent = test_proc_make(), *child = test_proc_make(),
                *poor = test_proc_make();
    TEST_ASSERT(parent && child && poor, "test_proc_make returned NULL");
    hidx_t src = handle_alloc(parent, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, parent);
    bool made = src == 0 && handle_dup_to(parent, 0, GB + 2, true) == GB + 2 &&
                handle_dup_to(parent, 0, 3 * GB + 16, false) == 3 * GB + 16;

    handle_grow_refuse_for_test(poor);
    int refused = handle_table_copy_into(poor, parent);
    int none    = handle_table_count(poor->handles);

    // The parent opens one more, in a block of its own, while the child's table
    // is being made as large.
    handle_grow_hook_for_test(child, grow_parent_opens, parent);
    int  copied = handle_table_copy_into(child, parent);
    int  f0 = handle_get_cloexec(child, 0), f1 = handle_get_cloexec(child, GB + 2);
    int  f3 = handle_get_cloexec(child, 3 * GB + 16);
    int  f6 = handle_get_cloexec(child, 6 * GB + 1);
    bool hole = !handle_block_present_for_test(child, 2 * GB);
    test_proc_drop(child);
    test_proc_drop(poor);
    test_proc_drop(parent);

    TEST_ASSERT(made, "a parent with numbers in three blocks");
    TEST_EXPECT_EQ(refused, -T_E_NOMEM, "a child's table that cannot be made is ENOMEM");
    TEST_EXPECT_EQ(none, 0, "with nothing copied");
    TEST_EXPECT_EQ(copied, 4, "every handle the parent holds at the copy is copied");
    TEST_ASSERT(f0 == 0 && f3 == 0, "at its own number");
    TEST_ASSERT(f1 == 1, "with its close-on-exec flag");
    TEST_EXPECT_EQ(f6, 1, "the one opened while the child's table grew included");
    TEST_ASSERT(hole, "a block the parent does not use is not made");
}

void test_handles_grow_close_on_exec(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    hidx_t src = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    bool made = src == 0 && handle_dup_to(p, 0, GB - 1, true) == GB - 1 &&
                handle_dup_to(p, 0, GB, true) == GB &&
                handle_dup_to(p, 0, GB + 1, false) == GB + 1 &&
                handle_dup_to(p, 0, 4 * GB + 9, true) == 4 * GB + 9;
    int closed = handle_close_on_exec(p);
    int kept   = handle_table_count(p->handles);
    int k0 = handle_get_cloexec(p, 0), k1 = handle_get_cloexec(p, GB + 1);
    int again  = handle_close_on_exec(p);
    test_proc_drop(p);

    TEST_ASSERT(made, "flagged numbers in three blocks");
    TEST_EXPECT_EQ(closed, 3, "each flagged one closes, whatever its block");
    TEST_EXPECT_EQ(kept, 2, "and no other");
    TEST_ASSERT(k0 == 0 && k1 == 0, "the unflagged ones stay");
    TEST_EXPECT_EQ(again, 0, "a second pass finds nothing");
}

void test_handles_limit_by_program(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    p->principal_id = 1000u;
    hidx_t top   = handle_reserve(p, PROC_HANDLE_LIMIT - 1);
    hidx_t past  = handle_reserve(p, PROC_HANDLE_LIMIT);
    hidx_t full  = handle_reserve(p, PROC_HANDLE_LIMIT - 1);
    p->principal_id = PRINCIPAL_SYSTEM;
    hidx_t stop  = handle_reserve(p, PROC_HANDLE_LIMIT_EXEMPT - 1);
    hidx_t spast = handle_reserve(p, PROC_HANDLE_LIMIT_EXEMPT);
    p->phenotype = PHENO_LINUX;
    hidx_t ltop  = handle_reserve(p, PROC_HANDLE_LIMIT_LINUX - 1);
    hidx_t lpast = handle_reserve(p, PROC_HANDLE_LIMIT_LINUX);
    bool   kept  = handle_is_reserved(p, stop) && handle_is_reserved(p, top);
    if (top >= 0)  handle_unreserve(p, top);
    if (stop >= 0) handle_unreserve(p, stop);
    if (ltop >= 0) handle_unreserve(p, ltop);
    test_proc_drop(p);

    TEST_EXPECT_EQ(top, PROC_HANDLE_LIMIT - 1, "a program's highest number");
    TEST_EXPECT_EQ(past, -T_E_INVAL, "and no floor past it");
    TEST_EXPECT_EQ(full, -T_E_MFILE, "nothing left at the top is EMFILE");
    TEST_EXPECT_EQ(stop, PROC_HANDLE_LIMIT_EXEMPT - 1, "a system service's highest number");
    TEST_EXPECT_EQ(spast, -T_E_INVAL, "and no floor past it");
    TEST_EXPECT_EQ(ltop, PROC_HANDLE_LIMIT_LINUX - 1, "a Linux program's, whoever runs it");
    TEST_EXPECT_EQ(lpast, -T_E_INVAL, "and no floor past it");
    TEST_ASSERT(kept, "a number held above a lower limit stays good");
}

// The first six blocks are the kernel's, as the whole table was; from the seventh
// a block is a page of the Proc's account, given back with the table.
void test_handles_grow_charges_the_account(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    struct MemoryAccount *a = account_child(account_root());
    if (!a) { test_proc_drop(p); TEST_ASSERT(false, "account_child"); }
    account_unref(p->account);
    p->account = a;
    account_ref(a);
    p->principal_id = 1000u;
    u64    u0 = account_used(a, CLASS_ALLOC);
    hidx_t r5 = handle_reserve(p, 5 * GB);
    u64    u5 = account_used(a, CLASS_ALLOC) - u0;
    hidx_t r6 = handle_reserve(p, 6 * GB);
    u64    u6 = account_used(a, CLASS_ALLOC) - u0;
    if (r5 >= 0) handle_unreserve(p, r5);
    if (r6 >= 0) handle_unreserve(p, r6);
    test_proc_drop(p);
    u64    end = account_used(a, CLASS_ALLOC);
    account_unref(a);

    TEST_ASSERT(r5 == 5 * GB && r6 == 6 * GB, "a number in the sixth block and the seventh");
    TEST_EXPECT_EQ(u5, (u64)0, "the sixth block is charged to nobody");
    TEST_EXPECT_EQ(u6, (u64)1, "the seventh is a page of the Proc's account");
    TEST_EXPECT_EQ(end, u0, "given back with the table");
}

void test_handles_grow_teardown_releases(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    hidx_t rd = -1, wr = -1;
    int    pr = sys_pipe_for_proc(p, &rd, &wr);
    if (pr != 0) { test_proc_drop(p); TEST_ASSERT(false, "pipe"); }
    struct Spoor *w = (struct Spoor *)handle_peek_for_test(p, wr)->obj;
    spoor_ref(w);
    // The higher block first: a lower one made after it does not end the table there.
    bool made = handle_dup_to(p, wr, 7 * GB + 3, false) == 7 * GB + 3 &&
                handle_dup_to(p, wr, 2 * GB + 1, false) == 2 * GB + 1;
    int  held = __atomic_load_n(&w->ref, __ATOMIC_ACQUIRE);
    test_proc_drop(p);
    int  left = __atomic_load_n(&w->ref, __ATOMIC_ACQUIRE);
    spoor_clunk(w);

    TEST_ASSERT(made, "one file at three numbers, in three blocks");
    TEST_EXPECT_EQ(held, 4, "a reference for each and the test's own");
    TEST_EXPECT_EQ(left, 1, "the table's end releases every one of them");
}

// The commit of a hardware handle takes a lock a page may not be allocated
// under: its number is taken before.
void test_handles_grow_before_the_allowance_lock(void) {
    struct Proc *p = test_proc_make();
    TEST_ASSERT(p != NULL, "test_proc_make returned NULL");
    u32    irq[1] = { 40 };
    int    conf = proc_confer_allowance(p, NULL, 0, irq, 1, 0, NULL, 0);
    bool   full = grow_fill(p, 0, GB);
    hidx_t h    = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    handle_grow_refuse_for_test(p);
    bool   more = grow_fill(p, GB + 1, 2 * GB);
    hidx_t no   = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    proc_revoke_allowance(p);
    int    n0   = handle_table_count(p->handles);
    hidx_t rev  = allowance_handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    bool   res  = handle_is_reserved(p, 2 * GB);
    int    n1   = handle_table_count(p->handles);
    test_proc_drop(p);

    TEST_ASSERT(conf == 0 && full && more, "a narrowed Proc with full blocks");
    TEST_EXPECT_EQ(h, GB, "the commit makes the next block");
    TEST_EXPECT_EQ(no, -T_E_NOMEM, "and answers ENOMEM when it cannot");
    TEST_EXPECT_EQ(rev, -T_E_ACCES, "a revoked allowance is refused first");
    TEST_ASSERT(!res && n1 == n0, "and its number is given back");
}

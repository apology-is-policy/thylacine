// P5-hostowner-b-a — kernel-internal tests for the /cap elevation device.
//
// Coverage of devcap.c:
//
//   devcap.registered          — devcap is in the bestiary (dc='k',
//                                name="cap"); attach yields a QTDIR root.
//   devcap.walk_grant_use      — walk to "grant" + "use" yields QTFILE
//                                leaf Spoors with the correct magic.
//   devcap.walk_unknown        — walk to an unknown name returns NULL.
//   devcap.open_writeonly      — OREAD on a leaf fails; OWRITE succeeds.
//   devcap.grant_gate_no_cap   — register without CAP_GRANT_HOSTOWNER → -1.
//   devcap.grant_gate_bad_args — zero stripes / zero mask / non-grantable
//                                cap_mask all reject; pending count stays 0.
//   devcap.grant_replace       — re-register for same stripes replaces;
//                                pending count stays 1.
//   devcap.grants_do_not_compete — many wait at once, each for its own Proc.
//   devcap.grant_needs_a_living_target — stripes nobody carries, or a dead
//                                Proc's → -1.
//   devcap.grant_expires       — not taken in its window, it is gone.
//   devcap.grant_stays_with_its_proc — a child is born without its parent's.
//   devcap.use_gate_no_console — Proc without console-attached → -1.
//   devcap.use_no_pending      — no grant exists → -1.
//   devcap.use_basic           — grant + use → writer->caps gains
//                                CAP_HOSTOWNER; pending count back to 0.
//   devcap.use_one_shot        — second use after consume → -1.
//   devcap.use_mismatched_cap  — grant for X, use for Y → -1, grant kept.
//   devcap.exit_clears_grant   — a Proc's end is its grant's end.
//
// Each test calls cap_pending_drop_all() first so it starts with no grant
// waiting (the harness runs tests sequentially in one address space).

#include "test.h"

#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/devcap.h>
#include <thylacine/proc.h>
#include <thylacine/spoor.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/timer.h"
#include "../../mm/slub.h"   // kfree (for the Walkqid allocated by devcap.walk)

// Test-only Proc construction. proc_alloc() draws a fresh stripes, so
// each test Proc has a unique tag. The console-attached + cap setup is
// the test's responsibility — the harness deliberately tests both
// directions (gate-fail and gate-pass).
//
// Linked into the process table: a grant is made out only to a Proc that is
// found there, alive.
static struct Proc *make_test_proc(void) {
    struct Proc *p = proc_alloc();
    if (p) proc_test_link(p);
    return p;
}

static struct Proc *make_test_proc_with_caps(u64 caps) {
    struct Proc *p = make_test_proc();
    if (!p) return NULL;
    p->caps = caps;
    return p;
}

static struct Proc *make_test_proc_with_caps_console(u64 caps) {
    struct Proc *p = make_test_proc_with_caps(caps);
    if (!p) return NULL;
    proc_mark_console_attached(p);
    return p;
}

static void drop_test_proc(struct Proc *p) {
    if (!p) return;
    proc_test_unlink(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// The seat's three calls, in the hold of the lock that proc_seat_op makes them in.
static long seat_put(struct Proc *writer, caps_t caps, u64 stripes, u64 session) {
    irq_state_t s = proc_table_lock_acquire();
    long rc = cap_register_seat_grant_locked(writer, caps, stripes, 0, session,
                                             CAP_GRANT_FLAG_PROPAGATING);
    proc_table_lock_release(s);
    return rc;
}

static bool seat_release(u64 stripes, u32 session) {
    irq_state_t s = proc_table_lock_acquire();
    bool released = cap_release_seat_grant_locked(stripes, session);
    proc_table_lock_release(s);
    return released;
}

static void seat_cancel(u64 stripes, u32 session) {
    irq_state_t s = proc_table_lock_acquire();
    cap_cancel_grant_locked(stripes, session);
    proc_table_lock_release(s);
}

void test_devcap_registered(void) {
    TEST_EXPECT_EQ(dev_lookup_by_dc('k'), &devcap,
        "devcap registered under dc='k'");
    TEST_EXPECT_EQ(dev_lookup_by_name("cap"), &devcap,
        "devcap registered under name=\"cap\"");
    TEST_ASSERT(!devcap.may_back_mapping,
        "devcap backs no file mapping (a mapping would keep a leaf past its close)");

    struct Spoor *root = devcap.attach(NULL);
    TEST_ASSERT(root != NULL, "devcap.attach yields a Spoor");
    TEST_EXPECT_EQ((int)root->qid.type, (int)QTDIR,
        "/cap root Spoor is a directory (QTDIR)");
    TEST_EXPECT_EQ(root->dc, 'k', "/cap root Spoor carries dc='k'");
    spoor_clunk(root);
}

void test_devcap_walk_grant_use(void) {
    struct Spoor *root = devcap.attach(NULL);
    TEST_ASSERT(root != NULL, "attach");

    // Walk to "grant".
    struct Spoor *gnc = spoor_alloc(&devcap);
    TEST_ASSERT(gnc != NULL, "gnc alloc");
    gnc->qid = root->qid;     // shallow clone of root
    gnc->aux = NULL;
    const char *gname[1] = { "grant" };
    struct Walkqid *gw = devcap.walk(root, gnc, gname, 1);
    TEST_ASSERT(gw != NULL, "walk to grant succeeds");
    TEST_EXPECT_EQ(gw->nqid, 1, "walk grant nqid=1");
    TEST_EXPECT_EQ((int)gnc->qid.type, (int)QTFILE, "grant leaf is QTFILE");
    TEST_ASSERT(gnc->aux != NULL, "grant leaf carries aux");
    spoor_clunk(gnc);          // triggers devcap_close
    kfree(gw);

    // Walk to "use".
    struct Spoor *unc = spoor_alloc(&devcap);
    TEST_ASSERT(unc != NULL, "unc alloc");
    unc->qid = root->qid;
    unc->aux = NULL;
    const char *uname[1] = { "use" };
    struct Walkqid *uw = devcap.walk(root, unc, uname, 1);
    TEST_ASSERT(uw != NULL, "walk to use succeeds");
    TEST_EXPECT_EQ(uw->nqid, 1, "walk use nqid=1");
    TEST_EXPECT_EQ((int)unc->qid.type, (int)QTFILE, "use leaf is QTFILE");
    TEST_ASSERT(unc->aux != NULL, "use leaf carries aux");
    // grant.qid.path != use.qid.path — qid.path == leaf magic.
    spoor_clunk(unc);
    kfree(uw);

    spoor_clunk(root);
}

void test_devcap_walk_unknown(void) {
    struct Spoor *root = devcap.attach(NULL);
    TEST_ASSERT(root != NULL, "attach");

    struct Spoor *nc = spoor_alloc(&devcap);
    TEST_ASSERT(nc != NULL, "nc alloc");
    nc->qid = root->qid;
    nc->aux = NULL;
    const char *bad[1] = { "nonexistent" };
    struct Walkqid *w = devcap.walk(root, nc, bad, 1);
    TEST_EXPECT_EQ(w, (struct Walkqid *)NULL, "walk to unknown returns NULL");
    spoor_clunk(nc);
    spoor_clunk(root);
}

void test_devcap_open_writeonly(void) {
    struct Spoor *root = devcap.attach(NULL);
    TEST_ASSERT(root != NULL, "attach");

    // Walk grant, then attempt to open it OREAD (should fail).
    struct Spoor *nc = spoor_alloc(&devcap);
    TEST_ASSERT(nc != NULL, "alloc");
    nc->qid = root->qid;
    nc->aux = NULL;
    const char *gname[1] = { "grant" };
    struct Walkqid *w = devcap.walk(root, nc, gname, 1);
    TEST_ASSERT(w != NULL, "walk grant");
    kfree(w);

    // OREAD = 0
    struct Spoor *r = devcap.open(nc, 0);
    TEST_EXPECT_EQ(r, (struct Spoor *)NULL, "open OREAD on grant rejected");
    // OWRITE = 1
    struct Spoor *o = devcap.open(nc, 1);
    TEST_EXPECT_EQ(o, nc, "open OWRITE on grant succeeds");

    spoor_clunk(nc);
    spoor_clunk(root);
}

void test_devcap_grant_gate_no_cap(void) {
    cap_pending_drop_all();
    struct Proc *p = make_test_proc();          // caps = 0
    TEST_ASSERT(p != NULL, "alloc proc");

    long rc = cap_register_grant_for_writer(p, CAP_HOSTOWNER, proc_stripes(p));
    TEST_EXPECT_EQ(rc, -1, "grant rejected: writer lacks CAP_GRANT_HOSTOWNER");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "pending count stays 0");
    p->caps = CAP_GRANT_HOSTOWNER;
    TEST_EXPECT_EQ(cap_register_grant_for_writer(p, CAP_HOSTOWNER, proc_stripes(p)),
        (long)CAP_GRANT_WRITE_LEN, "control: the capability alone was missing");

    drop_test_proc(p);
}

void test_devcap_grant_gate_bad_args(void) {
    cap_pending_drop_all();
    struct Proc *p = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER);
    TEST_ASSERT(p != NULL, "alloc");

    TEST_EXPECT_EQ(cap_register_grant_for_writer(p, CAP_HOSTOWNER, 0), -1,
        "grant rejected: target_stripes == 0");
    TEST_EXPECT_EQ(cap_register_grant_for_writer(p, 0, proc_stripes(p)), -1,
        "grant rejected: cap_mask == 0");
    // CAP_HW_CREATE is not in CAP_GRANTABLE.
    TEST_EXPECT_EQ(cap_register_grant_for_writer(p, CAP_HW_CREATE, proc_stripes(p)), -1,
        "grant rejected: cap_mask not subset of CAP_GRANTABLE");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "pending count stays 0");
    TEST_EXPECT_EQ(cap_register_grant_for_writer(p, CAP_HOSTOWNER, proc_stripes(p)),
        (long)CAP_GRANT_WRITE_LEN, "control: the same target takes a right one");

    drop_test_proc(p);
}

void test_devcap_grant_replace(void) {
    cap_pending_drop_all();
    struct Proc *p = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER);
    TEST_ASSERT(p != NULL, "alloc");
    u64 target = proc_stripes(p);

    TEST_EXPECT_EQ(cap_register_grant_for_writer(p, CAP_HOSTOWNER, target),
        (long)CAP_GRANT_WRITE_LEN, "first grant ok");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "1 pending after first");

    // Re-register for same stripes — replace, not add.
    TEST_EXPECT_EQ(cap_register_grant_for_writer(p, CAP_HOSTOWNER, target),
        (long)CAP_GRANT_WRITE_LEN, "re-register same stripes ok");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "still 1 pending after replace");

    drop_test_proc(p);
    cap_pending_drop_all();
}

// Grants that nobody takes keep nobody else's out: a user who asks for many
// processes and lets them wait does not stop the owner's own elevation.
void test_devcap_grants_do_not_compete(void) {
    enum { MANY = 40 };
    static struct Proc *idle[MANY];
    const char *why = NULL;
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_CLEARANCE | CAP_GRANT_HOSTOWNER);
    struct Proc *owner   = make_test_proc_with_caps_console(0);
    for (u32 i = 0; i < MANY; i++) idle[i] = make_test_proc();
    if (!grantor || !owner) { why = "alloc"; goto out; }
    for (u32 i = 0; i < MANY; i++) {
        if (!idle[i]) { why = "alloc"; goto out; }
        if (cap_register_clearance_grant_for_writer(grantor, CAP_JIT, proc_stripes(idle[i]), 0, 0x5E55u + i) < 0) {
            why = "a grant is refused because others wait"; goto out;
        }
    }
    if (cap_pending_count() != MANY) { why = "every one of them waits"; goto out; }
    if (cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, proc_stripes(owner)) < 0 ||
        cap_redeem_grant_for_writer(owner, CAP_HOSTOWNER) < 0) {
        why = "the owner is kept out by grants of others"; goto out;
    }
    // Each takes its own, whatever the order, and leaves the rest alone.
    for (u32 i = MANY; i-- > 0;) {
        if (cap_redeem_grant_for_writer(idle[i], CAP_JIT) < 0 ||
            idle[i]->legate_session_id != 0x5E55u + i || cap_pending_count() != (int)i) {
            why = "each Proc takes the grant that was made out to it"; goto out;
        }
    }
out:
    for (u32 i = 0; i < MANY; i++) { drop_test_proc(idle[i]); idle[i] = NULL; }
    drop_test_proc(owner);
    drop_test_proc(grantor);
    cap_pending_drop_all();
    TEST_ASSERT(why == NULL, why);
}

void test_devcap_grant_needs_a_living_target(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER | CAP_GRANT_CLEARANCE);
    struct Proc *target  = make_test_proc();
    struct Proc *gone    = make_test_proc();
    TEST_ASSERT(grantor && target && gone, "alloc");
    u64 stripes = proc_stripes(target), nobody = proc_stripes(gone);
    drop_test_proc(gone);

    TEST_EXPECT_EQ(cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, nobody), -1,
        "no hostowner grant for stripes that nobody carries");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(grantor, CAP_JIT, nobody, 0, 0x5E55), -1,
        "nor a clearance");
    target->state = PROC_STATE_ZOMBIE;
    long dead = cap_register_clearance_grant_for_writer(grantor, CAP_JIT, stripes, 0, 0x5E55);
    target->state = PROC_STATE_ALIVE;
    TEST_EXPECT_EQ(dead, -1, "nor one for a process that has ended");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "nothing waits");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(grantor, CAP_JIT, stripes, 0, 0x5E55),
        (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "control: alive, it gets one");

    drop_test_proc(target);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_grant_expires(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *target  = make_test_proc();
    TEST_ASSERT(grantor && target, "alloc");
    u64 before = timer_now_ns();
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(grantor, CAP_JIT, proc_stripes(target), 0, 0x5E55),
        (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "grant ok");
    u64 until = target->cap_grant.expiry_ns;
    TEST_ASSERT(until >= before + CAP_GRANT_EXPIRY_NS && until <= timer_now_ns() + CAP_GRANT_EXPIRY_NS,
        "it can be taken for the whole window and no longer");
    target->cap_grant.expiry_ns = timer_now_ns();
    TEST_EXPECT_EQ(cap_pending_count(), 0, "at its end it waits no more");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(target, CAP_JIT), -1, "and cannot be taken");
    TEST_EXPECT_EQ(target->caps & CAP_JIT, (caps_t)0, "nothing was gained");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(grantor, CAP_JIT, proc_stripes(target), 0, 0x5E56),
        (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "a new one goes in its place");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(target, CAP_JIT), (long)CAP_USE_WRITE_LEN,
        "control: in time, it is taken");

    drop_test_proc(target);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

static caps_t g_child_grant;
static void grant_child_thunk(void *arg) {
    (void)arg;
    __atomic_store_n(&g_child_grant, current_thread()->proc->cap_grant.cap_mask, __ATOMIC_RELEASE);
    exits("ok");
}

void test_devcap_grant_stays_with_its_proc(void) {
    cap_pending_drop_all();
    irq_state_t s = proc_table_lock_acquire();
    kproc()->cap_grant.cap_mask  = CAP_JIT;
    kproc()->cap_grant.expiry_ns = ~0ull;
    proc_table_lock_release(s);
    int before = cap_pending_count();
    __atomic_store_n(&g_child_grant, ~(caps_t)0, __ATOMIC_RELEASE);
    int pid = rfork(RFPROC, grant_child_thunk, NULL);
    int status = -1;
    int reaped = pid > 0 ? wait_pid(&status) : -1;
    cap_pending_drop_all();
    TEST_EXPECT_EQ(before, 1, "the parent's grant waits while it forks");
    TEST_ASSERT(pid > 0 && reaped == pid && status == 0, "a child was born and ended");
    TEST_EXPECT_EQ(__atomic_load_n(&g_child_grant, __ATOMIC_ACQUIRE), (caps_t)0,
        "and had no part in it");
}

void test_devcap_use_gate_no_console(void) {
    cap_pending_drop_all();
    // Set up: a grantor with CAP_GRANT_HOSTOWNER, a redeemer with no
    // console-attached.
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER);
    TEST_ASSERT(grantor != NULL, "alloc grantor");
    struct Proc *redeemer = make_test_proc();   // caps=0, no console
    TEST_ASSERT(redeemer != NULL, "alloc redeemer");

    u64 target = proc_stripes(redeemer);
    TEST_EXPECT_EQ(cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, target),
        (long)CAP_GRANT_WRITE_LEN, "grant ok");

    long rc = cap_redeem_grant_for_writer(redeemer, CAP_HOSTOWNER);
    TEST_EXPECT_EQ(rc, -1, "use rejected: writer not console-attached");
    TEST_EXPECT_EQ(redeemer->caps & CAP_HOSTOWNER, (u64)0,
        "redeemer did not gain CAP_HOSTOWNER");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_use_no_pending(void) {
    cap_pending_drop_all();
    struct Proc *p = make_test_proc_with_caps_console(0);
    TEST_ASSERT(p != NULL, "alloc");

    long rc = cap_redeem_grant_for_writer(p, CAP_HOSTOWNER);
    TEST_EXPECT_EQ(rc, -1, "use rejected: no pending grant");

    drop_test_proc(p);
}

void test_devcap_use_basic(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER);
    TEST_ASSERT(grantor != NULL, "alloc grantor");
    struct Proc *redeemer = make_test_proc_with_caps_console(0);
    TEST_ASSERT(redeemer != NULL, "alloc redeemer");

    u64 target = proc_stripes(redeemer);
    TEST_EXPECT_EQ(cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, target),
        (long)CAP_GRANT_WRITE_LEN, "grant ok");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "1 pending");

    long rc = cap_redeem_grant_for_writer(redeemer, CAP_HOSTOWNER);
    TEST_EXPECT_EQ(rc, (long)CAP_USE_WRITE_LEN, "use ok");
    TEST_EXPECT_NE(redeemer->caps & CAP_HOSTOWNER, (u64)0,
        "redeemer gained CAP_HOSTOWNER");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "pending consumed");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

// The precursor gate on the HOSTOWNER arm. The CLEARANCE arm reaches
// proc_become_legate_locked, whose own check would refuse a tainted writer even
// if this one were deleted; this arm ORs the capability onto the writer
// directly, so the check at the top of cap_redeem_grant_locked is the only thing
// standing between an image that has been under debug control and CAP_HOSTOWNER.
// test_devcap_use_basic is this test one variable away -- same fixtures, same
// grant, untainted writer, admitted -- so a blanket refusal cannot pass both.
void test_devcap_taint_refuses_hostowner_redeem(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER);
    struct Proc *redeemer = make_test_proc_with_caps_console(0);
    TEST_ASSERT(grantor && redeemer, "alloc the grantor and the redeemer");

    u64 target = proc_stripes(redeemer);
    TEST_EXPECT_EQ(cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, target),
        (long)CAP_GRANT_WRITE_LEN, "grant ok");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "1 pending");

    // Measured, not assumed: a fixture that arrived already tainted would
    // satisfy the refusal below for the wrong reason.
    bool premise = (__atomic_load_n(&redeemer->proc_flags, __ATOMIC_ACQUIRE)
                    & PROC_FLAG_DEBUG_TAINTED) == 0;
    __atomic_fetch_or(&redeemer->proc_flags, PROC_FLAG_DEBUG_TAINTED,
                      __ATOMIC_RELAXED);

    long rc = cap_redeem_grant_for_writer(redeemer, CAP_HOSTOWNER);

    TEST_ASSERT(premise, "premise: the redeemer starts untainted");
    TEST_EXPECT_EQ(rc, -1, "a debug-tainted writer is refused the HOSTOWNER redeem");
    TEST_EXPECT_EQ(redeemer->caps & CAP_HOSTOWNER, (u64)0,
        "the refused writer gained no CAP_HOSTOWNER");
    // The refusal returns before the grant lookup, so the grant must survive: a
    // gate that consumed it would let any tainted Proc deny the console holder
    // its own elevation.
    TEST_EXPECT_EQ(cap_pending_count(), 1, "the refusal did not consume the grant");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_use_one_shot(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER);
    TEST_ASSERT(grantor != NULL, "alloc grantor");
    struct Proc *redeemer = make_test_proc_with_caps_console(0);
    TEST_ASSERT(redeemer != NULL, "alloc redeemer");

    u64 target = proc_stripes(redeemer);
    cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, target);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(redeemer, CAP_HOSTOWNER),
        (long)CAP_USE_WRITE_LEN, "first use ok");

    // Second redeem with no fresh grant → -1.
    long rc = cap_redeem_grant_for_writer(redeemer, CAP_HOSTOWNER);
    TEST_EXPECT_EQ(rc, -1, "second use rejected: grant consumed");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_use_mismatched_cap(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_HOSTOWNER);
    TEST_ASSERT(grantor != NULL, "alloc grantor");
    struct Proc *redeemer = make_test_proc_with_caps_console(0);
    TEST_ASSERT(redeemer != NULL, "alloc redeemer");

    u64 target = proc_stripes(redeemer);
    cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, target);

    // Ask for a different (non-grantable) cap_mask → fail.
    long rc = cap_redeem_grant_for_writer(redeemer, CAP_HW_CREATE);
    TEST_EXPECT_EQ(rc, -1, "use mismatched cap rejected at gate");
    // Grant retained (not consumed by the failed redeem).
    TEST_EXPECT_EQ(cap_pending_count(), 1, "grant retained on mismatch");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_exit_clears_grant(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    TEST_ASSERT(grantor != NULL, "alloc grantor");
    struct Proc *target = make_test_proc();
    TEST_ASSERT(target != NULL, "alloc target");

    // Of the seat's kind: that one is also reached later by its target's stripes.
    u64 stripes = proc_stripes(target);
    TEST_EXPECT_EQ(seat_put(grantor, CAP_DAC_OVERRIDE, stripes, 0x5E55),
        (long)CAP_GRANT_IMPERIUM_WRITE_LEN, "a held grant waits");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "1 pending while the target lives");

    target->state = PROC_STATE_ZOMBIE;
    bool dead = seat_release(stripes, 0x5E55);
    target->state = PROC_STATE_ALIVE;
    TEST_EXPECT_EQ(dead, false, "a dead target's grant cannot be released");
    TEST_EXPECT_EQ(seat_release(stripes, 0x5E55), true, "control: alive, it is");
    drop_test_proc(target);
    TEST_EXPECT_EQ(cap_pending_count(), 0, "the grant went with its target");
    TEST_EXPECT_EQ(seat_release(stripes, 0x5E55), false, "and nothing is left to release");

    drop_test_proc(grantor);
}

// =============================================================================
// A-4a clearance grant/redeem -- the legate-creation half (the teardown half
// is exercised by test_proc.c's legate-teardown-walk tests, since the actual
// death fires at the EL0 die-check which kernel test threads never reach).
// =============================================================================

void test_devcap_clearance_grant_gate_no_cap(void) {
    cap_pending_drop_all();
    struct Proc *p = make_test_proc();   // caps = 0; lacks CAP_GRANT_CLEARANCE
    TEST_ASSERT(p != NULL, "alloc proc");

    long rc = cap_register_clearance_grant_for_writer(
        p, CAP_DAC_OVERRIDE, proc_stripes(p), 0, 0x5E55);
    TEST_EXPECT_EQ(rc, -1, "clearance grant rejected: lacks CAP_GRANT_CLEARANCE");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "pending count stays 0");
    p->caps = CAP_GRANT_CLEARANCE;
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, CAP_DAC_OVERRIDE, proc_stripes(p), 0, 0x5E55),
        (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "control: the capability alone was missing");

    drop_test_proc(p);
}

void test_devcap_clearance_grant_bad_args(void) {
    cap_pending_drop_all();
    struct Proc *p = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    TEST_ASSERT(p != NULL, "alloc");
    u64 mine = proc_stripes(p);

    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, CAP_DAC_OVERRIDE, 0, 0, 0x5E55), -1, "reject: target_stripes == 0");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, 0, mine, 0, 0x5E55), -1, "reject: cap_mask == 0");
    // CAP_HOSTOWNER is NOT in CAP_GRANTABLE_CLEARANCE (it stays on the
    // console-gated hostowner path).
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, CAP_HOSTOWNER, mine, 0, 0x5E55), -1,
        "reject: cap_mask not subset of CAP_GRANTABLE_CLEARANCE");
    // A fork-grantable cap is likewise not clearance-grantable.
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, CAP_HW_CREATE, mine, 0, 0x5E55), -1, "reject: fork-grantable cap");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, CAP_DAC_OVERRIDE, mine, 0, 0), -1, "reject: session_id == 0 sentinel");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, CAP_DAC_OVERRIDE, mine, 0, 0x100000000ull), -1,
        "reject: session_id exceeds u32");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "pending count stays 0");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        p, CAP_DAC_OVERRIDE, mine, 0, 0xFFFFFFFFull),
        (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "control: the same target takes a right one");

    drop_test_proc(p);
    cap_pending_drop_all();
}

void test_devcap_clearance_redeem_basic(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    TEST_ASSERT(grantor != NULL, "alloc grantor");
    // The redeemer is NOT console-attached -- a clearance redeem must NOT
    // require it (the key difference from the hostowner path).
    struct Proc *redeemer = make_test_proc();
    TEST_ASSERT(redeemer != NULL, "alloc redeemer");

    u64 target = proc_stripes(redeemer);
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, target, 0, 0x5E55),
        (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "clearance grant ok");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "1 pending");

    long rc = cap_redeem_grant_for_writer(redeemer, CAP_DAC_OVERRIDE);
    TEST_EXPECT_EQ(rc, (long)CAP_USE_WRITE_LEN, "clearance redeem ok (no console)");
    TEST_EXPECT_NE(redeemer->caps & CAP_DAC_OVERRIDE, (u64)0, "gained DAC_OVERRIDE");
    TEST_EXPECT_NE(redeemer->legate_scope_id, (u32)0, "became a legate (scope set)");
    TEST_EXPECT_EQ(redeemer->legate_session_id, (u32)0x5E55, "session recorded");
    TEST_EXPECT_EQ(redeemer->legate_valid_until, (u64)0, "valid_for 0 -> no deadline");
    TEST_EXPECT_NE(redeemer->proc_flags & PROC_FLAG_LEGATE_ROOT, (u32)0,
        "marked LEGATE_ROOT");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "pending consumed");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_clearance_audio_graph(void) {
    // N-3a-1: CAP_AUDIO_GRAPH (the Nocturne whole-sink clearance, I-46) is a
    // REAL grantable clearance -- register admits it (so it is a member of
    // CAP_GRANTABLE_CLEARANCE) and a redeem yields the bit in the redeemer's
    // live caps, with the negative control one variable away (an ungranted
    // peer never carries it -- the exact state nocturned's gate must deny).
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *redeemer = make_test_proc();   // caps = 0, no console
    struct Proc *control  = make_test_proc();   // caps = 0, never granted
    TEST_ASSERT(grantor && redeemer && control, "alloc");

    TEST_EXPECT_EQ(control->caps & CAP_AUDIO_GRAPH, (u64)0,
        "control never carries CAP_AUDIO_GRAPH");

    u64 target = proc_stripes(redeemer);
    // Register ADMITS CAP_AUDIO_GRAPH -> it is in CAP_GRANTABLE_CLEARANCE.
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        grantor, CAP_AUDIO_GRAPH, target, 0, 0x5E55),
        (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "audio-graph clearance grant ok");
    // Redeem (no console -- a clearance, not the hostowner path) yields the bit.
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(redeemer, CAP_AUDIO_GRAPH),
        (long)CAP_USE_WRITE_LEN, "audio-graph redeem ok (no console)");
    TEST_EXPECT_NE(redeemer->caps & CAP_AUDIO_GRAPH, (u64)0,
        "redeemer gained CAP_AUDIO_GRAPH");
    // Discrimination: the control, one variable apart, is unchanged.
    TEST_EXPECT_EQ(control->caps & CAP_AUDIO_GRAPH, (u64)0,
        "control still lacks CAP_AUDIO_GRAPH");

    drop_test_proc(control);
    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_clearance_self_restriction(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *redeemer = make_test_proc();
    TEST_ASSERT(grantor && redeemer, "alloc");

    u64 target = proc_stripes(redeemer);
    // Grant {DAC_OVERRIDE | CHOWN}; the redeemer self-restricts to DAC only.
    cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE | CAP_CHOWN, target, 0, 0x5E55);
    long rc = cap_redeem_grant_for_writer(redeemer, CAP_DAC_OVERRIDE);
    TEST_EXPECT_EQ(rc, (long)CAP_USE_WRITE_LEN, "redeem subset ok");
    TEST_EXPECT_NE(redeemer->caps & CAP_DAC_OVERRIDE, (u64)0, "gained DAC_OVERRIDE");
    TEST_EXPECT_EQ(redeemer->caps & CAP_CHOWN, (u64)0,
        "did NOT gain CHOWN (self-restricted below the grant)");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_clearance_redeem_beyond_grant(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *redeemer = make_test_proc();
    TEST_ASSERT(grantor && redeemer, "alloc");

    u64 target = proc_stripes(redeemer);
    // Grant only DAC_OVERRIDE; redeem asks for DAC_OVERRIDE | CHOWN (beyond).
    cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, target, 0, 0x5E55);
    long rc = cap_redeem_grant_for_writer(redeemer, CAP_DAC_OVERRIDE | CAP_CHOWN);
    TEST_EXPECT_EQ(rc, -1, "redeem beyond grant rejected");
    TEST_EXPECT_EQ(redeemer->caps & (CAP_DAC_OVERRIDE | CAP_CHOWN), (u64)0,
        "no cap gained on rejected redeem");
    TEST_EXPECT_EQ(redeemer->legate_scope_id, (u32)0, "not a legate (redeem failed)");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "grant retained on beyond-grant reject");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_clearance_one_shot(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *redeemer = make_test_proc();
    TEST_ASSERT(grantor && redeemer, "alloc");

    u64 target = proc_stripes(redeemer);
    cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, target, 0, 0x5E55);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(redeemer, CAP_DAC_OVERRIDE),
        (long)CAP_USE_WRITE_LEN, "first redeem ok");
    long rc = cap_redeem_grant_for_writer(redeemer, CAP_DAC_OVERRIDE);
    TEST_EXPECT_EQ(rc, -1, "second redeem rejected: grant consumed");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_clearance_cross_stripes(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *target   = make_test_proc();    // grant is FOR this one's stripes
    struct Proc *other    = make_test_proc();    // a DIFFERENT Proc tries to redeem
    TEST_ASSERT(grantor && target && other, "alloc");

    cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, proc_stripes(target), 0, 0x5E55);
    long rc = cap_redeem_grant_for_writer(other, CAP_DAC_OVERRIDE);
    TEST_EXPECT_EQ(rc, -1, "cross-stripes redeem rejected");
    TEST_EXPECT_EQ(other->legate_scope_id, (u32)0, "other did not become a legate");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "grant retained (wrong stripes)");

    drop_test_proc(other);
    drop_test_proc(target);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_clearance_valid_until(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *r1       = make_test_proc();
    struct Proc *r2       = make_test_proc();
    TEST_ASSERT(grantor && r1 && r2, "alloc");

    // valid_for > 0 -> legate_valid_until is a future deadline (> 0).
    cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, proc_stripes(r1), 1000000000000ull, 0x5E55);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(r1, CAP_DAC_OVERRIDE),
        (long)CAP_USE_WRITE_LEN, "redeem r1 ok");
    TEST_EXPECT_NE(r1->legate_valid_until, (u64)0,
        "valid_for > 0 -> a deadline was computed");

    // valid_for == 0 -> no deadline (scope ends only on root exit).
    cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, proc_stripes(r2), 0, 0x5E56);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(r2, CAP_DAC_OVERRIDE),
        (long)CAP_USE_WRITE_LEN, "redeem r2 ok");
    TEST_EXPECT_EQ(r2->legate_valid_until, (u64)0, "valid_for 0 -> no deadline");

    drop_test_proc(r2);
    drop_test_proc(r1);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_clearance_kind_isolation(void) {
    // A clearance grant then a hostowner re-register for the SAME stripes must
    // fully reset the entry to the hostowner kind -- a stale clearance flag
    // must NOT let a no-console writer redeem. Proves that a grant is
    // replaced as a whole.
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(
        CAP_GRANT_CLEARANCE | CAP_GRANT_HOSTOWNER);
    struct Proc *redeemer = make_test_proc();   // NOT console-attached
    TEST_ASSERT(grantor && redeemer, "alloc");

    u64 target = proc_stripes(redeemer);
    // First a clearance grant (no-console redeemable), then re-register a
    // hostowner grant over the SAME stripes.
    cap_register_clearance_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, target, 0, 0x5E55);
    TEST_EXPECT_EQ(cap_register_grant_for_writer(grantor, CAP_HOSTOWNER, target),
        (long)CAP_GRANT_WRITE_LEN, "re-register hostowner over same stripes");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "still 1 pending (replaced in place)");

    // The entry is now a HOSTOWNER grant -> redeem requires console. A
    // no-console redeem must fail (if the stale clearance kind had survived,
    // this would wrongly succeed without console).
    long rc = cap_redeem_grant_for_writer(redeemer, CAP_HOSTOWNER);
    TEST_EXPECT_EQ(rc, -1, "no-console hostowner redeem rejected (kind reset)");
    TEST_EXPECT_EQ(redeemer->caps & CAP_HOSTOWNER, (u64)0, "no CAP_HOSTOWNER gained");
    TEST_EXPECT_EQ(redeemer->legate_scope_id, (u32)0, "did NOT become a legate");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "grant retained (console gate)");

    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

// =============================================================================
// IM-2 imperium grant/redeem (IMPERIUM-DESIGN.md 11.4; specs/imperium.tla
// RedeemFresh / RedeemFurther / BuggyRedeemNest). The 40-byte propagating
// grant form, the two redeem arms and the nest refusal. The rfork FLOW half
// is test_caps.c's; the straggler close is test_proc.c's.
// =============================================================================

void test_devcap_imperium_grant_gate_and_bounds(void) {
    cap_pending_drop_all();
    struct Proc *nocap   = make_test_proc();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *target  = make_test_proc();
    TEST_ASSERT(nocap && grantor && target, "alloc nocap + grantor + target");
    u64 stripes = proc_stripes(target);

    // Writer gate: CAP_GRANT_CLEARANCE, exactly as the 32-byte form.
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        nocap, CAP_DAC_OVERRIDE, stripes, 0, 0x1A7, CAP_GRANT_FLAG_PROPAGATING),
        -1, "imperium grant rejected: writer lacks CAP_GRANT_CLEARANCE");
    // An unknown flag bit fails closed.
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, stripes, 0, 0x1A7, 1ull << 1),
        -1, "imperium grant rejected: unknown flag bit");
    // PROPAGATING is bounded to CAP_GRANTABLE_IMPERIUM: the clearances whose
    // heritability I-39 / I-42 / I-46 pin are refused WITH the flag ...
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_DEBUG, stripes, 0, 0x1A7, CAP_GRANT_FLAG_PROPAGATING),
        -1, "propagating CAP_DEBUG refused");
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_JIT, stripes, 0, 0x1A7, CAP_GRANT_FLAG_PROPAGATING),
        -1, "propagating CAP_JIT refused");
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_AUDIO_GRAPH, stripes, 0, 0x1A7, CAP_GRANT_FLAG_PROPAGATING),
        -1, "propagating CAP_AUDIO_GRAPH refused");
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE | CAP_JIT, stripes, 0, 0x1A7,
        CAP_GRANT_FLAG_PROPAGATING),
        -1, "propagating mixed mask (one bit outside) refused whole");
    // CAP_POWER is the other way round: a child has it by its mask, so only a scope that
    // takes its members along may give it.
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_POWER, stripes, 0, 0x1A7, 0),
        -1, "CAP_POWER refused in a plain clearance");
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(
        grantor, CAP_KILL | CAP_POWER, stripes, 0, 0x1A7),
        -1, "and beside another cap, in the 32-byte form");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "nothing registered by the refusals");
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_POWER, stripes, 0, 0x1A7, CAP_GRANT_FLAG_PROPAGATING),
        (long)CAP_GRANT_IMPERIUM_WRITE_LEN, "CAP_POWER in a propagating grant ok");
    // ... and admitted WITHOUT it: flags 0 through the 40-byte form is a plain
    // clearance grant.
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_JIT, stripes, 0, 0x1A7, 0),
        (long)CAP_GRANT_IMPERIUM_WRITE_LEN, "plain CAP_JIT via the 40-byte form ok");
    // The imperium level itself propagates.
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE | CAP_CHOWN | CAP_KILL, stripes, 0, 0x1A7,
        CAP_GRANT_FLAG_PROPAGATING),
        (long)CAP_GRANT_IMPERIUM_WRITE_LEN, "propagating imperium level ok");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "one pending (re-register replaced in place)");
    seat_cancel(stripes + 1, 0x1A7);
    seat_cancel(stripes, 0x1A8);
    TEST_EXPECT_EQ(cap_pending_count(), 1, "cancellation needs exact process and session");
    seat_cancel(stripes, 0x1A7);
    TEST_EXPECT_EQ(cap_pending_count(), 0, "failed graphical episode cancels unredeemed grant");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(target, CAP_DAC_OVERRIDE), -1,
                   "cancelled grant cannot elevate");

    TEST_EXPECT_EQ(seat_put(grantor, CAP_DAC_OVERRIDE, stripes, 0x1A9), (long)CAP_GRANT_IMPERIUM_WRITE_LEN,
        "graphical grant published held");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(target, CAP_DAC_OVERRIDE), -1,
        "requester cannot redeem before display restoration");
    TEST_EXPECT_EQ(seat_release(stripes + 1, 0x1A9), false, "wrong incarnation cannot release");
    TEST_EXPECT_EQ(seat_release(stripes, 0x1AA), false, "wrong session cannot release");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(target, CAP_DAC_OVERRIDE), -1,
        "wrong release left grant held");
    seat_cancel(stripes, 0x1A9);
    TEST_EXPECT_EQ(seat_release(stripes, 0x1A9), false, "failed restore cannot release cancelled grant");
    TEST_EXPECT_EQ(seat_put(grantor, CAP_DAC_OVERRIDE, stripes, 0x1AB), (long)CAP_GRANT_IMPERIUM_WRITE_LEN,
        "fresh graphical grant");
    TEST_EXPECT_EQ(seat_release(stripes, 0x1AB), true, "restore commits exact grant");
    TEST_EXPECT_EQ(seat_release(stripes, 0x1AB), false, "release is one-shot");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(target, CAP_DAC_OVERRIDE), (long)CAP_USE_WRITE_LEN,
        "restored grant redeems");

    drop_test_proc(target);
    drop_test_proc(grantor);
    drop_test_proc(nocap);
    cap_pending_drop_all();
}

void test_devcap_imperium_redeem_propagating(void) {
    cap_pending_drop_all();
    struct Proc *grantor  = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *redeemer = make_test_proc();
    TEST_ASSERT(grantor && redeemer, "alloc grantor + redeemer");
    u64 stripes = proc_stripes(redeemer);

    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE | CAP_CHOWN | CAP_KILL, stripes, 0, 0x1A7,
        CAP_GRANT_FLAG_PROPAGATING),
        (long)CAP_GRANT_IMPERIUM_WRITE_LEN, "propagating grant ok");
    // Self-restrict to DAC|CHOWN: the FLOWING set is the redeemed subset, not
    // the grant (I-2 at the redeem, carried into what descendants may get).
    long rc = cap_redeem_grant_for_writer(redeemer, CAP_DAC_OVERRIDE | CAP_CHOWN);
    TEST_EXPECT_EQ(rc, (long)CAP_USE_WRITE_LEN, "propagating redeem ok");
    TEST_EXPECT_EQ(redeemer->caps & CAP_ELEVATION_ONLY,
                   (u64)(CAP_DAC_OVERRIDE | CAP_CHOWN), "caps = the redeemed subset");
    TEST_EXPECT_NE(redeemer->legate_scope_id, (u32)0, "became a legate root");
    TEST_EXPECT_NE(redeemer->proc_flags & PROC_FLAG_LEGATE_ROOT, (u32)0, "ROOT flag set");
    TEST_EXPECT_EQ(redeemer->legate_caps, (u64)(CAP_DAC_OVERRIDE | CAP_CHOWN),
                   "legate_caps = what flows = the redeemed subset");
    TEST_EXPECT_EQ(redeemer->legate_flags, (u32)LEGATE_FLAG_PROPAGATING,
                   "the scope is PROPAGATING");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "grant consumed");

    // Control, one variable away: the same grant WITHOUT the flag yields a
    // plain scope -- legate_caps still records the set (a root's flowing set
    // exists whether or not it flows) and legate_flags is 0.
    struct Proc *plain = make_test_proc();
    TEST_ASSERT(plain != NULL, "alloc plain");
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE | CAP_CHOWN | CAP_KILL, proc_stripes(plain), 0,
        0x1A8, 0),
        (long)CAP_GRANT_IMPERIUM_WRITE_LEN, "plain grant (flags 0) ok");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(plain, CAP_DAC_OVERRIDE | CAP_CHOWN),
                   (long)CAP_USE_WRITE_LEN, "plain redeem ok");
    TEST_EXPECT_EQ(plain->legate_caps, (u64)(CAP_DAC_OVERRIDE | CAP_CHOWN),
                   "plain root records its set");
    TEST_EXPECT_EQ(plain->legate_flags, (u32)0, "plain scope does NOT propagate");

    // Flags isolation on re-register: a PROPAGATING grant replaced in place by
    // a plain one for the same stripes must redeem PLAIN -- `flags` goes with the
    // rest of what is replaced (the kind_isolation twin).
    struct Proc *replaced = make_test_proc();
    TEST_ASSERT(replaced != NULL, "alloc replaced");
    u64 rst = proc_stripes(replaced);
    cap_register_imperium_grant_for_writer(grantor, CAP_DAC_OVERRIDE, rst, 0, 0x1A9,
                                           CAP_GRANT_FLAG_PROPAGATING);
    TEST_EXPECT_EQ(cap_register_clearance_grant_for_writer(grantor, CAP_DAC_OVERRIDE, rst,
                                                           0, 0x1AA),
                   (long)CAP_GRANT_CLEARANCE_WRITE_LEN, "plain re-register over propagating");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "replaced in place");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(replaced, CAP_DAC_OVERRIDE),
                   (long)CAP_USE_WRITE_LEN, "redeem the replaced grant");
    TEST_EXPECT_EQ(replaced->legate_flags, (u32)0,
                   "a stale PROPAGATING flag does NOT survive a plain re-register");
    TEST_EXPECT_EQ(replaced->legate_session_id, (u32)0x1AA, "the replacing grant's session");

    drop_test_proc(replaced);
    drop_test_proc(plain);
    drop_test_proc(redeemer);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_imperium_nest_refused(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    TEST_ASSERT(grantor != NULL, "alloc grantor");

    // (a) A Proc in a PLAIN scope cannot redeem a PROPAGATING grant: refused
    //     without consuming, the scope untouched, no cap gained.
    struct Proc *plain = make_test_proc();
    TEST_ASSERT(plain != NULL, "alloc plain");
    u64 ps = proc_stripes(plain);
    cap_register_clearance_grant_for_writer(grantor, CAP_JIT, ps, 0, 0x2B1);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(plain, CAP_JIT),
                   (long)CAP_USE_WRITE_LEN, "plain CAP_JIT redeem ok (scope 1)");
    u32 s1 = plain->legate_scope_id;
    TEST_EXPECT_NE(s1, (u32)0, "plain is scoped");
    TEST_EXPECT_EQ(cap_register_imperium_grant_for_writer(
        grantor, CAP_DAC_OVERRIDE, ps, 0, 0x2B2, CAP_GRANT_FLAG_PROPAGATING),
        (long)CAP_GRANT_IMPERIUM_WRITE_LEN, "propagating grant registered");
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(plain, CAP_DAC_OVERRIDE), -1,
                   "propagating redeem by a scoped Proc REFUSED");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "the refused grant is NOT consumed");
    TEST_EXPECT_EQ(plain->legate_scope_id, s1, "scope unchanged (no re-tag)");
    TEST_EXPECT_EQ(plain->legate_flags, (u32)0, "still not propagating");
    TEST_EXPECT_EQ(plain->caps & CAP_DAC_OVERRIDE, (u64)0, "no DAC_OVERRIDE gained");
    cap_pending_drop_all();

    // (b) Nor can a propagating ROOT redeem a second propagating grant.
    struct Proc *root = make_test_proc();
    TEST_ASSERT(root != NULL, "alloc root");
    u64 rs = proc_stripes(root);
    cap_register_imperium_grant_for_writer(grantor, CAP_DAC_OVERRIDE, rs, 0, 0x2B3,
                                           CAP_GRANT_FLAG_PROPAGATING);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(root, CAP_DAC_OVERRIDE),
                   (long)CAP_USE_WRITE_LEN, "first propagating redeem ok");
    cap_register_imperium_grant_for_writer(grantor, CAP_CHOWN, rs, 0, 0x2B4,
                                           CAP_GRANT_FLAG_PROPAGATING);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(root, CAP_CHOWN), -1,
                   "second propagating redeem REFUSED (never nests)");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "not consumed");
    TEST_EXPECT_EQ(root->legate_caps, (u64)CAP_DAC_OVERRIDE, "flowing set unchanged");
    TEST_EXPECT_EQ(root->caps & CAP_CHOWN, (u64)0, "no CHOWN gained");
    cap_pending_drop_all();

    // (c) A MEMBER (scope tag, no ROOT flag) is refused too: the gate keys on
    //     the scope, not the root status.
    struct Proc *mem = make_test_proc();
    TEST_ASSERT(mem != NULL, "alloc member");
    __atomic_store_n(&mem->legate_scope_id, 0x77u, __ATOMIC_RELEASE);
    u64 ms = proc_stripes(mem);
    cap_register_imperium_grant_for_writer(grantor, CAP_KILL, ms, 0, 0x2B5,
                                           CAP_GRANT_FLAG_PROPAGATING);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(mem, CAP_KILL), -1,
                   "propagating redeem by a scope MEMBER refused");
    TEST_EXPECT_EQ(cap_pending_count(), 1, "not consumed");
    TEST_EXPECT_EQ(mem->legate_scope_id, (u32)0x77, "member tag unchanged");
    TEST_EXPECT_EQ(mem->caps & CAP_KILL, (u64)0, "no KILL gained");

    drop_test_proc(mem);
    drop_test_proc(root);
    drop_test_proc(plain);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

void test_devcap_further_redeem_keeps_scope(void) {
    cap_pending_drop_all();
    struct Proc *grantor = make_test_proc_with_caps(CAP_GRANT_CLEARANCE);
    struct Proc *root    = make_test_proc();
    TEST_ASSERT(grantor && root, "alloc grantor + root");
    u64 rs = proc_stripes(root);

    // Fresh: a propagating DAC|CHOWN scope with no deadline.
    cap_register_imperium_grant_for_writer(grantor, CAP_DAC_OVERRIDE | CAP_CHOWN, rs,
                                           0, 0x3C1, CAP_GRANT_FLAG_PROPAGATING);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(root, CAP_DAC_OVERRIDE | CAP_CHOWN),
                   (long)CAP_USE_WRITE_LEN, "fresh propagating redeem ok");
    u32 scope = root->legate_scope_id;
    TEST_EXPECT_NE(scope, (u32)0, "scoped");
    TEST_EXPECT_EQ(root->legate_valid_until, (u64)0, "no deadline yet");

    // Further: a plain CAP_JIT clearance with a 1 s window. The Proc gains the
    // cap and KEEPS its tag, root status, flowing set and propagating property
    // (the A-4a F2 re-tag is retired); the nonzero deadline replaces 0.
    cap_register_clearance_grant_for_writer(grantor, CAP_JIT, rs,
                                            1000ull * 1000ull * 1000ull, 0x3C2);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(root, CAP_JIT),
                   (long)CAP_USE_WRITE_LEN, "further CAP_JIT redeem ok");
    TEST_EXPECT_EQ(root->legate_scope_id, scope, "scope KEPT (no fresh tag)");
    TEST_EXPECT_NE(root->proc_flags & PROC_FLAG_LEGATE_ROOT, (u32)0, "still the root");
    TEST_EXPECT_EQ(root->legate_caps, (u64)(CAP_DAC_OVERRIDE | CAP_CHOWN),
                   "flowing set unchanged: JIT does NOT flow");
    TEST_EXPECT_EQ(root->legate_flags, (u32)LEGATE_FLAG_PROPAGATING, "still propagating");
    TEST_EXPECT_NE(root->caps & CAP_JIT, (u64)0, "gained CAP_JIT");
    TEST_EXPECT_EQ(root->legate_session_id, (u32)0x3C1, "session KEPT (the first)");
    u64 until1 = root->legate_valid_until;
    TEST_EXPECT_NE(until1, (u64)0, "the nonzero deadline replaced 0");
    TEST_EXPECT_EQ(cap_pending_count(), 0, "consumed");

    // Further again with a LONGER window: the earlier deadline wins.
    cap_register_clearance_grant_for_writer(grantor, CAP_KILL, rs,
                                            100ull * 1000ull * 1000ull * 1000ull, 0x3C3);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(root, CAP_KILL),
                   (long)CAP_USE_WRITE_LEN, "further CAP_KILL redeem ok");
    TEST_EXPECT_EQ(root->legate_valid_until, until1, "the EARLIER deadline wins over a later one");
    TEST_EXPECT_NE(root->caps & CAP_KILL, (u64)0, "gained CAP_KILL");
    TEST_EXPECT_EQ(root->legate_caps, (u64)(CAP_DAC_OVERRIDE | CAP_CHOWN),
                   "flowing set still unchanged");

    // And a SHORTER window shortens it.
    cap_register_clearance_grant_for_writer(grantor, CAP_DEBUG, rs, 1000ull, 0x3C4);
    TEST_EXPECT_EQ(cap_redeem_grant_for_writer(root, CAP_DEBUG),
                   (long)CAP_USE_WRITE_LEN, "further CAP_DEBUG redeem ok");
    TEST_ASSERT(root->legate_valid_until != 0u && root->legate_valid_until < until1,
                "a shorter window shortens the deadline");

    drop_test_proc(root);
    drop_test_proc(grantor);
    cap_pending_drop_all();
}

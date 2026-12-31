// A child born in a process group its spawner named, and with a terminal: SPAWN_EXT_JOB
// (docs/PTY-DESIGN.md, "A job at birth"). What is seen of a child here is what it was born
// with: it is held before its first instruction. That a watcher of the terminal hears of it
// is in test_pts.c.

#include "test.h"

#include <thylacine/9p_client.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/caps.h>
#include <thylacine/dev9p.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/notes.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/pts.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/stalk.h>
#include <thylacine/syscall.h>
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uaccess.h"

#define SJ_BUDGET_NS TEST_FAR_NS
#define SJ_NOBODY    0x7ffffff0u

// Each test is a Proc of its own, because it needs a session of its own. The first check
// that fails is what the test says; the Proc goes on, so that it cleans up.
static const char *volatile g_sj_why;
#define SJ_CHECK(cond, msg) do { if (!(cond) && !g_sj_why) g_sj_why = (msg); } while (0)

static void sj_run(void (*fn)(void *)) {
    g_sj_why = NULL;
    int pid = rfork(RFPROC, fn, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    TEST_ASSERT(pid > 0 && got == pid && st == 0, "the spawner ran to its end");
    TEST_ASSERT(!g_sj_why, g_sj_why);
}

static int sj_spawn_perms(u32 perms, const struct proc_birth_job *job) {
    return sys_spawn_full_argv_env_for_proc(current_thread()->proc,
            "/bin/hello", 10, NULL, 0u, 0u, NULL, 0u, CAP_NONE, perms,
            false, 0u, 0u, NULL, 0u, NULL, 0u, 0u, SPAWN_DEBUG_HELD,
            NULL, 0u, 0u, false, NULL, 0u, NULL, false, NULL, false, job);
}
static int sj_spawn(const struct proc_birth_job *job) { return sj_spawn_perms(0u, job); }

// Lets a held child run to its end. It is not reaped, so it can still be asked about.
static bool sj_corpse(int pid) {
    struct Proc *c = pid > 0 ? proc_find_by_pid(pid) : NULL;
    if (!c) return false;
    irq_state_t s = proc_table_lock_acquire();
    proc_birth_hold_release_locked(c);
    proc_debug_resume(c);
    proc_table_lock_release(s);
    struct test_limit end = test_limit(SJ_BUDGET_NS);
    for (;;) {
        s = proc_table_lock_acquire();
        bool ended = c->state == PROC_STATE_ZOMBIE;
        proc_table_lock_release(s);
        if (ended) return true;
        if (!test_limit_left(&end)) return false;
        sched();
    }
}
static bool sj_end(int pid) {
    if (pid <= 0) return false;
    bool ended = sj_corpse(pid);
    if (!ended) {
        struct Proc *c = proc_find_by_pid(pid);
        irq_state_t s = proc_table_lock_acquire();
        if (c && c->state == PROC_STATE_ALIVE) proc_group_terminate(c, NOTE_SIG_KILL, "killed");
        proc_table_lock_release(s);
    }
    int st = -1;
    return wait_pid_for(pid, 0, &st) == pid && ended && st == 0;
}

static bool sj_in(int pid, u32 pgid, u32 sid) {
    struct Proc *self = current_thread()->proc;
    return pid > 0 && proc_getpgid(self, pid) == (int)pgid && proc_getsid(self, pid) == (int)sid;
}
// A session is not in the birth record: the child starts it, in the first steps it takes.
static bool sj_leads_a_session(int pid) {
    struct test_limit end = test_limit(SJ_BUDGET_NS);
    while (pid > 0 && proc_getsid(current_thread()->proc, pid) != pid && test_limit_left(&end)) sched();
    return sj_in(pid, (u32)pid, (u32)pid);
}
static bool sj_childless(void) {
    int st;
    return wait_pid_for(-1, WAIT_WNOHANG, &st) < 0;
}

// =============================================================================
// The group.
// =============================================================================

static void sj_groups(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 sid = (u32)proc_setsid(self);
    const u64 live = proc_total_created() - proc_total_destroyed();
    const struct proc_birth_job lead = { .pgid = 0 };
    int none = sj_spawn(NULL), first = sj_spawn(&lead);
    SJ_CHECK(sj_in(none, sid, sid), "control: without the tail, the spawner's group");
    SJ_CHECK(sj_in(first, (u32)first, sid), "it leads a new group, in the spawner's session");

    struct proc_birth_job join = { .pgid = (u32)first };
    int second = sj_spawn(&join);
    join.mint_if_gone = true;
    int third = sj_spawn(&join);
    SJ_CHECK(sj_in(second, (u32)first, sid), "another joins it");
    SJ_CHECK(sj_in(third, (u32)first, sid), "and so does one that could have led its own");
    bool ends = sj_end(none) && sj_end(first);
    int fourth = sj_spawn(&join);
    SJ_CHECK(sj_in(fourth, (u32)first, sid), "a group outlives the one that led it");

    // Every member has ended, and one is not reaped.
    ends = ends && sj_end(third) && sj_end(fourth) && sj_corpse(second);
    SJ_CHECK(proc_getpgid(self, second) == first, "premise: a corpse is still of its group");
    join.mint_if_gone = false;
    int gone = sj_spawn(&join);
    SJ_CHECK(gone == -T_E_ACCES, "which nobody can join any more");
    join.mint_if_gone = true;
    int own = sj_spawn(&join);
    SJ_CHECK(sj_in(own, (u32)own, sid), "one that may leads its own instead");
    ends = ends && sj_end(second) && sj_end(own);

    struct proc_birth_job bad = { .pgid = SJ_NOBODY };
    int nobody = sj_spawn(&bad);
    SJ_CHECK(nobody == -T_E_ACCES, "nor a group that never was");
    struct Proc *far = proc_alloc();
    SJ_CHECK(far != NULL, "fixture: a Proc of another session");
    if (far) {
        proc_test_link(far);
        SJ_CHECK(proc_pgrp_in_session(far->pgid, far->sid) && far->sid != sid, "premise: with a live group");
        bad.pgid = far->pgid;
        nobody = sj_spawn(&bad);
        SJ_CHECK(nobody == -T_E_ACCES, "nor one in another session");
        bad.mint_if_gone = true;
        own = sj_spawn(&bad);
        SJ_CHECK(sj_in(own, (u32)own, sid), "there too it leads its own");
        ends = ends && sj_end(own);
        proc_test_unlink(far);
        far->state = PROC_STATE_ZOMBIE;
        proc_free(far);
    }
    SJ_CHECK(ends, "every child ran and ended");
    SJ_CHECK(sj_childless(), "no refusal left a child");
    SJ_CHECK(proc_total_created() - proc_total_destroyed() == live, "nor a Proc that is nobody's");
    exits("ok");
}
void test_spawn_job_a_group(void) { sj_run(sj_groups); }

static void sj_leave(void *arg) { (void)arg; exits("ok"); }
static void sj_move(struct Proc *parent) { (void)proc_setsid(parent); }

// A peer thread of the spawner takes it to a new session while the child is being made.
static void sj_moves(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 was = self->sid;
    proc_rfork_test_set_link_hook(sj_move);
    int pid = rfork(RFPROC, sj_leave, NULL);
    proc_rfork_test_set_link_hook(NULL);
    const u32 now = (u32)self->pid;
    SJ_CHECK(was != now && self->sid == now && self->pgid == now, "premise: the spawner moved");
    SJ_CHECK(sj_in(pid, now, now), "the child is where its parent is when it is linked");
    int st = -1;
    SJ_CHECK(pid > 0 && wait_pid_for(pid, 0, &st) == pid && st == 0, "it ran and ended");
    exits("ok");
}
void test_spawn_job_where_its_parent_is(void) { sj_run(sj_moves); }

static int g_sj_redeemed;
static void sj_redeem(struct Proc *parent) {
    g_sj_redeemed = proc_become_legate(parent, CAP_POWER, 0x1A7u, 0, LEGATE_FLAG_PROPAGATING);
}

// A peer thread of the spawner redeems an imperium with CAP_POWER while a child is being made: the
// fork has seen the right and not the scope. The right is set by hand, since nothing can stop
// between the redeem's two stores.
static void sj_redeems(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    SJ_CHECK(self->legate_scope_id == 0u, "premise: the spawner is in no scope");
    __atomic_or_fetch(&self->caps, (caps_t)(CAP_POWER | CAP_LOCK_PAGES), __ATOMIC_ACQ_REL);
    int before = rfork_with_caps(RFPROC, sj_leave, NULL, CAP_ALL);
    g_sj_redeemed = -1;
    proc_rfork_test_set_link_hook(sj_redeem);
    int during = rfork_with_caps(RFPROC, sj_leave, NULL, CAP_ALL);
    proc_rfork_test_set_link_hook(NULL);
    int after = rfork_with_caps(RFPROC, sj_leave, NULL, CAP_ALL);
    const u32 scope = self->legate_scope_id;
    SJ_CHECK(g_sj_redeemed == 0 && scope != 0u, "premise: the redeem was taken");
    struct Proc *b = before > 0 ? proc_find_by_pid(before) : NULL;
    struct Proc *d = during > 0 ? proc_find_by_pid(during) : NULL;
    struct Proc *a = after > 0 ? proc_find_by_pid(after) : NULL;
    SJ_CHECK(b && d && a, "three children");
    if (b && d && a) {
        SJ_CHECK((b->caps & CAP_POWER) && b->legate_scope_id == 0u, "control: a fork carries the right");
        SJ_CHECK(!(d->caps & CAP_POWER) || d->legate_scope_id == scope, "no child has the right and no scope");
        SJ_CHECK(d->caps & CAP_LOCK_PAGES, "and it keeps what the redeem did not give");
        SJ_CHECK((a->caps & CAP_POWER) && a->legate_scope_id == scope && (a->legate_caps & CAP_POWER),
                 "a child of the scope has both");
    }
    int st = -1;
    for (int i = 0; i < 3; i++) (void)wait_pid(&st);
    exits("ok");
}
void test_spawn_job_a_redeem_meets_the_fork(void) { sj_run(sj_redeems); }

// =============================================================================
// A session.
// =============================================================================

static void sj_sessions(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 was = self->sid;
    const struct proc_birth_job lead = { .pgid = 0 };

    // A group's leader that moves on leaves the number to those who stay.
    SJ_CHECK(proc_setpgid(self, 0, 0) == 0 && self->pgid == (u32)self->pid, "premise: it leads a group");
    int stays = sj_spawn(NULL), other = sj_spawn(&lead);
    SJ_CHECK(sj_in(stays, (u32)self->pid, was) && sj_in(other, (u32)other, was), "premise: with a member, and another group");
    SJ_CHECK(proc_setpgid(self, 0, other) == 0, "premise: which it moves to");
    SJ_CHECK(proc_setsid(self) == -T_E_ACCES, "no session while a member has its number");
    SJ_CHECK(self->sid == was && self->pgid == (u32)other, "and the refusal moves nothing");
    bool ends = sj_corpse(stays);
    SJ_CHECK(proc_setsid(self) == -T_E_ACCES, "nor while a corpse has it");
    ends = sj_end(stays) && ends;
    SJ_CHECK(proc_setsid(self) == self->pid && self->sid == (u32)self->pid, "with nobody left it starts one");
    ends = sj_end(other) && ends;

    // A child that starts a session is not also given a group in this one.
    proc_mark_may_post_service(self);
    int alone = sj_spawn_perms(SPAWN_PERM_SESSION_HANGUP, NULL);
    SJ_CHECK(sj_leads_a_session(alone), "control: a child in a session of its own");
    ends = sj_end(alone) && ends;
    int both = sj_spawn_perms(SPAWN_PERM_SESSION_HANGUP, &lead);
    SJ_CHECK(both == -T_E_INVAL, "a session and a group to lead");
    if (both > 0) (void)sj_end(both);
    const struct proc_birth_job join = { .pgid = self->pgid };
    both = sj_spawn_perms(SPAWN_PERM_SESSION_HANGUP, &join);
    SJ_CHECK(both == -T_E_INVAL, "a session and a group to join");
    if (both > 0) (void)sj_end(both);
    SJ_CHECK(ends && sj_childless(), "every child ran and ended, and no refusal left one");
    exits("ok");
}
void test_spawn_job_a_session(void) { sj_run(sj_sessions); }

// What a login's session started ends with it: a member, one that left with setsid, the
// child of that one, and a leader of a session within. A Proc that no login started stays.
// A second session within ends first: its member goes with it, and one that left it (LS_OUT)
// only with the login's.
enum { LS_MEMBER, LS_LEFT, LS_ITS_CHILD, LS_WITHIN, LS_IN, LS_OUT, LS_OTHER, LS_N };
static struct { int pid; u32 sid, login_sid; } g_ls[LS_N];
static u32 g_ls_up, g_ls_told, g_ls_over, g_ls_first, g_ls_inner;

// Until its process is ended, the test is over, or its time is up.
static void ls_live(int who) {
    struct Proc *self = current_thread()->proc;
    g_ls[who].pid = self->pid;
    g_ls[who].sid = self->sid;
    g_ls[who].login_sid = self->login_sid;
    __atomic_or_fetch(&g_ls_up, 1u << who, __ATOMIC_ACQ_REL);
    struct test_limit end = test_limit(SJ_BUDGET_NS);
    bool told = false;
    while (!told && !__atomic_load_n(&g_ls_over, __ATOMIC_ACQUIRE) && test_limit_left(&end)) {
        told = __atomic_load_n(&self->group_exit_msg, __ATOMIC_ACQUIRE) != NULL;
        if (!told) sched();
    }
    if (told) __atomic_or_fetch(&g_ls_told, 1u << who, __ATOMIC_ACQ_REL);
    exits("ok");
}
static bool ls_wait(const u32 *word, u32 want) {
    struct test_limit end = test_limit(SJ_BUDGET_NS / 2);
    while ((__atomic_load_n(word, __ATOMIC_ACQUIRE) & want) != want && test_limit_left(&end)) sched();
    return (__atomic_load_n(word, __ATOMIC_ACQUIRE) & want) == want;
}
static void ls_member(void *arg) { (void)arg; ls_live(LS_MEMBER); }
static void ls_other(void *arg) { (void)arg; ls_live(LS_OTHER); }
static void ls_its_child(void *arg) { (void)arg; ls_live(LS_ITS_CHILD); }
static void ls_left(void *arg) {
    (void)arg;
    SJ_CHECK(proc_setsid(current_thread()->proc) > 0, "premise: a program leaves the session");
    SJ_CHECK(rfork(RFPROC, ls_its_child, NULL) > 0, "premise: and starts another");
    ls_live(LS_LEFT);
}
static void ls_within(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    SJ_CHECK(proc_setsid(self) > 0 && proc_arm_session_hangup(self), "premise: a session within the session");
    ls_live(LS_WITHIN);
}
static void ls_in(void *arg) { (void)arg; ls_live(LS_IN); }
static void ls_out(void *arg) {
    (void)arg;
    SJ_CHECK(proc_setsid(current_thread()->proc) > 0, "premise: a program leaves the session within");
    ls_live(LS_OUT);
}
static void ls_inner(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    SJ_CHECK(proc_setsid(self) > 0 && proc_arm_session_hangup(self), "premise: a second session within");
    __atomic_store_n(&g_ls_inner, (u32)self->pid, __ATOMIC_RELEASE);
    SJ_CHECK(rfork(RFPROC, ls_in, NULL) > 0 && rfork(RFPROC, ls_out, NULL) > 0, "premise: with two children");
    SJ_CHECK(ls_wait(&g_ls_up, (1u << LS_IN) | (1u << LS_OUT)), "premise: both are up");
    exits("ok");
}
static void ls_leader(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    SJ_CHECK(self->login_sid == 0, "premise: no login started this one");
    SJ_CHECK(proc_setsid(self) > 0 && proc_arm_session_hangup(self), "premise: a login's session");
    SJ_CHECK(self->login_sid == (u32)self->pid, "its leader has its own number");
    SJ_CHECK(rfork(RFPROC, ls_member, NULL) > 0 && rfork(RFPROC, ls_left, NULL) > 0 &&
             rfork(RFPROC, ls_within, NULL) > 0, "premise: three children");
    int st = -1;
    const int inner = rfork(RFPROC, ls_inner, NULL);
    SJ_CHECK(inner > 0 && wait_pid_for(inner, 0, &st) == inner && st == 0, "premise: a session within began and ended");
    SJ_CHECK(ls_wait(&g_ls_up, (1u << LS_N) - 1), "premise: all of them are up");
    (void)ls_wait(&g_ls_told, 1u << LS_IN);
    __atomic_store_n(&g_ls_first, __atomic_load_n(&g_ls_told, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    exits("ok");
}
void test_spawn_job_a_login_ends_all(void) {
    const u32 started = (1u << LS_OTHER) - 1;
    int st = -1;
    g_sj_why = NULL;
    g_ls_up = g_ls_told = g_ls_over = g_ls_first = g_ls_inner = 0;
    for (int i = 0; i < LS_N; i++) g_ls[i].pid = 0;
    const int other = rfork(RFPROC, ls_other, NULL), leader = rfork(RFPROC, ls_leader, NULL);
    const bool logout = leader > 0 && wait_pid_for(leader, 0, &st) == leader && st == 0;
    const bool all = ls_wait(&g_ls_told, started);
    const u32 told = __atomic_load_n(&g_ls_told, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_ls_over, 1u, __ATOMIC_RELEASE);
    // The orphans are the kernel's: these tests run before init is there to take them. Any
    // that is up by now is waited for; one that never came to say its pid is waited for as
    // any child, so that no later test meets it.
    bool reaped = true;
    for (int i = 0; i < LS_N; i++)
        reaped = g_ls[i].pid > 0 && wait_pid_for(g_ls[i].pid, 0, &st) == g_ls[i].pid && reaped;
    struct test_limit end = test_limit(SJ_BUDGET_NS / 2);
    while (!reaped && test_limit_left(&end) && wait_pid_for(-1, WAIT_WNOHANG, &st) >= 0) sched();

    TEST_ASSERT(!g_sj_why, g_sj_why);
    TEST_ASSERT(other > 0 && logout, "a login's session began and ended");
    TEST_ASSERT(reaped, "every Proc of the test ran and is reaped");
    for (int i = 0; i < LS_OTHER; i++)
        TEST_ASSERT(g_ls[i].login_sid == (u32)leader, "each has the login's number");
    TEST_ASSERT(g_ls[LS_LEFT].sid == (u32)g_ls[LS_LEFT].pid && g_ls[LS_ITS_CHILD].sid == g_ls[LS_LEFT].sid,
                "premise: two of them are in another session");
    TEST_ASSERT(g_ls[LS_IN].sid == g_ls_inner && g_ls_inner != 0 && g_ls_inner != (u32)leader,
                "premise: one is a member of a session within");
    TEST_ASSERT(g_ls_first & (1u << LS_IN), "whose own end ends it, though it has the login's number");
    TEST_ASSERT((g_ls_first & started) == (1u << LS_IN), "and nobody else, one that left it included");
    TEST_ASSERT(told & (1u << LS_OUT), "which ends with the login's session");
    TEST_ASSERT(told & (1u << LS_MEMBER), "control: a member is ended with the session");
    TEST_ASSERT(told & (1u << LS_LEFT), "and one that left it");
    TEST_ASSERT(told & (1u << LS_ITS_CHILD), "and what that one started");
    TEST_ASSERT(told & (1u << LS_WITHIN), "and one that leads a session of its own within it");
    TEST_ASSERT(all && g_ls[LS_OTHER].login_sid == 0 && !(told & (1u << LS_OTHER)), "what no login started stays");
}

// A child that was to start a session and leads a group by the time it would: another
// thread of its spawner can do that between its birth and its first step. It gets no
// session, so it is told not to run. One that leads no group is the control.
void test_spawn_job_a_refused_session(void) {
    struct Proc *c = proc_alloc();
    TEST_ASSERT(c != NULL, "alloc a synthetic child");
    c->state = PROC_STATE_ALIVE;
    c->sid  = 0;
    c->pgid = (u32)c->pid;
    const bool leads = apply_spawn_perms(c, SPAWN_PERM_SESSION_HANGUP);
    const u32 sid = c->sid, armed = c->proc_flags & PROC_FLAG_SESSION_HANGUP;
    c->pgid = 0;
    const bool follows = apply_spawn_perms(c, SPAWN_PERM_SESSION_HANGUP);
    const u32 sid2 = c->sid, armed2 = c->proc_flags & PROC_FLAG_SESSION_HANGUP;
    const u32 pid = (u32)c->pid;
    c->state = PROC_STATE_ZOMBIE;
    proc_free(c);

    TEST_ASSERT(!leads, "a child that leads its group is not to run as a session's");
    TEST_ASSERT(sid == 0 && armed == 0, "it has no session, and no hangup armed");
    TEST_ASSERT(follows, "control: the same child in its spawner's group");
    TEST_ASSERT(sid2 == pid && armed2 != 0, "control: it leads a session, with the hangup armed");
}

// =============================================================================
// The terminal.
// =============================================================================

enum { SJ_MASTER = 700, SJ_SLAVE = 701, SJ_MASTER2 = 710, SJ_SLAVE2 = 711 };

static struct SrvConn *sj_conn(struct Proc *self) {
    return srvconn_create(proc_stripes(self), self->pid, PRINCIPAL_INVALID, false,
                          proc_stripes(self), PRINCIPAL_INVALID, SRVCONN_MSIZE);
}
static void sj_drop_conn(struct SrvConn *cn) {
    if (!cn) return;
    srvconn_teardown(cn);
    srvconn_unref(cn);
}

static void sj_terminals(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 sid = (u32)proc_setsid(self);
    struct SrvConn *cn = sj_conn(self);
    s64 mine  = cn ? pts_mint(self, cn, SJ_MASTER) : -1;
    s64 other = cn ? pts_mint(self, cn, SJ_MASTER2) : -1;
    bool made = mine > 0 && other > 0 && pts_bind_slave(self, cn, SJ_SLAVE, (u64)mine) == 0 &&
                pts_bind_slave(self, cn, SJ_SLAVE2, (u64)other) == 0 &&
                pts_tty_acquire(self, cn, SJ_SLAVE) == 0;
    SJ_CHECK(made && pts_tty_get_fg(self, cn, SJ_SLAVE) == sid,
             "fixture: a terminal of the spawner's, with the spawner in front, and another");
#define SJ_FRONT() pts_tty_get_fg(self, cn, SJ_MASTER)
    struct proc_birth_job job = { .tty = cn, .tty_qid = SJ_SLAVE };
    int a = sj_spawn(&job);
    SJ_CHECK(sj_in(a, (u32)a, sid) && SJ_FRONT() == a, "a new group has the terminal");
    job.pgid = (u32)a;
    int b = sj_spawn(&job);
    SJ_CHECK(sj_in(b, (u32)a, sid) && SJ_FRONT() == a, "one that joins it leaves it there");
    SJ_CHECK(pts_tty_set_fg(self, cn, SJ_SLAVE, sid) == 0, "premise: the spawner takes it back");
    int c = sj_spawn(&job);
    SJ_CHECK(sj_in(c, (u32)a, sid) && SJ_FRONT() == a, "and gives it again");
    (void)pts_tty_set_fg(self, cn, SJ_SLAVE, sid);
    job.tty = NULL;
    int d = sj_spawn(&job);
    SJ_CHECK(sj_in(d, (u32)a, sid) && SJ_FRONT() == sid, "or does not, for a job behind it");

    job = (struct proc_birth_job){ .pgid = SJ_NOBODY, .tty = cn, .tty_qid = SJ_SLAVE };
    int no = sj_spawn(&job);
    SJ_CHECK(no == -T_E_ACCES && SJ_FRONT() == sid, "a refused child takes no terminal");
    job.mint_if_gone = true;
    int e = sj_spawn(&job);
    SJ_CHECK(sj_in(e, (u32)e, sid) && SJ_FRONT() == e, "one that led its own group instead has it");

    // Refused before there is a child.
    job = (struct proc_birth_job){ .tty = cn, .tty_qid = 999 };
    no = sj_spawn(&job);
    SJ_CHECK(no == -T_E_NOENT, "what is no terminal");
    job.tty_qid = SJ_SLAVE2;
    no = sj_spawn(&job);
    SJ_CHECK(no == -T_E_ACCES, "a terminal that is not the spawner's session's");

    // The same after that check, as when the terminal changes hands or ends just then.
    struct proc_birth birth = { .job = &job };
    int f = rfork_spawn_under(RFPROC, sj_leave, NULL, CAP_NONE, &birth);
    SJ_CHECK(sj_in(f, (u32)f, sid), "the child is born all the same");
    SJ_CHECK(pts_tty_get_fg(self, cn, SJ_MASTER2) == 0, "and that terminal is left alone");
    SJ_CHECK(pts_free(self, (u64)other) == 0, "premise: the terminal ends");
    int g = rfork_spawn_under(RFPROC, sj_leave, NULL, CAP_NONE, &birth);
    SJ_CHECK(sj_in(g, (u32)g, sid) && SJ_FRONT() == e, "nor does one that has ended stop it");

    int st = -1;
    bool ends = sj_end(a) && sj_end(b) && sj_end(c) && sj_end(d) && sj_end(e) &&
                wait_pid_for(f, 0, &st) == f && wait_pid_for(g, 0, &st) == g;
    SJ_CHECK(ends && sj_childless(), "every child ended, and no refusal left one");
#undef SJ_FRONT
    // Last: the end of a session's terminal is told to the session.
    if (mine > 0) (void)pts_free(self, (u64)mine);
    sj_drop_conn(cn);
    exits("ok");
}
void test_spawn_job_a_terminal(void) { sj_run(sj_terminals); }

// =============================================================================
// The record's tail, with a terminal that a handle names.
// =============================================================================

static s64 sj_call2(u64 nr, u64 a, u64 b) {
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = a;
    x.regs[1] = b;
    x.regs[8] = nr;
    TEST_SYSCALL_DISPATCH(&x);
    return (s64)x.regs[0];
}
static s64 sj_call(u64 nr, u64 a) { return sj_call2(nr, a, 0); }
// Writes the record and `n` words of tails so that the record starts at `at`.
static s64 sj_record(u64 at, u64 name, u32 ext, const u64 *tails, u32 n) {
    struct sys_spawn_args a = { .name_va = name, .name_len = 10, .ext_flags = ext,
                                .debug_flags = SPAWN_DEBUG_HELD };
    if (uaccess_copy_out(at, &a, sizeof(a)) != 0) return -7777;
    if (n && uaccess_copy_out(at + sizeof(a), tails, n * sizeof(u64)) != 0) return -7777;
    return sj_call(SYS_SPAWN_FULL_ARGV, at);
}

// Rversion (msize 8192), then Rattach.
static void *g_sj_client_slot;
static u8    g_sj_rx[64];
struct Spoor *test_srv_file(struct SrvConn *cn, struct p9_client *cl,
                            struct p9_srvconn_transport *tr, bool *ready) {
    static const u8 script[] = {
        21,0,0,0,P9_RVERSION,255,255,0,32,0,0,8,0,'9','P','2','0','0','0','.','L',
        20,0,0,0,P9_RATTACH,0,0,P9_QTDIR,0,0,0,0,42,0,0,0,0,0,0,0,
    };
    srvconn_set_byte_mode(cn);
    if (p9_srvconn_transport_init(tr, cn) != 0) return NULL;
    if (p9_client_init(cl, 0, SRVCONN_MSIZE, p9_srvconn_transport_ops(tr), g_sj_rx,
                       sizeof(g_sj_rx)) != 0) return NULL;
    *ready = true;
    if (srvconn_server_send(cn, script, sizeof(script)) != (long)sizeof(script) ||
        p9_client_handshake(cl, NULL, 0, NULL, 0, 1001) != 0) return NULL;
    return dev9p_attach_client(cl, 0);
}

static u64 sj_two(u32 lo, u32 hi) { return (u64)hi << 32 | lo; }

static void sj_tail(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 sid = (u32)proc_setsid(self);
    struct SrvConn *cn = sj_conn(self);
    struct p9_client *cl = test_fixture(&g_sj_client_slot, sizeof(*cl));
    static struct p9_srvconn_transport tr;
    tr = (struct p9_srvconn_transport){ 0 };
    bool ready = false;
    struct Spoor *tty = cn && cl ? test_srv_file(cn, cl, &tr, &ready) : NULL;
    if (tty) tty->qid = (struct Qid){ .path = SJ_SLAVE };       // a terminal's slave side
    s64 mine = cn ? pts_mint(self, cn, SJ_MASTER) : -1;
    bool made = tty && mine > 0 && pts_bind_slave(self, cn, SJ_SLAVE, (u64)mine) == 0 &&
                pts_tty_acquire(self, cn, SJ_SLAVE) == 0;

    s64 u = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    struct Spoor *top = territory_root_ref(self->territory);
    struct Spoor *bin = top ? stalk(self, top, "/bin", 4, STALK_OPEN, 0) : NULL;
    if (top) spoor_clunk(top);
    struct MemoryAccount *acct = account_child(self->account);
    const u64 inc = acct ? acct->incarnation : 0;
    hidx_t dir = bin ? handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, bin) : -1;
    hidx_t ah  = acct ? handle_alloc(self, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, acct) : -1;
    hidx_t fd = -1, blind = -1;
    if (tty) {
        spoor_ref(tty);
        fd = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, tty);
        spoor_ref(tty);
        blind = handle_alloc(self, KOBJ_SPOOR, RIGHT_WRITE, tty);
    }
    // Not handle 0: without SPAWN_JOB_FOREGROUND that is what the field must hold.
    made = made && u > 0 && dir >= 0 && ah >= 0 && fd > 0 && blind > 0 &&
           uaccess_copy_out((u64)u, "/bin/hello", 10) == 0 && uaccess_copy_out((u64)u + 16, "A=1", 4) == 0;
    SJ_CHECK(made, "fixture: a handle for the spawner's terminal");
    if (!made) exits("fixture");
    const int refs = __atomic_load_n(&tty->ref, __ATOMIC_ACQUIRE);
    const u64 name = (u64)u, at = (u64)u + 512;
    const u32 J = SPAWN_EXT_JOB, FG = SPAWN_JOB_FOREGROUND;
    u64 t[10];

    t[0] = sj_two(0, 1u << 2); t[1] = 0;
    SJ_CHECK(sj_record(at, name, J, t, 2) == -1, "a flag that nobody knows");
    t[0] = 0; t[1] = sj_two(0, 1);
    SJ_CHECK(sj_record(at, name, J, t, 2) == -1, "a word that must be 0");
    t[0] = 1u << 31; t[1] = 0;
    SJ_CHECK(sj_record(at, name, J, t, 2) == -T_E_INVAL, "no group is negative");
    t[0] = 0; t[1] = (u32)fd;
    SJ_CHECK(sj_record(at, name, J, t, 2) == -T_E_INVAL, "a terminal, and no word of what for");
    SJ_CHECK(sj_record((u64)u + PAGE_SIZE - sizeof(struct sys_spawn_args), name, J, NULL, 0) ==
                 -T_E_FAULT, "a tail that is not there");
    t[0] = sj_two(0, FG); t[1] = 900;
    SJ_CHECK(sj_record(at, name, J, t, 2) == -T_E_INVAL, "no such handle");
    t[1] = (u32)dir;
    SJ_CHECK(sj_record(at, name, J, t, 2) == -T_E_INVAL, "a directory is no terminal");
    t[1] = (u32)blind;
    SJ_CHECK(sj_record(at, name, J, t, 2) == -T_E_INVAL, "nor a handle that may not read it");
    t[1] = (u32)fd;
    tty->qid.path = 999;
    SJ_CHECK(sj_record(at, name, J, t, 2) == -T_E_NOENT, "nor another file of that server");
    tty->qid.path = SJ_SLAVE;
    t[0] = sj_two(SJ_NOBODY, FG);
    SJ_CHECK(sj_record(at, name, J, t, 2) == -T_E_ACCES, "a group that never was");
    SJ_CHECK(sj_childless(), "no refusal left a child");
    SJ_CHECK(pts_tty_get_fg(self, cn, SJ_MASTER) == sid, "or moved the terminal");

    // Alone; then after every tail that can go with it, each read at its place.
    t[0] = sj_two(0, FG);
    int a = (int)sj_record(at, name, J, t, 2);
    SJ_CHECK(sj_in(a, (u32)a, sid) && pts_tty_get_fg(self, cn, SJ_MASTER) == a, "a new group, and the terminal");
    SJ_CHECK(sj_call2(SYS_TTY_SET_FG, (u32)fd, TTY_SET_FG_IF(sid, sid)) == -T_E_BUSY &&
                 pts_tty_get_fg(self, cn, SJ_MASTER) == a, "which a call that expects another in front leaves there");
    SJ_CHECK(sj_call2(SYS_TTY_SET_FG, (u32)fd, TTY_SET_FG_IF(sid, a)) == 0 &&
                 pts_tty_get_fg(self, cn, SJ_MASTER) == sid, "and one that expects it takes");
    SJ_CHECK(sj_call2(SYS_TTY_SET_FG, (u32)fd, (u32)a) == 0 &&
                 pts_tty_get_fg(self, cn, SJ_MASTER) == a, "a call that expects nothing gives it back");
    t[0] = sj_two(SJ_NOBODY, SPAWN_JOB_MINT_IF_GONE); t[1] = 0;
    int b = (int)sj_record(at, name, J, t, 2);
    SJ_CHECK(sj_in(b, (u32)b, sid) && pts_tty_get_fg(self, cn, SJ_MASTER) == a, "its own group, without it");
    const u32 mid = SPAWN_EXT_THREADS | SPAWN_EXT_ENV | SPAWN_EXT_ACCOUNT;
    t[0] = name; t[1] = 4;                      // cwd "/bin"
    t[2] = 7;                                   // seven threads
    t[3] = name + 16; t[4] = 4;                 // "A=1" and its NUL
    t[5] = (u32)ah; t[6] = inc;
    t[7] = sj_two((u32)a, FG); t[8] = (u32)fd;
    (void)pts_tty_set_fg(self, cn, SJ_SLAVE, sid);
    int c = (int)sj_record(at, name, SPAWN_EXT_CWD | mid | J, t, 9);
    struct Proc *cp = c > 0 ? proc_find_by_pid(c) : NULL;
    SJ_CHECK(sj_in(c, (u32)a, sid) && pts_tty_get_fg(self, cn, SJ_MASTER) == a, "after a cwd and three others");
    SJ_CHECK(cp && cp->account == acct && cp->thread_budget == 7, "which are read as before");
    t[0] = 7;
    t[1] = name + 16; t[2] = 4;
    t[3] = (u32)ah; t[4] = inc;
    t[5] = (u32)dir;                            // a root
    t[6] = sj_two(0, FG); t[7] = (u32)fd;
    int d = (int)sj_record(at, name, mid | SPAWN_EXT_ROOT | J, t, 8);
    SJ_CHECK(sj_in(d, (u32)d, sid) && pts_tty_get_fg(self, cn, SJ_MASTER) == d, "and after a root");
    bool ends = sj_end(a) && sj_end(b) && sj_end(c) && sj_end(d);
    SJ_CHECK(ends && sj_childless(), "every child ran and ended");
    SJ_CHECK(__atomic_load_n(&tty->ref, __ATOMIC_ACQUIRE) == refs, "nothing holds the terminal's file any more");

    (void)handle_close(self, fd);
    (void)handle_close(self, blind);
    spoor_clunk(tty);
    if (ready) {
        (void)p9_client_close(cl);
        p9_client_destroy(cl);
    }
    p9_srvconn_transport_destroy(&tr);
    (void)pts_free(self, (u64)mine);
    sj_drop_conn(cn);
    exits("ok");
}
void test_spawn_job_the_tail(void) { sj_run(sj_tail); }

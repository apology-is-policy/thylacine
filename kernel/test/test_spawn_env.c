// SYS_SPAWN_FULL_ARGV's environment tail (ARCH 9.7; dec-2026-10-28-spawn-env):
// the spawner builds the child's environment before any child exists, and the
// child installs it before exec projects it.
//
//   spawn_env.block_parse        env_from_block: the records become the group,
//                                a later record replaces an earlier one, and
//                                each malformed or oversized block answers its
//                                errno
//   spawn_env.install_refills    env_install empties and refills an existing
//                                group in place (same struct, same devno, fresh
//                                ids) and publishes into a Proc with none
//   spawn_env.child_gets_block   a held child's /env is exactly the block, and so
//                                is the envp its exec frame carries; with no
//                                tail it is a copy of the spawner's; an empty
//                                block is an empty environment; the spawner's
//                                own /env never changes
//   spawn_env.refusals           a refused block makes no child and leaves the
//                                spawner's /env alone
//
// The handler's half -- the tail read from user memory only when ext_flags
// announces it, at the offset the earlier tails leave -- is joey's spawn-env
// probe, which drives the real ABI.

#include "test.h"

#include <thylacine/caps.h>
#include <thylacine/env.h>
#include <thylacine/errno.h>
#include <thylacine/notes.h>
#include <thylacine/memaccount.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/exec.h>
#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/page.h>
#include <thylacine/vma.h>
#include <thylacine/vivarium.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/uaccess.h"
#include "../../mm/slub.h"          // kmalloc: the over-long value

#define SE_BUDGET_NS TEST_FAR_NS
#define SE_RENDER_MAX 512

static struct Proc *semk(void) { return proc_alloc(); }
static void sedrop(struct Proc *p) { if (!p) return; p->state = PROC_STATE_ZOMBIE; proc_free(p); }

static bool se_bytes_eq(const char *a, const char *b, long n) {
    for (long i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}

// env_from_block over `len` bytes of `block`, installed into a fresh Proc and
// rendered back into `out`. The rendered length, or -1 when the block is
// refused (its errno in *err).
static long se_parse_render(const char *block, u32 len, int *err, char *out) {
    *err = 0;
    struct Env *e = env_from_block(block, len, err);
    if (!e) return -1;
    struct Proc *p = semk();
    if (!p) { env_discard(e); return -2; }
    env_install(p, e);
    long n = env_render_environ(p, 0, out, SE_RENDER_MAX);
    sedrop(p);
    return n;
}

// =============================================================================
// spawn_env.block_parse
// =============================================================================

// n records "Vk=1" for k = 0..n-1 into buf; the block's length.
static u32 se_many(char *buf, int n) {
    u32 o = 0;
    for (int k = 0; k < n; k++) {
        buf[o++] = 'V';
        if (k >= 100) buf[o++] = (char)('0' + k / 100);
        if (k >= 10)  buf[o++] = (char)('0' + (k / 10) % 10);
        buf[o++] = (char)('0' + k % 10);
        buf[o++] = '=';
        buf[o++] = '1';
        buf[o++] = '\0';
    }
    return o;
}

void test_spawn_env_block_parse(void) {
    char out[SE_RENDER_MAX];
    int err;

    static const char two[] = "A=1\0BB=22\0";
    long n = se_parse_render(two, sizeof(two) - 1, &err, out);
    TEST_EXPECT_EQ(n, (long)sizeof(two) - 1, "two records render back whole");
    TEST_ASSERT(n > 0 && se_bytes_eq(out, two, n), "in record order");

    n = se_parse_render(NULL, 0, &err, out);
    TEST_EXPECT_EQ(n, 0L, "an empty block is an empty environment, not a refusal");

    static const char dup[] = "A=1\0B=2\0A=3\0";
    static const char dup_want[] = "A=3\0B=2\0";
    n = se_parse_render(dup, sizeof(dup) - 1, &err, out);
    TEST_EXPECT_EQ(n, (long)sizeof(dup_want) - 1, "a repeated name is one entry");
    TEST_ASSERT(n > 0 && se_bytes_eq(out, dup_want, n),
                "the later value wins, in the earlier record's place");

    static const char eqv[] = "A=b=c\0E=\0";
    n = se_parse_render(eqv, sizeof(eqv) - 1, &err, out);
    TEST_EXPECT_EQ(n, (long)sizeof(eqv) - 1, "a value may hold '=' and may be empty");
    TEST_ASSERT(n > 0 && se_bytes_eq(out, eqv, n), "first '=' ends the name");

    // Each refusal below is one variable away from an accepted control.
    static const char noeq[] = "A\0";
    TEST_EXPECT_EQ(se_parse_render(noeq, sizeof(noeq) - 1, &err, out), -1L, "no '=' refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "no '=' -> EINVAL");
    static const char noname[] = "=1\0";
    TEST_EXPECT_EQ(se_parse_render(noname, sizeof(noname) - 1, &err, out), -1L, "empty name refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "empty name -> EINVAL");
    static const char slash[] = "A/B=1\0";
    TEST_EXPECT_EQ(se_parse_render(slash, sizeof(slash) - 1, &err, out), -1L, "'/' in a name refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "'/' in a name -> EINVAL");
    // The dot names /env can never serve (a walk resolves them; create and
    // unlink refuse them), against ".a" and "...", which it can.
    static const char dots_ok[] = ".a=1\0...=2\0";
    n = se_parse_render(dots_ok, sizeof(dots_ok) - 1, &err, out);
    TEST_EXPECT_EQ(n, (long)sizeof(dots_ok) - 1, "\".a\" and \"...\" are names");
    static const char dot[] = ".=1\0";
    TEST_EXPECT_EQ(se_parse_render(dot, sizeof(dot) - 1, &err, out), -1L, "\".\" refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "\".\" -> EINVAL");
    static const char dotdot[] = "..=1\0";
    TEST_EXPECT_EQ(se_parse_render(dotdot, sizeof(dotdot) - 1, &err, out), -1L, "\"..\" refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "\"..\" -> EINVAL");
    static const char unterm[] = "A=1";
    TEST_EXPECT_EQ(se_parse_render(unterm, sizeof(unterm) - 1, &err, out), -1L, "unterminated refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "unterminated -> EINVAL");
    TEST_EXPECT_EQ(se_parse_render(NULL, 4, &err, out), -1L, "NULL block with a length refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "NULL block -> EINVAL");

    // Name length: ENV_NAME_MAX - 1 bytes fit (the name keeps its NUL); one more
    // does not.
    char nm[ENV_NAME_MAX + 4];
    for (u32 k = 0; k < ENV_NAME_MAX - 1; k++) nm[k] = 'N';
    nm[ENV_NAME_MAX - 1] = '=';
    nm[ENV_NAME_MAX] = '\0';
    n = se_parse_render(nm, ENV_NAME_MAX + 1, &err, out);
    TEST_EXPECT_EQ(n, (long)ENV_NAME_MAX + 1, "a name of ENV_NAME_MAX - 1 bytes is accepted");
    for (u32 k = 0; k < ENV_NAME_MAX; k++) nm[k] = 'N';
    nm[ENV_NAME_MAX] = '=';
    nm[ENV_NAME_MAX + 1] = '\0';
    TEST_EXPECT_EQ(se_parse_render(nm, ENV_NAME_MAX + 2, &err, out), -1L,
                   "a name of ENV_NAME_MAX bytes is refused");
    TEST_EXPECT_EQ(err, -(int)T_E_INVAL, "an over-long name -> EINVAL");

    // Value length: ENV_VALUE_MAX fits, one more is E2BIG. (Rendered into no
    // buffer: the accepted block is checked by its parse alone.)
    char *big = kmalloc(ENV_VALUE_MAX + 8, 0);
    TEST_ASSERT(big != NULL, "premise: the value buffer");
    big[0] = 'B'; big[1] = '=';
    for (u32 k = 0; k < ENV_VALUE_MAX; k++) big[2 + k] = 'v';
    big[2 + ENV_VALUE_MAX] = '\0';
    struct Env *ok = env_from_block(big, ENV_VALUE_MAX + 3, &err);
    TEST_ASSERT(ok != NULL, "a value of ENV_VALUE_MAX bytes is accepted");
    env_discard(ok);
    big[2 + ENV_VALUE_MAX] = 'v';
    big[3 + ENV_VALUE_MAX] = '\0';
    TEST_ASSERT(env_from_block(big, ENV_VALUE_MAX + 4, &err) == NULL,
                "a value of ENV_VALUE_MAX + 1 bytes is refused");
    TEST_EXPECT_EQ(err, -(int)T_E_2BIG, "an over-long value -> E2BIG");
    kfree(big);

    // Entry count: ENV_MAX_ENTRIES names fit, a duplicate among them is no new
    // entry, and one more name is E2BIG.
    char many[(ENV_MAX_ENTRIES + 2) * 8];
    u32 ml = se_many(many, ENV_MAX_ENTRIES);
    ok = env_from_block(many, ml, &err);
    TEST_ASSERT(ok != NULL, "ENV_MAX_ENTRIES names are accepted");
    env_discard(ok);
    static const char again[] = "V0=2";
    for (u32 k = 0; k < sizeof(again); k++) many[ml + k] = again[k];
    ok = env_from_block(many, ml + sizeof(again), &err);
    TEST_ASSERT(ok != NULL, "a repeat of a name already present is no new entry");
    env_discard(ok);
    ml = se_many(many, ENV_MAX_ENTRIES + 1);
    TEST_ASSERT(env_from_block(many, ml, &err) == NULL, "ENV_MAX_ENTRIES + 1 names are refused");
    TEST_EXPECT_EQ(err, -(int)T_E_2BIG, "one name too many -> E2BIG");
}

// =============================================================================
// spawn_env.install_refills
// =============================================================================

void test_spawn_env_install_refills(void) {
    char out[SE_RENDER_MAX];
    int err;
    struct Proc *p = semk();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 a = env_create(p, "A", 1);
    u64 z = env_create(p, "Z", 1);
    TEST_ASSERT(a != 0 && z != 0, "premise: an existing group A, Z");
    (void)env_write(p, a, 0, "old", 3);
    (void)env_write(p, z, 0, "zz", 2);
    struct Env *before = p->env;
    u64 devno = env_devno(p);
    u64 last_id = before->next_id - 1;

    static const char blk[] = "B=2\0A=1\0";
    struct Env *e = env_from_block(blk, sizeof(blk) - 1, &err);
    TEST_ASSERT(e != NULL, "premise: the block parses");
    env_install(p, e);

    long n = env_render_environ(p, 0, out, SE_RENDER_MAX);
    TEST_EXPECT_EQ(n, (long)sizeof(blk) - 1, "the group is exactly the block");
    TEST_ASSERT(n > 0 && se_bytes_eq(out, blk, n), "in the block's order; Z is gone");
    TEST_ASSERT(p->env == before, "the same Env struct: refilled, never swapped");
    TEST_EXPECT_EQ(env_devno(p), devno, "the group keeps its device number");
    TEST_EXPECT_EQ(p->env->count, 2, "two live entries");
    TEST_ASSERT(env_lookup(p, "A", 1) > last_id && env_lookup(p, "B", 1) > last_id,
                "new entries take ids past every id the group issued");
    TEST_EXPECT_EQ(env_lookup(p, "Z", 1), (u64)0, "the old entry is gone by name");
    char v[8];
    TEST_EXPECT_EQ(env_read(p, a, 0, v, sizeof(v)), -1L,
                   "the old A's id no longer resolves (monotonic ids)");
    sedrop(p);

    // A Proc with no group adopts the built one.
    struct Proc *q = semk();
    TEST_ASSERT(q != NULL && q->env == NULL, "premise: a Proc with no group");
    e = env_from_block(blk, sizeof(blk) - 1, &err);
    TEST_ASSERT(e != NULL, "premise: the block parses again");
    env_install(q, e);
    TEST_ASSERT(q->env == e, "the built group is published as the Proc's");
    n = env_render_environ(q, 0, out, SE_RENDER_MAX);
    TEST_EXPECT_EQ(n, (long)sizeof(blk) - 1, "and holds the block");
    sedrop(q);
}

// =============================================================================
// spawn_env.child_gets_block and spawn_env.refusals
// =============================================================================

// A held spawn of /bin/hello with an environment tail (env_set false: none). The
// child parks before its first instruction, after its thunk installed the group
// and exec projected it.
static int se_spawn_path(const char *path, size_t path_len, bool env_set,
                         const char *blk, u32 len) {
    return sys_spawn_full_argv_env_for_proc(current_thread()->proc,
            path, path_len, NULL, 0u, 0u, NULL, 0u, CAP_NONE, 0u,
            false, 0u, 0u, NULL, 0u, NULL, 0u, 0u, SPAWN_DEBUG_HELD,
            NULL, 0u, 0u, env_set, blk, len, NULL, false, NULL, false, NULL);
}

static int se_spawn_held(bool env_set, const char *blk, u32 len) {
    return se_spawn_path("/bin/hello", 10, env_set, blk, len);
}

// The held child's environment rendered into out; -1 when it is gone.
static long se_child_env(int pid, char *out) {
    struct Proc *c = (pid > 0) ? proc_find_by_pid(pid) : NULL;
    return c ? env_render_environ(c, 0, out, SE_RENDER_MAX) : -1;
}

// The top page of a held child's stack, where exec put its frame's strings.
// exec fills the stack Burrow's slot and leaves the PTE to the first fault, so
// the child's page tables show a hole until it runs: read the slot itself,
// under the space's lock, while the held child runs nothing. PAGE_SIZE, 0 when
// the slot is not resident, or -1 when the child is gone.
static long se_child_frame(int pid, u8 *out) {
    struct Proc *c = (pid > 0) ? proc_find_by_pid(pid) : NULL;
    if (!c || !c->as) return -1;
    u64 va = EXEC_USER_STACK_TOP - PAGE_SIZE;
    long n = 0;
    irq_state_t s = spin_lock_irqsave(&c->as->lock);
    struct Vma *v = vma_lookup_in(c->as, va);
    struct page *pg = (v && v->burrow)
        ? burrow_lazy_slot_for_test(v->burrow,
                                    (size_t)((v->burrow_offset + (va - v->vaddr_start)) / PAGE_SIZE))
        : NULL;
    if (pg) {
        const u8 *src = (const u8 *)pa_to_kva(page_to_pa(pg));
        for (u64 i = 0; i < PAGE_SIZE; i++) out[i] = src[i];
        n = (long)PAGE_SIZE;
    }
    spin_unlock_irqrestore(&c->as->lock, s);
    return n;
}

static bool se_holds(const u8 *hay, long n, const char *needle, long nl) {
    for (long i = 0; i + nl <= n; i++)
        if (se_bytes_eq((const char *)hay + i, needle, nl)) return true;
    return false;
}

// Release the held child and reap it within the budget; one still unreaped then
// is killed. The reaped pid, or <= 0.
static int se_release_and_reap(int pid) {
    if (pid <= 0) return -1;
    struct Proc *c = proc_find_by_pid(pid);
    if (c) {
        irq_state_t s = proc_table_lock_acquire();
        proc_birth_hold_release_locked(c);
        proc_debug_resume(c);
        proc_table_lock_release(s);
    }
    struct test_limit deadline = test_limit(SE_BUDGET_NS);
    for (int killed = 0;;) {
        int st = -1;
        int r = wait_pid_for(pid, WAIT_WNOHANG, &st);
        if (r != 0) return r;
        if (!test_limit_left(&deadline)) {
            if (killed) return 0;
            killed = 1;
            c = proc_find_by_pid(pid);
            irq_state_t s = proc_table_lock_acquire();
            if (c && c->state == PROC_STATE_ALIVE) proc_group_terminate(c, NOTE_SIG_KILL, "killed");
            proc_table_lock_release(s);
            deadline = test_limit(SE_BUDGET_NS);
        }
        sched();
    }
}

// Give the spawner a variable of its own, so "the child has the spawner's
// environment" and "the child has the block" cannot read alike. Its id, or 0.
static u64 se_spawner_mark(struct Proc *self) {
    u64 id = env_create(self, "SE_SPAWNER", 10);
    if (id != 0 && env_write(self, id, 0, "here", 4) != 4) return 0;
    return id;
}

void test_spawn_env_child_gets_block(void) {
    struct Proc *self = current_thread()->proc;
    char mine[SE_RENDER_MAX], mine_after[SE_RENDER_MAX];
    char c_blk[SE_RENDER_MAX], c_inh[SE_RENDER_MAX], c_emp[SE_RENDER_MAX], c_dup[SE_RENDER_MAX];
    u8 *f_blk = test_scratch(PAGE_SIZE), *f_inh = test_scratch(PAGE_SIZE);   // off the kstack
    if (!f_blk || !f_inh) return;
    static const char mark_rec[] = "SE_SPAWNER=here";   // with its NUL
    u64 mark = se_spawner_mark(self);
    long ml = env_render_environ(self, 0, mine, SE_RENDER_MAX);

    static const char blk[] = "SE_A=1\0SE_B=two\0";
    int p_blk = se_spawn_held(true, blk, sizeof(blk) - 1);
    long n_blk = se_child_env(p_blk, c_blk);
    long fn_blk = se_child_frame(p_blk, f_blk);
    // The child adopted the group the spawner built: its ids start at 1. A copy
    // refilled in place would count on from the spawner's ids (past
    // SE_SPAWNER's), and until the thunk ran it held the spawner's environment.
    struct Proc *c_blkp = (p_blk > 0) ? proc_find_by_pid(p_blk) : NULL;
    u64 id_blk = c_blkp ? env_lookup(c_blkp, "SE_A", 4) : 0;
    int r_blk = se_release_and_reap(p_blk);

    int p_inh = se_spawn_held(false, NULL, 0u);
    long n_inh = se_child_env(p_inh, c_inh);
    long fn_inh = se_child_frame(p_inh, f_inh);
    int r_inh = se_release_and_reap(p_inh);

    int p_emp = se_spawn_held(true, NULL, 0u);
    long n_emp = se_child_env(p_emp, c_emp);
    int r_emp = se_release_and_reap(p_emp);

    static const char dup[] = "SE_A=1\0SE_A=2\0";
    static const char dup_want[] = "SE_A=2\0";
    int p_dup = se_spawn_held(true, dup, sizeof(dup) - 1);
    long n_dup = se_child_env(p_dup, c_dup);
    int r_dup = se_release_and_reap(p_dup);

    long ma = env_render_environ(self, 0, mine_after, SE_RENDER_MAX);
    if (mark) (void)env_unset(self, "SE_SPAWNER", 10);

    TEST_ASSERT(mark != 0 && ml > 0, "premise: the spawner holds SE_SPAWNER=here");
    TEST_ASSERT(p_blk > 0, "a spawn with a block makes a child");
    TEST_EXPECT_EQ(n_blk, (long)sizeof(blk) - 1, "the child's environment is the block's size");
    TEST_ASSERT(n_blk > 0 && se_bytes_eq(c_blk, blk, n_blk),
                "and exactly the block: nothing of the spawner's carried over");
    TEST_EXPECT_EQ(id_blk, 1ull,
                   "the child's group is the built one, born empty (RFCENVG), not a refilled copy");
    // The frame: exec projected the group the thunk had already installed. The
    // inheriting child's frame is the control that the read sees a frame's
    // environment at all.
    TEST_EXPECT_EQ(fn_inh, (long)PAGE_SIZE, "premise: the inheriting child's frame page is resident");
    TEST_EXPECT_EQ(fn_blk, (long)PAGE_SIZE, "premise: the block child's frame page is resident");
    TEST_ASSERT(se_holds(f_inh, fn_inh, mark_rec, (long)sizeof(mark_rec)),
                "the control: an inheriting child's exec frame carries the spawner's variable");
    TEST_ASSERT(se_holds(f_blk, fn_blk, blk, (long)sizeof(blk) - 1),
                "the block child's exec frame carries the block");
    TEST_ASSERT(!se_holds(f_blk, fn_blk, mark_rec, (long)sizeof(mark_rec)),
                "and not the spawner's variable: installed before exec projected /env");
    TEST_ASSERT(p_inh > 0, "the control: a spawn with no tail makes a child");
    TEST_EXPECT_EQ(n_inh, ml, "with no tail the child's environment is the spawner's size");
    TEST_ASSERT(n_inh > 0 && se_bytes_eq(c_inh, mine, n_inh), "and a copy of it");
    TEST_ASSERT(p_emp > 0, "an empty block makes a child");
    TEST_EXPECT_EQ(n_emp, 0L, "whose environment is empty");
    TEST_ASSERT(p_dup > 0, "a block repeating a name makes a child");
    TEST_EXPECT_EQ(n_dup, (long)sizeof(dup_want) - 1, "holding the name once");
    TEST_ASSERT(n_dup > 0 && se_bytes_eq(c_dup, dup_want, n_dup), "with the later value");
    TEST_EXPECT_EQ(r_blk + r_inh + r_emp + r_dup, p_blk + p_inh + p_emp + p_dup,
                   "every child was reaped");
    TEST_ASSERT(ma == ml && se_bytes_eq(mine_after, mine, ml),
                "no spawn changed the spawner's own environment");
}

void test_spawn_env_refusals(void) {
    struct Proc *self = current_thread()->proc;
    char mine[SE_RENDER_MAX], mine_after[SE_RENDER_MAX];
    u64 mark = se_spawner_mark(self);
    long ml = env_render_environ(self, 0, mine, SE_RENDER_MAX);

    static const char noeq[] = "SE_A\0";
    static const char slash[] = "SE/A=1\0";
    static const char unterm[] = "SE_A=1";
    int r_noeq   = se_spawn_held(true, noeq, sizeof(noeq) - 1);
    int r_slash  = se_spawn_held(true, slash, sizeof(slash) - 1);
    int r_unterm = se_spawn_held(true, unterm, sizeof(unterm) - 1);
    // Past the data bound: refused on the length alone, before the block is read.
    static const char tiny[] = "SE_A=1\0";
    int r_big    = se_spawn_held(true, tiny, SYS_SPAWN_ENV_DATA_MAX + 1u);
    // The control, one variable away: the same tiny block at its true length.
    int ok       = se_spawn_held(true, tiny, sizeof(tiny) - 1);
    int r_ok     = se_release_and_reap(ok);

    // A valid block whose spawn fails after the group is built (no such
    // program): the group is freed with the refusal. Kernel tests run before
    // userspace, and a reap frees the child's group before its wait returns,
    // so nothing else makes or frees an Env meanwhile. The premise: the count
    // sees a built group and its free.
    int eerr = 0;
    u64 live0 = env_live_count();
    struct Env *probe = env_from_block(tiny, sizeof(tiny) - 1, &eerr);
    u64 live1 = env_live_count();
    env_discard(probe);
    u64 live2 = env_live_count();
    u64 live_before = env_live_count();
    int r_noexe  = se_spawn_path("/bin/se-no-such", 15, true, tiny, sizeof(tiny) - 1);
    // And one refused at the birth itself, past the group: a job that is not there.
    const struct proc_birth_job gone = { .pgid = 0x7fffff00u };
    int r_nojob  = sys_spawn_full_argv_env_for_proc(self, "/bin/hello", 10, NULL, 0u, 0u, NULL, 0u,
            CAP_NONE, 0u, false, 0u, 0u, NULL, 0u, NULL, 0u, 0u, SPAWN_DEBUG_HELD,
            NULL, 0u, 0u, true, tiny, sizeof(tiny) - 1, NULL, false, NULL, false, &gone);
    u64 live_after = env_live_count();

    int leaked = 0;
    int refused[6] = { r_noeq, r_slash, r_unterm, r_big, r_noexe, r_nojob };
    for (int i = 0; i < 6; i++)
        if (refused[i] > 0) { (void)se_release_and_reap(refused[i]); leaked++; }

    long ma = env_render_environ(self, 0, mine_after, SE_RENDER_MAX);
    if (mark) (void)env_unset(self, "SE_SPAWNER", 10);

    TEST_ASSERT(mark != 0 && ml > 0, "premise: the spawner holds SE_SPAWNER=here");
    TEST_EXPECT_EQ(r_noeq, -(int)T_E_INVAL, "a record with no '=' fails the spawn with EINVAL");
    TEST_EXPECT_EQ(r_slash, -(int)T_E_INVAL, "a name with '/' fails the spawn with EINVAL");
    TEST_EXPECT_EQ(r_unterm, -(int)T_E_INVAL, "an unterminated block fails the spawn with EINVAL");
    TEST_EXPECT_EQ(r_big, -(int)T_E_2BIG, "a block past SYS_SPAWN_ENV_DATA_MAX fails with E2BIG");
    TEST_ASSERT(ok > 0, "the control: the same block at its length spawns");
    TEST_EXPECT_EQ(r_ok, ok, "the control child was reaped");
    TEST_ASSERT(probe != NULL && live1 == live0 + 1 && live2 == live0,
                "premise: the live count sees a built group and its discard");
    TEST_ASSERT(r_noexe < 0, "a valid block for a program that does not exist makes no child");
    TEST_ASSERT(r_nojob < 0, "nor one for a job that is gone");
    TEST_EXPECT_EQ(live_after, live_before, "the group built for a spawn that then failed is freed");
    TEST_EXPECT_EQ(leaked, 0, "no refused spawn left a child to reap");
    TEST_ASSERT(ma == ml && se_bytes_eq(mine_after, mine, ml),
                "no spawn, refused or not, changed the spawner's environment");
}

// =============================================================================
// spawn_env.copies_are_counted_on_the_proc
// =============================================================================

// What a spawn and an exec keep while they look their program up, each by the smallest
// budget that serves it: 64 KiB of arguments, 32 KiB of environment, the directory, its
// landed name and the program's joined to it; an exec's path and that joined to its own.
enum { SC_SPAWN, SC_EXEC, SC_LINUX, SC_CALLS };
static struct { struct Proc *p; u64 va, away; u32 least[SC_CALLS], left, sound; s64 last[SC_CALLS], odd[3]; bool in; } g_sc;
#define SC_ARGV  0u
#define SC_ENV   ((u64)SYS_SPAWN_ARGV_DATA_MAX)
#define SC_REST  (SC_ENV + SYS_SPAWN_ENV_DATA_MAX)
struct sc_rest {
    struct sys_spawn_args    req;
    struct sys_spawn_ext_cwd cwd;
    struct sys_spawn_ext_env env;
    u64  linux_argv[9], linux_envp[2];
    char name[16], here[2];
};
static const char sc_name[] = "se-no-such";

static s64 sc_call(u32 k) {
    const u64 at = g_sc.va + SC_REST, name = at + __builtin_offsetof(struct sc_rest, name);
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = name;
    if (k == SC_SPAWN) {
        x.regs[8] = SYS_SPAWN_FULL_ARGV; x.regs[0] = at;
    } else if (k == SC_EXEC) {
        x.regs[8] = SYS_EXECVE;          x.regs[1] = sizeof(sc_name) - 1;
        x.regs[2] = g_sc.va + g_sc.away; x.regs[3] = SYS_SPAWN_ARGV_DATA_MAX; x.regs[4] = 8;
    } else {
        x.regs[8] = VIV_LINUX_EXECVE;
        x.regs[1] = at + __builtin_offsetof(struct sc_rest, linux_argv);
        x.regs[2] = at + __builtin_offsetof(struct sc_rest, linux_envp);
    }
    g_sc.p->phenotype = k == SC_LINUX ? PHENO_LINUX : PHENO_NATIVE;
    TEST_SYSCALL_DISPATCH(&x);
    g_sc.p->phenotype = PHENO_NATIVE;
    return (s64)x.regs[0];
}

static long sc_legs(void *arg) {
    (void)arg;
    struct Proc *p = g_sc.p;
    static struct sc_rest r;
    const u64 at = g_sc.va + SC_REST;
    r = (struct sc_rest){
        .req = { .name_va = at + __builtin_offsetof(struct sc_rest, name), .name_len = sizeof(sc_name) - 1,
                 .argv_data_va = g_sc.va + SC_ARGV, .argv_data_len = SYS_SPAWN_ARGV_DATA_MAX, .argc = 8,
                 .ext_flags = SPAWN_EXT_CWD | SPAWN_EXT_ENV },
        .cwd = { .cwd_va = at + __builtin_offsetof(struct sc_rest, here), .cwd_len = 1 },
        .env = { .env_va = g_sc.va + SC_ENV, .env_len = SYS_SPAWN_ENV_DATA_MAX },
        .linux_envp = { g_sc.va + SC_ENV, 0 },
        .here = "/",
    };
    for (u32 i = 0; i < sizeof(sc_name); i++) r.name[i] = sc_name[i];
    // Eight strings of 8 KiB, and one record of 32.
    bool in = test_user_pages_in(g_sc.va, SC_REST + sizeof(r));
    for (u64 b = 0; in && b < SC_REST; b++) {
        const u64 end = b < SC_ENV ? 8192u : SYS_SPAWN_ENV_DATA_MAX;
        in = uaccess_store_u8(g_sc.va + b, (b + 1u) % end == 0 ? 0 : b == SC_ENV + 1u ? '=' : 'x') == 0;
    }
    for (u32 i = 0; i < 8; i++) r.linux_argv[i] = g_sc.va + SC_ARGV + i * 8192u;
    g_sc.in = in && uaccess_copy_out(at, &r, sizeof(r)) == 0;
    // With no bounce budget left, so that what a path costs is counted here too.
    p->bounce_bytes = PROC_BOUNCE_MAX;
    const u32 whole = p->page_budget;
    for (u32 k = 0; g_sc.in && k < SC_CALLS; k++)
        for (u32 b = 1; b <= 40u; b++) {
            p->page_budget = b;
            s64 rc = g_sc.last[k] = sc_call(k);
            g_sc.left += p->call_pages;
            const bool refused = rc == -(s64)T_E_NOMEM || rc == -1;   // a spawn's arguments: -1
            g_sc.sound += refused;
            if (!refused) { g_sc.least[k] = b; break; }
        }
    p->page_budget = whole;
    // Refused with some of it in hand: records that cannot be read, no such directory,
    // and an exec's arguments that cannot be read.
    r.env.env_va += 1ull << 30;
    for (u32 i = 0; i < 2; i++) {
        g_sc.odd[i] = uaccess_copy_out(at, &r, sizeof(r)) == 0 ? sc_call(SC_SPAWN) : 0;
        g_sc.left  += p->call_pages;
        r.env.env_va = g_sc.va + SC_ENV;
        r.here[0]    = 'q';
    }
    g_sc.away   = 1ull << 30;
    g_sc.odd[2] = sc_call(SC_EXEC);
    g_sc.left  += p->call_pages + (u32)(p->bounce_bytes ^ PROC_BOUNCE_MAX);
    p->bounce_bytes = 0;
    return 0;
}

void test_spawn_env_copies_are_counted_on_the_proc(void) {
    for (size_t i = 0; i < sizeof(g_sc); i++) ((u8 *)&g_sc)[i] = 0;
    struct Proc *p = g_sc.p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const bool rooted = test_caught_root(p);
    g_sc.va = test_user_pages(p, SC_REST + sizeof(struct sc_rest));
    struct test_caught_leg leg = test_caught_run(g_sc.va && rooted ? p : NULL, sc_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);

    TEST_ASSERT(rooted && leg.joined && g_sc.in, "a thread of the Proc's own, a root, and the arguments");
    for (u32 k = 0; k < SC_CALLS; k++)
        TEST_EXPECT_EQ(g_sc.last[k], -(s64)T_E_NOENT, "served, each call finds no such program");
    TEST_EXPECT_EQ(g_sc.least[SC_SPAWN], 16u + 8u + 3u, "a spawn's: arguments, environment, three names");
    TEST_EXPECT_EQ(g_sc.least[SC_EXEC], 16u + 2u, "an exec's: arguments, two paths");
    TEST_EXPECT_EQ(g_sc.least[SC_LINUX], 16u + 8u + 2u, "Linux's, and its environment");
    TEST_EXPECT_EQ(g_sc.sound + SC_CALLS, g_sc.least[0] + g_sc.least[1] + g_sc.least[2],
                   "and each is refused below that");
    TEST_EXPECT_EQ(g_sc.odd[0], -(s64)T_E_FAULT, "records that cannot be read");
    TEST_EXPECT_EQ(g_sc.odd[1], -(s64)T_E_NOENT, "a directory that is not there");
    TEST_EXPECT_EQ(g_sc.odd[2], -(s64)T_E_FAULT, "arguments that cannot be read");
    TEST_EXPECT_EQ(g_sc.left, 0u, "served or refused, a call leaves nothing counted");
}

// =============================================================================
// spawn_env.one_image_at_a_time
// =============================================================================

// Threads of one Proc that exec at once build one image after the other: each is charged
// to a space of its own with the whole budget. The first stops in its load; the second
// waits, a caught note does not end that, and it builds once the first has failed. Then the
// first tries again: its turn was given back both times.
static struct {
    struct Proc *p;
    u64  va;
    u32  inside, most, builds, seen;
    bool open, exited;
    s64  first[2];
    struct Rendez gate;
} g_oi;
static const char oi_name[] = "/bin/hello";

static int oi_open(void *arg) { (void)arg; return __atomic_load_n(&g_oi.open, __ATOMIC_ACQUIRE); }

static int oi_build(struct Proc *p) {
    (void)p;
    const u32 in = __atomic_add_fetch(&g_oi.inside, 1u, __ATOMIC_ACQ_REL);
    if (in > g_oi.most) g_oi.most = in;
    if (__atomic_add_fetch(&g_oi.builds, 1u, __ATOMIC_ACQ_REL) == 1u) (void)sleep(&g_oi.gate, oi_open, NULL);
    __atomic_sub_fetch(&g_oi.inside, 1u, __ATOMIC_ACQ_REL);
    return -(int)T_E_IO;
}

static long oi_exec(void *arg) {
    (void)arg;
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[8] = SYS_EXECVE;
    x.regs[0] = g_oi.va;
    x.regs[1] = sizeof(oi_name) - 1;
    TEST_SYSCALL_DISPATCH(&x);
    return (long)x.regs[0];
}

static void oi_first(void) {
    g_oi.first[0] = uaccess_copy_out(g_oi.va, oi_name, sizeof(oi_name)) == 0 ? oi_exec(NULL) : 0;
    g_oi.first[1] = oi_exec(NULL);
    test_thread_park_terminal(&g_oi.exited);
}

static void oi_let_go(void *arg) {
    (void)arg;
    g_oi.seen = __atomic_load_n(&g_oi.builds, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_oi.open, true, __ATOMIC_RELEASE);
    (void)wakeup(&g_oi.gate);
}

void test_spawn_env_one_image_at_a_time(void) {
    for (size_t i = 0; i < sizeof(g_oi); i++) ((u8 *)&g_oi)[i] = 0;
    rendez_init(&g_oi.gate);
    struct Proc *p = g_oi.p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const bool rooted = test_caught_root(p);
    // Without a table no caught note ends any wait of a Proc.
    const bool caught = sys_note_dispose_for_proc(p, NOTE_NAME_INTERRUPT, NOTE_DISP_CAUGHT, 0) == 0;
    g_oi.va = test_user_pages(p, sizeof(oi_name));
    g_exec_build_for_test = oi_build;
    struct Thread *t = rooted && g_oi.va ? thread_create(p, oi_first) : NULL;
    const int tid = t ? t->tid : 0;
    if (t) ready(t);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (t && !(__atomic_load_n(&g_oi.builds, __ATOMIC_ACQUIRE) && test_thread_sleeping(p, tid)) &&
           test_limit_left(&dl))
        sched();
    const bool building = t && __atomic_load_n(&g_oi.inside, __ATOMIC_ACQUIRE) == 1u;
    struct test_caught_leg leg = test_caught_run(building ? p : NULL, oi_exec, NULL, oi_let_go, NULL, false);
    if (!g_oi.open) oi_let_go(NULL);                   // a second that did not wait let nobody go
    if (t && !leg.stranded) test_thread_join_reaped(p, tid, &g_oi.exited);
    g_exec_build_for_test = NULL;
    if (!t || g_oi.exited) test_caught_proc_free(p, &leg);

    TEST_ASSERT(rooted && building, "a thread of the Proc's own builds an image");
    TEST_ASSERT(caught && leg.posted, "and catches the note that comes");
    TEST_ASSERT(leg.parked && leg.rode_out && !leg.on_post, "a second waits, and a caught note does not end it");
    TEST_EXPECT_EQ(g_oi.seen, 1u, "it built nothing meanwhile");
    TEST_ASSERT(leg.joined, "and it went on once the first was done");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_IO, "to a build of its own");
    TEST_EXPECT_EQ(g_oi.first[0], -(s64)T_E_IO, "the first's failed");
    TEST_EXPECT_EQ(g_oi.first[1], -(s64)T_E_IO, "and it may try again");
    TEST_EXPECT_EQ(g_oi.builds, 3u, "three builds");
    TEST_EXPECT_EQ(g_oi.most, 1u, "never two at once");
}

// =============================================================================
// spawn_env.account_tail
// =============================================================================

static int se_spawn_under(struct MemoryAccount *account) {
    return sys_spawn_full_argv_env_for_proc(current_thread()->proc,
            "/bin/hello", 10, NULL, 0u, 0u, NULL, 0u, CAP_NONE, 0u,
            false, 0u, 0u, NULL, 0u, NULL, 0u, 0u, SPAWN_DEBUG_HELD,
            NULL, 0u, 0u, false, NULL, 0u, account, false, NULL, false, NULL);
}

// What the SPAWN_EXT_ACCOUNT tail reaches once the handler has resolved its handle, with
// the child held so its account can be read before it could do anything.
void test_spawn_env_account_tail(void) {
    struct MemoryAccount *mine = current_thread()->proc->account;
    struct MemoryAccount *a = account_child(mine);
    TEST_ASSERT(a != NULL, "an account");

    int named = se_spawn_under(a);
    int plain = se_spawn_under(NULL);
    struct Proc *cn = (named > 0) ? proc_find_by_pid(named) : NULL;
    struct Proc *cp = (plain > 0) ? proc_find_by_pid(plain) : NULL;
    struct MemoryAccount *on_named = cn ? cn->account : NULL;
    struct MemoryAccount *on_plain = cp ? cp->account : NULL;
    u64 meta_named = account_used(a, CLASS_META);
    u32 refs_held = __atomic_load_n(&a->refs, __ATOMIC_RELAXED);
    int r_named = se_release_and_reap(named);
    int r_plain = se_release_and_reap(plain);

    TEST_ASSERT(on_named == a, "a child is born under the account the tail named");
    TEST_ASSERT(on_plain == mine, "control: with no tail, under the spawner's");
    TEST_ASSERT(meta_named >= THREAD_POOL_PAGES, "its thread is paid for by that account");
    TEST_ASSERT(refs_held >= 2u, "and the Proc holds it");
    TEST_EXPECT_EQ(r_named, named, "reaped");
    TEST_EXPECT_EQ(r_plain, plain, "reaped");
    TEST_EXPECT_EQ(account_used(a, CLASS_META), 0ull, "the reap refunds the thread");
    TEST_EXPECT_EQ(account_used(a, CLASS_ALLOC), 0ull, "and every page came back");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "and let go of the account");
    account_unref(a);
}

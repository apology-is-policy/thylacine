// A child whose root the spawner chose: SPAWN_EXT_ROOT and proc_confine
// (docs/BROWSER-IPC-DESIGN.md section 10). A directory, or none: then no lookup by path
// answers anything but ENOENT, and no file becomes code. Also what a spawn may not pass
// on: a /srv file, which dup and fork refuse too (handle_slot_may_alias).

#include "test.h"

#include <thylacine/9p_wire.h>
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/devsrv.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/notes.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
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

#define SR_BUDGET_NS TEST_FAR_NS

static bool sr_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// A directory at the spawner's root, held open or as a mount point.
static struct Spoor *sr_dir(struct Proc *p, const char *path4, int how) {
    struct Spoor *root = territory_root_ref(p->territory);
    if (!root) return NULL;
    struct Spoor *d = stalk(p, root, path4, 4, how, 0);
    spoor_clunk(root);
    return d;
}
static struct Spoor *sr_bin(struct Proc *p) { return sr_dir(p, "/bin", STALK_OPEN); }

// /bin/hello, held before its first instruction; `root` NULL with root_set: none.
static int sr_spawn_as(const char *cwd, u32 cwd_len, bool root_set, struct Spoor *root, bool confined) {
    return sys_spawn_full_argv_env_for_proc(current_thread()->proc,
            "/bin/hello", 10, NULL, 0u, 0u, NULL, 0u, CAP_NONE, 0u,
            false, 0u, 0u, NULL, 0u, NULL, 0u, 0u, SPAWN_DEBUG_HELD,
            cwd, cwd_len, 0u, false, NULL, 0u, NULL, root_set, root, confined, NULL);
}
static int sr_spawn(const char *cwd, u32 cwd_len, bool root_set, struct Spoor *root) {
    return sr_spawn_as(cwd, cwd_len, root_set, root, false);
}

// Lets a held child run and reaps it. Its exit status, or -1; one that does not end
// within the budget is killed.
static int sr_finish(int pid) {
    if (pid <= 0) return -1;
    struct Proc *c = proc_find_by_pid(pid);
    if (c) {
        irq_state_t s = proc_table_lock_acquire();
        proc_birth_hold_release_locked(c);
        proc_debug_resume(c);
        proc_table_lock_release(s);
    }
    struct test_limit deadline = test_limit(SR_BUDGET_NS);
    for (bool killed = false;;) {
        int st = -1;
        int r = wait_pid_for(pid, WAIT_WNOHANG, &st);
        if (r != 0) return r == pid && !killed ? st : -1;
        if (!test_limit_left(&deadline)) {
            if (killed) return -1;
            killed = true;
            c = proc_find_by_pid(pid);
            irq_state_t s = proc_table_lock_acquire();
            if (c && c->state == PROC_STATE_ALIVE) proc_group_terminate(c, NOTE_SIG_KILL, "killed");
            proc_table_lock_release(s);
            deadline = test_limit(SR_BUDGET_NS);
        }
        sched();
    }
}

static s64 sr_stat(struct Proc *p, const char *path) {
    struct t_stat st;
    u64 n = 0;
    while (path[n]) n++;
    return p ? sys_stat_for_proc(p, path, n, 0, &st) : -7777;
}

struct sr_ns {
    struct Spoor *root;                 // compared, never followed
    u64           qid;
    bool          opened;
    int           mounts;
    char          dot[SYS_OPEN_PATH_MAX + 1];
};
static void sr_look(struct Proc *p, struct sr_ns *n) {
    n->root   = NULL;
    n->mounts = -1;
    n->dot[0] = '\0';
    if (!p || !p->territory) return;
    n->root = territory_root_ref(p->territory);
    if (n->root) {
        n->qid    = n->root->qid.path;
        n->opened = (n->root->flag & COPEN) != 0;
        spoor_clunk(n->root);
    }
    n->mounts = territory_nmounts(p->territory);
    if (territory_getdot(p->territory, n->dot, sizeof(n->dot)) < 0) n->dot[0] = '\0';
}

// =============================================================================
// The two kinds of child.
// =============================================================================

void test_spawn_root_a_directory(void) {
    struct Proc *self = current_thread()->proc;
    static struct sr_ns was, now, with, without;
    static char saved[SYS_OPEN_PATH_MAX + 1];
    struct Spoor *bin = sr_bin(self);
    TEST_ASSERT(bin != NULL, "/bin opens");
    int gd   = territory_getdot(self->territory, saved, sizeof(saved));
    int sd   = territory_setdot(self->territory, "/bin");
    int refs = __atomic_load_n(&bin->ref, __ATOMIC_ACQUIRE);
    sr_look(self, &was);

    int pid = sr_spawn(NULL, 0u, true, bin);
    struct Proc *c = pid > 0 ? proc_find_by_pid(pid) : NULL;
    sr_look(c, &with);
    s64  in   = sr_stat(c, "/hello"), rel = sr_stat(c, "hello"), up = sr_stat(c, "/../hello");
    s64  out  = sr_stat(c, "/bin/hello");
    bool code = c && !proc_confined(c);
    int  st   = sr_finish(pid);

    int plain = sr_spawn(NULL, 0u, false, NULL);
    c = plain > 0 ? proc_find_by_pid(plain) : NULL;
    sr_look(c, &without);
    s64  same = sr_stat(c, "/bin/hello");
    int  st2  = sr_finish(plain);

    sr_look(self, &now);
    int refs_now = __atomic_load_n(&bin->ref, __ATOMIC_ACQUIRE);
    if (gd >= 0) (void)territory_setdot(self->territory, saved);
    spoor_clunk(bin);

    TEST_ASSERT(sd == 0 && sr_eq(was.dot, "/bin"), "premise: the spawner stands in /bin");
    TEST_ASSERT(pid > 0 && with.root == bin, "the child's root is that directory");
    TEST_ASSERT(sr_eq(with.dot, "/"), "and it stands at it, not where its spawner does");
    TEST_ASSERT(in == 0 && rel == 0 && up == 0, "names resolve from there");
    TEST_EXPECT_EQ(out, (s64)-T_E_NOENT, "and the spawner's do not");
    TEST_ASSERT(code, "it may run what it finds there");
    TEST_EXPECT_EQ(st, 0, "the program came from the spawner's namespace, and ran");
    TEST_ASSERT(plain > 0 && without.root == was.root && without.mounts == was.mounts &&
                sr_eq(without.dot, "/bin") && same == 0 && st2 == 0,
                "control: without the tail it is all inherited");
    TEST_ASSERT(now.root == was.root && now.mounts == was.mounts && sr_eq(now.dot, was.dot),
                "the spawner keeps its own");
    TEST_EXPECT_EQ(refs_now, refs, "and nothing holds the directory any more");
}

void test_spawn_root_none(void) {
    struct Proc *self = current_thread()->proc;
    static struct sr_ns was, now, with;
    // A mount for the child not to have, and a place for it not to stand in.
    static char saved[SYS_OPEN_PATH_MAX + 1];
    struct Spoor *bin = sr_bin(self), *point = sr_dir(self, "/lib", STALK_MOUNT);
    int  mounted = bin && point ? mount(self->territory, bin, point, MREPL) : -1;
    int  gd = territory_getdot(self->territory, saved, sizeof(saved));
    (void)territory_setdot(self->territory, "/bin");
    sr_look(self, &was);
    u64 entries = territory_mount_entries_live(), points = territory_mount_points_live();
    int pid = sr_spawn(NULL, 0u, true, NULL);
    struct Proc *c = pid > 0 ? proc_find_by_pid(pid) : NULL;
    sr_look(c, &with);
    int  npoints = c ? territory_npoints(c->territory) : -1;
    u64  held    = territory_mount_entries_live();
    bool code    = !c || !proc_confined(c);
    s64  r = sr_stat(c, "/"), abs = sr_stat(c, "/bin/hello"), rel = sr_stat(c, "hello");
    size_t size = 0;
    struct Spoor *exe = c ? exec_resolve_from_namespace(c, "/bin/hello", 10, &size) : NULL;
    bool runs    = exe != NULL;
    if (exe) spoor_clunk(exe);
    int  st      = sr_finish(pid);
    u64  entries_now = territory_mount_entries_live(), points_now = territory_mount_points_live();
    sr_look(self, &now);
    if (gd >= 0) (void)territory_setdot(self->territory, saved);
    int  undone = mounted == 0 ? unmount(self->territory, point) : -1;
    if (point) spoor_clunk(point);
    if (bin) spoor_clunk(bin);

    TEST_ASSERT(mounted == 0 && undone == 0 && was.root != NULL && was.mounts > 0 &&
                sr_eq(was.dot, "/bin"), "premise: the spawner has a root, a mount and a place");
    TEST_ASSERT(pid > 0 && with.root == NULL && with.mounts == 0 && npoints == 0,
                "the child has neither");
    TEST_EXPECT_EQ(held, entries, "not even hidden in its table");
    TEST_ASSERT(sr_eq(with.dot, "/"), "and no place in the spawner's tree");
    TEST_ASSERT(r == -T_E_NOENT && abs == -T_E_NOENT && rel == -T_E_NOENT, "no name is there");
    TEST_ASSERT(!runs && !code, "no program, and no file that could become one");
    TEST_EXPECT_EQ(st, 0, "yet the program it was given runs to its end");
    TEST_ASSERT(entries_now == entries && points_now == points, "every mount entry is back");
    TEST_ASSERT(now.root == was.root && now.mounts == was.mounts && sr_eq(now.dot, was.dot),
                "the spawner keeps its own");
}

// =============================================================================
// Every call that takes a path, from a Proc with memory of its own: first with a root,
// then without.
// =============================================================================

static s64 sr_call(u64 nr, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = a;
    x.regs[1] = b;
    x.regs[2] = c;
    x.regs[3] = d;
    x.regs[4] = e;
    x.regs[5] = f;
    x.regs[8] = nr;
    TEST_SYSCALL_DISPATCH(&x);
    return (s64)x.regs[0];
}
static bool sr_put(u64 va, const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    return uaccess_copy_out(va, s, n) == 0;
}

enum {
    SR_STAT, SR_LSTAT, SR_READLINK, SR_OPEN, SR_OPEN_REL, SR_WALK_OPEN, SR_WALK_CREATE,
    SR_OPEN_CREATE, SR_CHDIR, SR_RENAME, SR_UNLINK, SR_MOUNT, SR_UNMOUNT, SR_SPAWN,
    SR_LINUX_UNLINK, SR_PATH_CREATE, SR_PATH_RENAME, SR_PATH_UNLINK, SR_NPATHS
};
static volatile s64 g_sr_rooted[SR_NPATHS], g_sr_bare[SR_NPATHS];
static volatile s64 g_sr_leg[12];

static void sr_all_paths(struct Proc *self, u64 u, hidx_t lib, volatile s64 *r) {
    const u64 root = SYS_WALK_OPEN_FROM_ROOT, path = u, rel = u + 5, bin = u + 1, scratch = u + 512;
    r[SR_STAT]        = sr_call(SYS_STAT, path, 10, scratch, 0, 0, 0);
    r[SR_LSTAT]       = sr_call(SYS_LSTAT, path, 10, scratch, 0, 0, 0);
    r[SR_READLINK]    = sr_call(SYS_READLINK, path, 10, scratch, 64, 0, 0);
    r[SR_OPEN]        = sr_call(SYS_OPEN, root, path, 10, 0, 0, 0);
    r[SR_OPEN_REL]    = sr_call(SYS_OPEN, root, rel, 5, 0, 0, 0);
    r[SR_WALK_OPEN]   = sr_call(SYS_WALK_OPEN, root, bin, 3, SYS_WALK_OPEN_OPATH, 0, 0);
    // devramfs takes no change, so with a root these are refused for that.
    r[SR_WALK_CREATE] = sr_call(SYS_WALK_CREATE, root, rel, 4, 1, 0644, 0);
    r[SR_OPEN_CREATE] = sr_call(SYS_OPEN_CREATE, root, path, 9, 1, 0644, 0);
    r[SR_CHDIR]       = sr_call(SYS_CHDIR, path, 4, 0, 0, 0, 0);
    r[SR_RENAME]      = sr_call(SYS_RENAME, root, bin, 3, root, rel, 4);
    r[SR_UNLINK]      = sr_call(SYS_UNLINK, root, bin, 3, 0, 0, 0);
    r[SR_MOUNT]       = sr_call(SYS_MOUNT, path, 4, (u64)lib, MREPL, 0, 0);
    r[SR_UNMOUNT]     = sr_call(SYS_UNMOUNT, path, 4, 0, 0, 0, 0);
    r[SR_PATH_CREATE] = sr_call(SYS_WALK_CREATE, SYS_NAME_IS_PATH, path, 9, 0, 0755u | SYS_WALK_CREATE_DMDIR, 0);
    r[SR_PATH_RENAME] = sr_call(SYS_RENAME, SYS_NAME_IS_PATH, path, 10, SYS_NAME_IS_PATH, path, 9);
    r[SR_PATH_UNLINK] = sr_call(SYS_UNLINK, SYS_NAME_IS_PATH, path, 10, 0, 0, 0);
    struct sys_spawn_args a = { .name_va = path, .name_len = 10 };
    r[SR_SPAWN] = uaccess_copy_out(scratch, &a, sizeof(a)) != 0 ? -7777
                : sr_call(SYS_SPAWN_FULL_ARGV, scratch, 0, 0, 0, 0, 0);
    if (r[SR_SPAWN] > 0) {
        int st = -1;
        if (wait_pid_for((int)r[SR_SPAWN], 0, &st) != (int)r[SR_SPAWN] || st != 0) r[SR_SPAWN] = -7777;
    }
    self->phenotype = PHENO_LINUX;
    r[SR_LINUX_UNLINK] = sr_call(35 /*unlinkat*/, (u64)-100, path, 0, 0, 0, 0);
    self->phenotype = PHENO_NATIVE;
}

static void sr_leave(void *arg) { (void)arg; exits("ok"); }

// Prints nothing, and is refused where printing is; and a child, reaped.
static s64 sr_console(void) { return sr_call(SYS_PUTS, 0, 0, 0, 0, 0, 0); }
static s64 sr_child(void) {
    int pid = rfork(RFPROC, sr_leave, NULL), st = -1;
    return pid > 0 && wait_pid_for(pid, 0, &st) == pid ? st : pid;
}

// A path of slashes has no name in it, so from a file it would be that file again, with the
// rights of the new open. And a mounted file has a name. Plain, then confined.
enum {
    SR_AGAIN_R, SR_AGAIN_W, SR_AGAIN_PATH, SR_AGAIN_NEW, SR_AGAIN_NEW_ROOT, SR_AGAIN_DIR,
    SR_AGAIN_DIR_ROOT, SR_AGAIN_N
};
static volatile s64 g_sr_again[2][SR_AGAIN_N], g_sr_file_mount[3];

static void sr_again(u64 u, hidx_t dir, hidx_t f, volatile s64 *r) {
    r[SR_AGAIN_R]    = sr_call(SYS_OPEN, (u64)f, u, 1, 0, 0, 0);
    r[SR_AGAIN_W]    = sr_call(SYS_OPEN, (u64)f, u, 1, 1, 0, 0);
    r[SR_AGAIN_PATH] = sr_call(SYS_OPEN, (u64)f, u, 1, SYS_WALK_OPEN_OPATH, 0, 0);
    r[SR_AGAIN_NEW]  = sr_call(SYS_OPEN_CREATE, (u64)f, u, 4, 1 | SYS_WALK_OPEN_OEXCL, 0644, 0);
    r[SR_AGAIN_DIR]  = sr_call(SYS_OPEN, (u64)dir, u, 1, 0, 0, 0);
    r[SR_AGAIN_NEW_ROOT] = sr_call(SYS_OPEN_CREATE, (u64)f, u, 1, 1, 0644, 0);
    r[SR_AGAIN_DIR_ROOT] = sr_call(SYS_OPEN_CREATE, (u64)dir, u, 1, 1, 0644, 0);
}

static void sr_pathless(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    s64 u = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    struct Spoor *bin = sr_bin(self), *slib = sr_dir(self, "/lib", STALK_OPEN);
    const u64 point = (u64)u + 1024;    // another file, for a file to be mounted on
    if (u <= 0 || !bin || !slib || !sr_put((u64)u, "/bin/hello") ||
        !sr_put(point, "/bin/pipe-probe") ||
        territory_setdot(self->territory, "/bin") != 0) exits("fixture");
    hidx_t dir = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, bin);
    hidx_t lib = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, slib);
    if (dir < 0 || lib < 0) exits("fixture");
    sr_all_paths(self, (u64)u, lib, g_sr_rooted);
    (void)territory_setdot(self->territory, "/bin");
    g_sr_leg[7] = sr_console();
    g_sr_leg[8] = sr_child();
    hidx_t f0 = (hidx_t)sr_call(SYS_OPEN, (u64)dir, (u64)u + 5, 5, 0, 0, 0);
    sr_again((u64)u, dir, f0, g_sr_again[0]);
    g_sr_file_mount[0] = sr_call(SYS_MOUNT, point, 15, (u64)f0, MREPL, 0, 0);
    g_sr_file_mount[1] = sr_call(SYS_UNMOUNT, point, 15, 0, 0, 0, 0);
    proc_confine(self);
    sr_all_paths(self, (u64)u, lib, g_sr_bare);

    // A directory it was given is still one: from there, by its handle.
    g_sr_leg[0] = sr_call(SYS_OPEN, (u64)dir, (u64)u + 5, 5, 0, 0, 0);
    hidx_t f    = (hidx_t)g_sr_leg[0];
    sr_again((u64)u, dir, f, g_sr_again[1]);
    const u64 rx = BURROW_PROT_READ | BURROW_PROT_EXEC;
    g_sr_leg[1] = sr_call(SYS_BURROW_MAP_FILE, (u64)f, 0, PAGE_SIZE, BURROW_PROT_READ, 0, 0);
    g_sr_leg[2] = sr_call(SYS_BURROW_MAP_FILE, (u64)f, 0, PAGE_SIZE, rx, 0, 0);
    // It may make that its root, and has names again, but no code.
    g_sr_leg[3] = sr_call(SYS_CHROOT, (u64)dir, 0, 0, 0, 0, 0);
    g_sr_leg[4] = sr_call(SYS_STAT, (u64)u + 4, 6, (u64)u + 512, 0, 0, 0);
    g_sr_file_mount[2] = sr_call(SYS_MOUNT, point + 4, 11, (u64)f, MREPL, 0, 0);
    g_sr_leg[5] = sr_call(SYS_BURROW_MAP_FILE, (u64)f, 0, PAGE_SIZE, rx, 0, 0);
    struct sys_spawn_args a = { .name_va = (u64)u + 4, .name_len = 6 };
    g_sr_leg[6] = uaccess_copy_out((u64)u + 512, &a, sizeof(a)) != 0 ? -7777
                : sr_call(SYS_SPAWN_FULL_ARGV, (u64)u + 512, 0, 0, 0, 0, 0);
    g_sr_leg[9]  = sr_console();
    g_sr_leg[10] = sr_child();
    exits("ok");
}

void test_spawn_root_no_path_resolves(void) {
    for (int i = 0; i < SR_NPATHS; i++) g_sr_rooted[i] = g_sr_bare[i] = -7777;
    for (int i = 0; i < 12; i++) g_sr_leg[i] = -7777;
    for (int i = 0; i < 2 * SR_AGAIN_N; i++) g_sr_again[i / SR_AGAIN_N][i % SR_AGAIN_N] = -7777;
    for (int i = 0; i < 3; i++) g_sr_file_mount[i] = -7777;
    int pid = rfork(RFPROC, sr_pathless, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    static const int works[] = { SR_STAT, SR_LSTAT, SR_OPEN, SR_OPEN_REL, SR_WALK_OPEN,
                                 SR_CHDIR, SR_MOUNT, SR_UNMOUNT, SR_SPAWN };
    for (u32 i = 0; i < sizeof(works) / sizeof(works[0]); i++)
        TEST_ASSERT(g_sr_rooted[works[i]] >= 0, "control: with a root the call works");
    for (int i = 0; i < SR_NPATHS; i++) {
        TEST_ASSERT(g_sr_rooted[i] != -T_E_NOENT && g_sr_rooted[i] != -7777,
                    "control: with a root no call says there is no such name");
        TEST_EXPECT_EQ(g_sr_bare[i], (s64)-T_E_NOENT, "without one every call does");
    }
    TEST_ASSERT(g_sr_leg[0] >= 0 && g_sr_leg[1] > 0, "a directory it holds still opens, and a file maps");
    TEST_EXPECT_EQ(g_sr_leg[2], (s64)-T_E_ACCES, "but not as code");
    TEST_ASSERT(g_sr_leg[3] == 0 && g_sr_leg[4] == 0, "it may take that directory as its root");
    TEST_ASSERT(g_sr_leg[5] == -T_E_ACCES && g_sr_leg[6] == -T_E_ACCES,
                "and still gets no code from it, mapped or run");
    TEST_ASSERT(g_sr_leg[7] == 0 && g_sr_leg[8] == 0, "control: before, it may print and have a child");
    TEST_EXPECT_EQ(g_sr_leg[9], (s64)-T_E_ACCES, "it prints nothing on the system console");
    TEST_EXPECT_EQ(g_sr_leg[10], (s64)-T_E_ACCES, "and has no child");
    for (int c = 0; c < 2; c++) {
        TEST_ASSERT(g_sr_again[c][SR_AGAIN_DIR] >= 0, "control: from a directory, / is that directory");
        TEST_EXPECT_EQ(g_sr_again[c][SR_AGAIN_R], (s64)-T_E_NOTDIR, "from a file it is nothing: to read");
        TEST_EXPECT_EQ(g_sr_again[c][SR_AGAIN_W], (s64)-T_E_NOTDIR, "to write");
        TEST_EXPECT_EQ(g_sr_again[c][SR_AGAIN_PATH], (s64)-T_E_NOTDIR, "as a place");
        TEST_EXPECT_EQ(g_sr_again[c][SR_AGAIN_NEW], (s64)-T_E_NOTDIR, "and nothing is made there");
        TEST_EXPECT_EQ(g_sr_again[c][SR_AGAIN_NEW_ROOT], (s64)-T_E_NOTDIR, "whatever the path");
        TEST_EXPECT_EQ(g_sr_again[c][SR_AGAIN_DIR_ROOT], (s64)-T_E_ISDIR, "control: from a directory");
    }
    TEST_ASSERT(g_sr_file_mount[0] == 0 && g_sr_file_mount[1] == 0, "control: a plain one mounts a file");
    TEST_EXPECT_EQ(g_sr_file_mount[2], (s64)-T_E_ACCES, "a confined one gives a file no name");
}

// =============================================================================
// Confined before anybody can see it, and gone with its parent.
// =============================================================================

struct sr_life {
    struct Proc  *launcher;
    int           pid[3];           // confined, plain, confined with a root
    volatile bool settled[3];       // saw its launcher gone, or was told to die
    volatile bool told[3];
};
static struct sr_life g_sr_life;
static const struct proc_birth sr_bare = { .root_set = true };

static void sr_orphan(void *arg) {
    u32 me = (u32)(uintptr_t)arg;
    struct Proc *self = current_thread()->proc;
    struct test_limit end = test_limit(SR_BUDGET_NS);
    bool told = false, gone = false;
    while (!told && !gone && test_limit_left(&end)) {
        irq_state_t s = proc_table_lock_acquire();
        told = __atomic_load_n(&self->group_exit_msg, __ATOMIC_ACQUIRE) != NULL;
        gone = self->parent != g_sr_life.launcher;
        proc_table_lock_release(s);
        if (!told && !gone) sched();
    }
    g_sr_life.told[me]    = told;
    g_sr_life.settled[me] = told || gone;
    exits("ok");
}
static void sr_launcher(void *arg) {
    (void)arg;
    g_sr_life.launcher = current_thread()->proc;
    g_sr_life.pid[0] = rfork_spawn_under(RFPROC, sr_orphan, (void *)0, CAP_NONE, &sr_bare);
    g_sr_life.pid[1] = rfork(RFPROC, sr_orphan, (void *)1);
    struct Spoor *dir = sr_dir(g_sr_life.launcher, "/srv", STALK_WALK);
    const struct proc_birth rooted = { .root_set = true, .root = dir, .confined = true };
    g_sr_life.pid[2] = dir ? rfork_spawn_under(RFPROC, sr_orphan, (void *)2, CAP_NONE, &rooted) : -1;
    if (dir) spoor_clunk(dir);
    exits("ok");
}
static bool sr_reaped(int pid) {
    struct test_limit end = test_limit(SR_BUDGET_NS);
    int st = -1, r = 0;
    while (pid > 0 && (r = wait_pid_for(pid, WAIT_WNOHANG, &st)) == 0 && test_limit_left(&end)) sched();
    return pid > 0 && r == pid;
}

void test_spawn_root_ends_with_its_parent(void) {
    g_sr_life = (struct sr_life){ 0 };
    int  lpid = rfork(RFPROC, sr_launcher, NULL), st = -1;
    bool left = lpid > 0 && wait_pid_for(lpid, 0, &st) == lpid;
    bool a = left && sr_reaped(g_sr_life.pid[0]), b = left && sr_reaped(g_sr_life.pid[1]);
    bool c = left && sr_reaped(g_sr_life.pid[2]);
    TEST_ASSERT(left && a && b && c, "a parent that left, and its three children after it");
    TEST_ASSERT(g_sr_life.settled[0] && g_sr_life.settled[1] && g_sr_life.settled[2], "each saw what became of it");
    TEST_ASSERT(g_sr_life.told[0] && g_sr_life.told[2], "the confined one is ended, with a root as without");
    TEST_ASSERT(!g_sr_life.told[1], "control: the plain one goes on under another parent");
}

// A Proc that serves itself a file, holds a lock on it and answers no more: its last close
// would wait for an unlock that never comes. The file is the lowest of its handles, so the
// pipes that carry the session are still open then.
struct sr_own {
    bool                  confined;
    struct Proc *volatile proc;
    volatile int          pid, tid;
    volatile bool         ready;
};
static struct sr_own g_sr_own;

static bool sr_reply(struct Proc *p, hidx_t wr, u8 type, u16 tag) {
    u8 req[P9_HDR_LEN] = { P9_HDR_LEN, 0, 0, 0, type, (u8)tag, (u8)(tag >> 8) }, resp[64];
    int n = canonical_responder(NULL, req, sizeof(req), resp, sizeof(resp));
    return n > 0 && sys_write_for_proc(p, wr, resp, (u64)n) == n;
}

static void sr_self_served(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    static const u8 rlock[P9_HDR_LEN + 1] = { P9_HDR_LEN + 1, 0, 0, 0, P9_RLOCK, 0, 0, P9_LOCK_SUCCESS };
    hidx_t low[2], ask[2], tell[2];
    if (sys_pipe_for_proc(self, &low[0], &low[1]) != 0 ||
        sys_pipe_for_proc(self, &ask[0], &ask[1]) != 0 ||
        sys_pipe_for_proc(self, &tell[0], &tell[1]) != 0 ||
        !sr_reply(self, tell[1], P9_TVERSION, P9_NOTAG) || !sr_reply(self, tell[1], P9_TATTACH, 0) ||
        handle_close(self, low[0]) != 0 || handle_close(self, low[1]) != 0) exits("fixture");
    s64 f = sys_attach_9p_for_proc(self, (u64)ask[1], (u64)tell[0], (const u8 *)"/", 1, 0, 0);
    struct Handle h;
    if (f != low[0] || sys_write_for_proc(self, tell[1], rlock, sizeof(rlock)) != sizeof(rlock) ||
        handle_get(self, (hidx_t)f, &h) != 0) exits("fixture");
    struct Spoor *c = h.obj;
    int rc = c->dev->lock(c, SYS_FILE_LOCK_RD, 0, 0, NULL);
    handle_put(&h);
    if (rc != 0) exits("fixture");
    if (g_sr_own.confined) proc_confine(self);
    g_sr_own.pid  = self->pid;
    g_sr_own.tid  = current_thread()->tid;
    g_sr_own.proc = self;
    __atomic_store_n(&g_sr_own.ready, true, __ATOMIC_RELEASE);
    struct test_limit end = test_limit(SR_BUDGET_NS);
    while (!__atomic_load_n(&self->group_exit_msg, __ATOMIC_ACQUIRE) && test_limit_left(&end)) sched();
    el0_return_die_check();         // killed, it does not return
    exits("nobody ended it");
}
static bool sr_own_ready(void) {
    struct test_limit end = test_limit(SR_BUDGET_NS);
    while (!__atomic_load_n(&g_sr_own.ready, __ATOMIC_ACQUIRE) && test_limit_left(&end)) sched();
    return g_sr_own.ready;
}
static void sr_own_launcher(void *arg) {
    (void)arg;
    if (rfork(RFPROC, sr_self_served, NULL) <= 0 || !sr_own_ready()) exits("fixture");
    exits("ok");
}
// Only the test reaps it, so it is there to be read until then.
static void sr_own_kill(void) {
    irq_state_t s = proc_table_lock_acquire();
    proc_group_kill(g_sr_own.proc);
    proc_table_lock_release(s);
}
static bool sr_own_waits(void) {
    struct Proc *p = g_sr_own.proc;
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_EXIT_CLOSING) &&
           test_thread_sleeping(p, g_sr_own.tid);
}

enum { SR_ONE_KILL, SR_PARENT_ENDS };
struct sr_ended { bool ready, waited, gone, forced; };
static struct sr_ended sr_end_it(bool confined, int how) {
    struct sr_ended r = { 0 };
    g_sr_own = (struct sr_own){ .confined = confined };
    int st = -1, pid = rfork(RFPROC, how == SR_ONE_KILL ? sr_self_served : sr_own_launcher, NULL);
    r.ready = pid > 0 && sr_own_ready();
    if (!r.ready) {
        if (pid > 0) (void)wait_pid_for(pid, 0, &st);
        return r;
    }
    if (how == SR_ONE_KILL) sr_own_kill();
    else r.ready = wait_pid_for(pid, 0, &st) == pid && st == 0;
    if (confined) {
        r.gone = sr_reaped(g_sr_own.pid);
    } else {
        struct test_limit end = test_limit(SR_BUDGET_NS);
        while (!sr_own_waits() && test_limit_left(&end)) sched();
        r.waited = sr_own_waits();
    }
    if (!r.gone) {
        sr_own_kill();
        r.forced = sr_reaped(g_sr_own.pid);
    }
    return r;
}

void test_spawn_root_goes_when_ended(void) {
    struct sr_ended killed = sr_end_it(true, SR_ONE_KILL), left = sr_end_it(true, SR_PARENT_ENDS);
    struct sr_ended plain  = sr_end_it(false, SR_ONE_KILL);
    TEST_ASSERT(killed.ready && left.ready && plain.ready, "each held a lock its own server gave");
    TEST_ASSERT(killed.gone, "one kill is enough for a confined one");
    TEST_ASSERT(left.gone, "and so is its parent's end");
    TEST_ASSERT(plain.waited, "control: a plain one's last close waits for the unlock");
    TEST_ASSERT(plain.forced, "until a second kill");
}

// A session with a server of its own, over two pipes, the answers waiting; and one over a
// connection, which it does not have.
static volatile s64 g_sr_attach[2][2];
static void sr_attach_both(void *arg) {
    bool confined = (uintptr_t)arg != 0;
    struct Proc *self = current_thread()->proc;
    hidx_t ask[2], tell[2];
    if (sys_pipe_for_proc(self, &ask[0], &ask[1]) != 0 ||
        sys_pipe_for_proc(self, &tell[0], &tell[1]) != 0 ||
        !sr_reply(self, tell[1], P9_TVERSION, P9_NOTAG) ||
        !sr_reply(self, tell[1], P9_TATTACH, 0)) exits("fixture");
    if (confined) proc_confine(self);
    s64 own = sys_attach_9p_for_proc(self, (u64)ask[1], (u64)tell[0], (const u8 *)"/", 1, 0, 0);
    g_sr_attach[confined][0] = own;
    g_sr_attach[confined][1] = sys_attach_9p_srv_for_proc(self, (u64)ask[1], (const u8 *)"/", 1, 0, 0);
    // The server's ends go first, so that no close waits for an answer.
    (void)handle_close(self, ask[0]);
    (void)handle_close(self, tell[1]);
    if (own >= 0) (void)handle_close(self, (hidx_t)own);
    exits("ok");
}
void test_spawn_root_no_server_of_its_own(void) {
    bool ran[2];
    for (u32 i = 0; i < 2; i++) {
        g_sr_attach[i][0] = g_sr_attach[i][1] = -7777;
        int st = -1, pid = rfork(RFPROC, sr_attach_both, (void *)(uintptr_t)i);
        ran[i] = pid > 0 && wait_pid_for(pid, 0, &st) == pid && st == 0;
    }
    TEST_ASSERT(ran[0] && ran[1], "both ran");
    TEST_ASSERT(g_sr_attach[0][0] >= 0, "control: a plain one gets a session with its own server");
    TEST_EXPECT_EQ(g_sr_attach[0][1], (s64)-1, "control: and is told it has no connection");
    TEST_EXPECT_EQ(g_sr_attach[1][0], (s64)-T_E_ACCES, "a confined one gets none over pipes");
    TEST_EXPECT_EQ(g_sr_attach[1][1], (s64)-T_E_ACCES, "nor over a connection");
}

// A session by its name: the open of a 9P service, which the kernel answers with a handshake.
// And a service of bytes, which starts none.
static volatile s64 g_sr_dial[2], g_sr_bytes[2];
static volatile u64 g_sr_made[2];
static void sr_dial(void *arg) {
    bool confined = (uintptr_t)arg != 0;
    struct Proc *self = current_thread()->proc;
    struct Spoor *srv = devsrv_attach_registry(srv_boot_registry());
    if (!srv) exits("fixture");
    self->caps |= CAP_TCB_DIAL;      // the service of bytes asks for it
    if (confined) proc_confine(self);
    int e = 0;
    const u64 made = srvconn_total_created();
    struct Spoor *q = stalk_err(self, srv, "sr-9p", 5, STALK_OPEN, 0, &e);
    g_sr_dial[confined] = q ? 0 : -(s64)e;
    g_sr_made[confined] = srvconn_total_created() - made;
    if (q) spoor_clunk(q);
    q = stalk_err(self, srv, "sr-bytes", 8, STALK_OPEN, 0, &e);
    g_sr_bytes[confined] = q ? 0 : -(s64)e;
    if (q) spoor_clunk(q);
    spoor_clunk(srv);
    exits("ok");
}
void test_spawn_root_no_session_by_name(void) {
    srv_registry_reset();
    struct Proc *poster = proc_alloc();
    struct Spoor *srv = devsrv_attach_registry(srv_boot_registry());
    if (poster) proc_mark_may_post_service(poster);
    int  h = poster && srv ? devsrv_post_listener(poster, srv, "sr-9p", 5, SRV_MODE_9P, false, false, false) : -1;
    int  hb = h >= 0 ? devsrv_post_listener(poster, srv, "sr-bytes", 8, SRV_MODE_BYTE, false, false, false) : -1;
    struct SrvService *svc = hb >= 0 ? srv_lookup_in(srv_boot_registry(), "sr-9p", 5) : NULL;
    const u64 conns = srvconn_total_created() - srvconn_total_freed();
    bool ran[2] = { false, false };
    int  seen[2] = { -1, -1 };
    for (u32 i = 0; i < 2 && svc; i++) {
        g_sr_dial[i] = g_sr_bytes[i] = -7777;
        int st = -1, pid = rfork(RFPROC, sr_dial, (void *)(uintptr_t)i);
        // Its server hangs up on whoever comes, or the caller would wait for an answer.
        struct test_limit end = test_limit(SR_BUDGET_NS);
        int got = 0;
        seen[i] = 0;
        while (pid > 0 && got == 0 && test_limit_left(&end)) {
            if (srv_backlog_depth(svc) > 0) {
                struct SrvConn *cn = srv_accept_blocking(svc, proc_stripes(poster));
                seen[i]++;
                if (cn) { srvconn_teardown(cn); srvconn_unref(cn); }
            }
            got = wait_pid_for(pid, WAIT_WNOHANG, &st);
            if (got == 0) sched();
        }
        ran[i] = pid > 0 && got == pid && st == 0;
    }
    if (srv) spoor_clunk(srv);
    if (poster) {
        srv_proc_exit_notify(poster);
        poster->state = PROC_STATE_ZOMBIE;
        proc_free(poster);
    }
    srv_registry_reset();
    const u64 left = srvconn_total_created() - srvconn_total_freed();
    TEST_ASSERT(svc && ran[0] && ran[1], "both ran");
    TEST_EXPECT_EQ(seen[0], 1, "control: a plain one comes to the server");
    TEST_EXPECT_EQ(g_sr_made[0], 1ull, "control: over a connection made for it");
    TEST_ASSERT(g_sr_dial[0] < 0 && g_sr_dial[0] != -T_E_ACCES, "control: which hangs up on it");
    TEST_EXPECT_EQ(g_sr_dial[1], (s64)-T_E_ACCES, "a confined one is refused");
    TEST_EXPECT_EQ(seen[1], 0, "and its server never hears of it");
    TEST_EXPECT_EQ(g_sr_made[1], 0ull, "nor is a connection made");
    TEST_ASSERT(g_sr_bytes[0] == 0 && g_sr_bytes[1] == 0, "each opens a service of bytes");
    TEST_EXPECT_EQ(left, conns, "and no connection is left");
}

static volatile bool g_sr_go;
static void sr_wait_go(void *arg) {
    (void)arg;
    struct test_limit end = test_limit(SR_BUDGET_NS);
    while (!__atomic_load_n(&g_sr_go, __ATOMIC_ACQUIRE) && test_limit_left(&end)) sched();
    exits("ok");
}
// The child's own code here never confines itself: what is seen is what it was born with.
void test_spawn_root_confined_from_birth(void) {
    static struct sr_ns with[2];
    bool conf[2] = { false, true }, back[2];
    g_sr_go = false;
    int pid[2] = { rfork_spawn_under(RFPROC, sr_wait_go, NULL, CAP_NONE, &sr_bare),
                   rfork(RFPROC, sr_wait_go, NULL) };
    for (u32 i = 0; i < 2; i++) {
        struct Proc *c = pid[i] > 0 ? proc_find_by_pid(pid[i]) : NULL;
        conf[i] = proc_confined(c);
        sr_look(c, &with[i]);
    }
    __atomic_store_n(&g_sr_go, true, __ATOMIC_RELEASE);
    for (u32 i = 0; i < 2; i++) back[i] = sr_reaped(pid[i]);
    TEST_ASSERT(pid[0] > 0 && pid[1] > 0 && back[0] && back[1], "two children came and went");
    TEST_ASSERT(conf[0] && with[0].root == NULL && with[0].mounts == 0, "one is born with no name");
    TEST_ASSERT(!conf[1] && with[1].root != NULL, "control: the other with its parent's");
}

// The two arms that map a file as code, one variable apart.
void test_spawn_root_no_code(void) {
    struct Proc *self = current_thread()->proc;
    size_t size = 0;
    struct Spoor *exe = exec_resolve_from_namespace(self, "/bin/hello", 10, &size);
    struct Proc *p = proc_alloc();
    TEST_ASSERT(exe && p && size > 2 * PAGE_SIZE, "fixture");
    p->territory = territory_alloc();
    hidx_t f = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, exe);
    const u64 rx = BURROW_PROT_READ | BURROW_PROT_EXEC;
    s64 base = -1, x[4] = { -1, -1, -1, -1 }, r = -1;
    bool before = true;
    if (p->territory && f >= 0) {
        before = proc_confined(p);
        base = sys_burrow_map_file_for_proc(p, (u64)f, 0, 4 * PAGE_SIZE, BURROW_PROT_READ, 0, 0);
        x[0] = sys_burrow_map_file_for_proc(p, (u64)f, 0, PAGE_SIZE, rx, 0, 0);
        x[1] = sys_burrow_map_file_for_proc(p, (u64)f, PAGE_SIZE, PAGE_SIZE, rx,
                                            BURROW_MAP_FIXED, (u64)base + PAGE_SIZE);
        proc_confine(p);
        r    = sys_burrow_map_file_for_proc(p, (u64)f, 0, PAGE_SIZE, BURROW_PROT_READ, 0, 0);
        x[2] = sys_burrow_map_file_for_proc(p, (u64)f, 0, PAGE_SIZE, rx, 0, 0);
        x[3] = sys_burrow_map_file_for_proc(p, (u64)f, PAGE_SIZE, PAGE_SIZE, rx,
                                            BURROW_MAP_FIXED, (u64)base + PAGE_SIZE);
    }
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(!before && base > 0 && x[0] > 0 && x[1] > 0, "control: both arms map code");
    TEST_ASSERT(r > 0, "without a root a file can still be read");
    TEST_ASSERT(x[2] == -T_E_ACCES && x[3] == -T_E_ACCES, "but not run, in either arm");
}

// =============================================================================
// The record's tail.
// =============================================================================

#define SR_TAILS 17
static volatile s64 g_sr_tail[SR_TAILS];
static volatile bool g_sr_all_ok, g_sr_none_ok, g_sr_conf_ok, g_sr_childless;

// Writes the record and `n` words of tails so that the record starts at `at`.
static s64 sr_record(u64 at, u64 name, u32 ext, const u64 *tails, u32 n, u32 debug) {
    struct sys_spawn_args a = { .name_va = name, .name_len = 10, .ext_flags = ext,
                                .debug_flags = debug };
    if (uaccess_copy_out(at, &a, sizeof(a)) != 0) return -7777;
    if (n && uaccess_copy_out(at + sizeof(a), tails, n * sizeof(u64)) != 0) return -7777;
    return sr_call(SYS_SPAWN_FULL_ARGV, at, 0, 0, 0, 0, 0);
}
static u64 sr_root_tail(u32 fd, u32 flags) { return (u64)flags << 32 | fd; }

static void sr_tails(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    s64 u = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    struct Spoor *bin = sr_bin(self);
    size_t size = 0;
    struct Spoor *exe = exec_resolve_from_namespace(self, "/bin/hello", 10, &size);
    struct MemoryAccount *acct = account_child(self->account);
    if (u <= 0 || !bin || !exe || !acct || !sr_put((u64)u, "/bin/hello") ||
        !sr_put((u64)u + 16, "A=1")) exits("fixture");
    spoor_ref(bin);
    const u64 inc = acct->incarnation;
    hidx_t dirW = handle_alloc(self, KOBJ_SPOOR, RIGHT_WRITE, bin);
    hidx_t dir  = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, bin);
    hidx_t file = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, exe);
    hidx_t ah   = handle_alloc(self, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, acct);
    // Not handle 0: with SPAWN_ROOT_NONE that is what the field must hold.
    if (dir <= 0 || dirW < 0 || file < 0 || ah < 0) exits("fixture");
    const u64 name = (u64)u, at = (u64)u + 512;
    u64 t[8];
    volatile s64 *r = g_sr_tail;

    t[0] = sr_root_tail(0, SPAWN_ROOT_FLAGS_ALL + 1u);
    r[0] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail(0, SPAWN_ROOT_NONE | SPAWN_ROOT_CONFINED);
    r[14] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail(900, SPAWN_ROOT_CONFINED);
    r[15] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail((u32)dir, SPAWN_ROOT_NONE);
    r[1] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail(900, 0);
    r[2] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail((u32)-1, 0);
    r[3] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail((u32)file, 0);
    r[4] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    // Nor what cannot be walked at all.
    hidx_t rd = -1, wr = -1;
    if (sys_pipe_for_proc(self, &rd, &wr) != 0) exits("fixture");
    t[0] = sr_root_tail((u32)rd, 0);
    r[13] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail((u32)dirW, 0);
    r[5] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    t[0] = sr_root_tail((u32)ah, 0);
    r[6] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, 0);
    // The tail starts where the memory ends.
    r[7] = sr_record((u64)u + PAGE_SIZE - sizeof(struct sys_spawn_args), name, SPAWN_EXT_ROOT, NULL, 0, 0);
    t[0] = name;                                // cwd "/bin"
    t[1] = 4;
    t[2] = sr_root_tail((u32)dir, 0);
    r[8] = sr_record(at, name, SPAWN_EXT_CWD | SPAWN_EXT_ROOT, t, 3, 0);
    r[9] = sr_record(at, name, SPAWN_EXT_FLAGS_ALL + 1u, t, 3, 0);
    int st;
    g_sr_childless = wait_pid_for(-1, WAIT_WNOHANG, &st) < 0;

    // Every tail that can go with it, each read at its place.
    t[0] = 7;                                   // seven threads
    t[1] = name + 16;                           // "A=1" and its NUL
    t[2] = 4;
    t[3] = (u32)ah;
    t[4] = inc;
    t[5] = sr_root_tail((u32)dir, 0);
    r[10] = sr_record(at, name, SPAWN_EXT_THREADS | SPAWN_EXT_ENV | SPAWN_EXT_ACCOUNT | SPAWN_EXT_ROOT,
                      t, 6, SPAWN_DEBUG_HELD);
    struct Proc *c = r[10] > 0 ? proc_find_by_pid((int)r[10]) : NULL;
    static struct sr_ns n;
    sr_look(c, &n);
    g_sr_all_ok = c && n.root && n.qid == bin->qid.path && !n.opened && c->account == acct &&
                  c->thread_budget == 7;
    r[11] = sr_finish((int)r[10]);
    t[0] = sr_root_tail(0, SPAWN_ROOT_NONE);
    r[12] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, SPAWN_DEBUG_HELD);
    c = r[12] > 0 ? proc_find_by_pid((int)r[12]) : NULL;
    sr_look(c, &n);
    g_sr_none_ok = c && n.root == NULL && n.mounts == 0 && sr_finish((int)r[12]) == 0;
    t[0] = sr_root_tail((u32)dir, SPAWN_ROOT_CONFINED);
    r[16] = sr_record(at, name, SPAWN_EXT_ROOT, t, 1, SPAWN_DEBUG_HELD);
    c = r[16] > 0 ? proc_find_by_pid((int)r[16]) : NULL;
    sr_look(c, &n);
    g_sr_conf_ok = c && proc_confined(c) && n.root && n.qid == bin->qid.path && sr_finish((int)r[16]) == 0;
    exits("ok");
}

void test_spawn_root_the_tail(void) {
    for (int i = 0; i < SR_TAILS; i++) g_sr_tail[i] = -7777;
    g_sr_all_ok = g_sr_none_ok = g_sr_conf_ok = g_sr_childless = false;
    int pid = rfork(RFPROC, sr_tails, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    volatile s64 *r = g_sr_tail;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    TEST_ASSERT(r[0] == -1 && r[9] == -1, "a flag, or a tail, that nobody knows");
    TEST_EXPECT_EQ(r[1], (s64)-T_E_INVAL, "a directory together with none");
    TEST_EXPECT_EQ(r[14], (s64)-T_E_INVAL, "none, and confined with one");
    TEST_EXPECT_EQ(r[15], (s64)-T_E_BADF, "confined, with no such handle");
    TEST_ASSERT(r[2] == -T_E_BADF && r[3] == -T_E_BADF, "no such handle");
    TEST_ASSERT(r[4] == -T_E_NOTDIR && r[13] == -T_E_NOTDIR, "a file is no root, nor is a pipe");
    TEST_ASSERT(r[5] == -T_E_BADF && r[6] == -T_E_BADF, "nor a directory it may not read, nor an account");
    TEST_EXPECT_EQ(r[7], (s64)-T_E_FAULT, "a tail that is not there");
    TEST_EXPECT_EQ(r[8], (s64)-T_E_INVAL, "a cwd in the spawner's tree, and another tree");
    TEST_ASSERT(g_sr_childless, "no refusal left a child");
    TEST_ASSERT(r[10] > 0 && g_sr_all_ok && r[11] == 0, "after the other tails it is read at its place");
    TEST_ASSERT(r[12] > 0 && g_sr_none_ok, "and none is none");
    TEST_ASSERT(r[16] > 0 && g_sr_conf_ok, "and a confined child has the directory it was given");
}

// A server that, as 9P's do, lets nobody walk from an open file. Its directory 1 has one
// entry, a file; any other is empty.
static bool g_st_no_clone, g_st_no_open_clone;
static u32  g_st_mode = 0755;           // its directories'
static struct Walkqid *st_walk(struct Spoor *c, struct Spoor *nc, const char **name, int nname) {
    if (((c->flag & COPEN) && (nname > 0 || g_st_no_open_clone)) || (nname == 0 && g_st_no_clone)) {
        dev_walk_failed(-T_E_INVAL);
        return NULL;
    }
    bool found = nname == 1 && c->qid.path == 1 && sr_eq(name[0], "here");
    if (nname > 0 && !found) return NULL;
    struct Walkqid *w = walkqid_alloc(1);
    if (!w) return NULL;
    nc->qid = c->qid;
    w->nqid = 0;
    if (found) {
        nc->qid   = (struct Qid){ .path = 2 };
        w->qid[0] = nc->qid;
        w->nqid   = 1;
    }
    w->spoor = nc;
    return w;
}
static struct Spoor *st_open(struct Spoor *c, int omode) {
    (void)omode;
    c->flag |= COPEN;
    return c;
}
static int st_stat(struct Spoor *c, struct t_stat *out) {
    *out = (struct t_stat){ 0 };
    out->qid_path = c->qid.path;
    out->mode     = c->qid.path == 2 ? 0100644u : 0040000u | g_st_mode;
    return 0;
}
static int st_close(struct Spoor *c) { (void)c; return 0; }
static struct Dev g_st_dev = { .dc = 'h', .name = "strict", .walk = st_walk, .open = st_open,
                               .stat_native = st_stat, .close = st_close, .perm_enforced = true };

// That directory, open in the caller's table at a number that is not 0, as in sr_tails;
// and a page with "/bin/hello" in it.
static struct Spoor *st_fixture(struct Proc *self, hidx_t *dir, u64 *page) {
    s64 u = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    struct Spoor *top = spoor_alloc(&g_st_dev);
    hidx_t pad = -1, wr = -1;
    if (u <= 0 || !top || !sr_put((u64)u, "/bin/hello") ||
        sys_pipe_for_proc(self, &pad, &wr) != 0) exits("fixture");
    top->qid = (struct Qid){ .path = 1, .type = QTDIR };
    struct Spoor *open = st_open(top, 0);
    *page = (u64)u;
    *dir  = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, open);
    if (*dir <= 0) exits("fixture");
    return open;
}

static volatile s64 g_st_leg[5];
static void st_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t dir;
    u64    u;
    struct Spoor *open = st_fixture(self, &dir, &u);
    const u64 at = (u64)u + 512, tail = sr_root_tail((u32)dir, 0);
    int why = 0;
    struct Spoor *w = stalk_err(self, open, "here", 4, STALK_WALK, 0, &why);
    g_st_leg[0] = w ? 0 : -why;
    if (w) spoor_clunk(w);

    s64 pid = sr_record(at, (u64)u, SPAWN_EXT_ROOT, &tail, 1, SPAWN_DEBUG_HELD);
    struct Proc *c = pid > 0 ? proc_find_by_pid((int)pid) : NULL;
    g_st_leg[1] = sr_stat(c, "/here");
    g_st_leg[2] = sr_stat(c, "/not");
    g_st_leg[3] = sr_finish((int)pid);
    g_st_no_clone = true;
    g_st_leg[4] = sr_record(at, (u64)u, SPAWN_EXT_ROOT, &tail, 1, SPAWN_DEBUG_HELD);
    g_st_no_clone = false;
    if (g_st_leg[4] > 0) (void)sr_finish((int)g_st_leg[4]);
    exits("ok");
}

// The spawner names a directory it has open, and the child can use it.
void test_spawn_root_an_open_directory(void) {
    for (int i = 0; i < 5; i++) g_st_leg[i] = -7777;
    int pid = rfork(RFPROC, st_child, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    TEST_EXPECT_EQ(g_st_leg[0], (s64)-T_E_INVAL, "control: nobody walks from the open one");
    TEST_EXPECT_EQ(g_st_leg[1], (s64)0, "a child with it as its root finds what is in it");
    TEST_EXPECT_EQ(g_st_leg[2], (s64)-T_E_NOENT, "control: and not what is not");
    TEST_EXPECT_EQ(g_st_leg[3], (s64)0, "and runs");
    TEST_EXPECT_EQ(g_st_leg[4], (s64)-T_E_INVAL, "a server that would not have it: no child, and its reason");
}

// SYS_CHROOT and SYS_PIVOT_ROOT with the same directory: what was opened to walk from is
// taken as it is, what is open for reading in its unopened form.
static volatile s64 g_sn_leg[13];
static void sn_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t dir;
    u64    u;
    static struct sr_ns n;
    struct Spoor *open = st_fixture(self, &dir, &u), *base = spoor_alloc(&g_st_dev);
    if (!base) exits("fixture");
    base->qid = (struct Qid){ .path = 3, .type = QTDIR };
    hidx_t to_walk = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, base);
    if (to_walk <= 0) exits("fixture");
    for (int pivot = 0; pivot < 2; pivot++) {
        volatile s64 *r = &g_sn_leg[pivot * 5];
        r[0] = sys_new_root_for_proc(self, (u64)to_walk, pivot);
        sr_look(self, &n);
        r[1] = n.root == base;
        g_st_no_open_clone = true;
        r[2] = sys_new_root_for_proc(self, (u64)dir, pivot);
        g_st_no_open_clone = false;
        sr_look(self, &n);
        r[2] = r[2] == -1 && n.root == base;
        r[3] = sys_new_root_for_proc(self, (u64)dir, pivot);
        r[4] = sr_stat(self, "/here");
    }
    g_sn_leg[10] = open->ref == 1 && base->ref == 1;    // the table's
    territory_drop_root(self->territory);
    g_sn_leg[11] = sys_new_root_for_proc(self, (u64)dir, true);
    g_sn_leg[12] = sys_new_root_for_proc(self, (u64)dir, false);
    exits("ok");
}

void test_spawn_root_a_new_root(void) {
    for (int i = 0; i < 13; i++) g_sn_leg[i] = -7777;
    int pid = rfork(RFPROC, sn_child, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    for (int i = 0; i < 10; i += 5) {
        volatile s64 *r = &g_sn_leg[i];
        TEST_ASSERT(r[0] == 0 && r[1] == 1, "one that was opened to walk from is the root itself");
        TEST_EXPECT_EQ(r[2], (s64)1, "a server that would not have it: refused, and the root stays");
        TEST_EXPECT_EQ(r[3], (s64)0, "one that is open for reading is taken");
        TEST_EXPECT_EQ(r[4], (s64)0, "and what is in it is found");
    }
    TEST_EXPECT_EQ(g_sn_leg[10], (s64)1, "no call kept what it was given");
    TEST_EXPECT_EQ(g_sn_leg[11], (s64)-1, "a pivot exchanges a root and makes none");
    TEST_EXPECT_EQ(g_sn_leg[12], (s64)0, "which a chroot does");
}

// The root is the directory itself and nothing that a lookup of it would add: no search
// permission of the spawner's, and not what is mounted on it. A mount there is the child's
// own to cross, with the mark it carries.
static volatile s64 g_sd_leg[8];
static void sd_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t dir;
    u64    u;
    struct Spoor *open = st_fixture(self, &dir, &u), *over = spoor_alloc(&g_st_dev);
    if (!over) exits("fixture");
    over->qid = (struct Qid){ .path = 3, .type = QTDIR };
    const u64 at = u + 512, tail = sr_root_tail((u32)dir, 0);
    static struct sr_ns n;
    int why = 0;

    g_st_mode = 0;
    struct Spoor *w = stalk_err(self, open, ".", 1, STALK_WALK, 0, &why);
    g_sd_leg[0] = w ? 0 : -why;
    if (w) spoor_clunk(w);
    g_sd_leg[1] = sr_finish((int)sr_record(at, u, SPAWN_EXT_ROOT, &tail, 1, SPAWN_DEBUG_HELD));
    g_st_mode = 0755;

    if (mount(self->territory, over, open, MREPL | MNOEXEC) != 0) exits("fixture");
    w = stalk_err(self, open, ".", 1, STALK_WALK, 0, &why);
    g_sd_leg[2] = w ? (s64)w->qid.path : -why;
    if (w) spoor_clunk(w);
    s64 pid = sr_record(at, u, SPAWN_EXT_ROOT, &tail, 1, SPAWN_DEBUG_HELD);
    struct Proc *c = pid > 0 ? proc_find_by_pid((int)pid) : NULL;
    sr_look(c, &n);
    g_sd_leg[3] = n.root && !n.opened ? (s64)n.qid : -1;
    g_sd_leg[4] = n.mounts;
    g_sd_leg[5] = sr_stat(c, "/here");
    g_sd_leg[6] = c && mount_noexec_covers(c->territory, over->dc, over->devno);
    g_sd_leg[7] = sr_finish((int)pid);
    spoor_clunk(over);
    exits("ok");
}

void test_spawn_root_the_directory_itself(void) {
    for (int i = 0; i < 8; i++) g_sd_leg[i] = -7777;
    int pid = rfork(RFPROC, sd_child, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    g_st_mode = 0755;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    TEST_EXPECT_EQ(g_sd_leg[0], (s64)-T_E_ACCES, "control: the spawner may not search it");
    TEST_EXPECT_EQ(g_sd_leg[1], (s64)0, "and may make it a child's root");
    TEST_EXPECT_EQ(g_sd_leg[2], (s64)3, "control: a lookup crosses a mount on it");
    TEST_EXPECT_EQ(g_sd_leg[3], (s64)1, "the root is the directory under it, unopened");
    TEST_EXPECT_EQ(g_sd_leg[4], (s64)1, "with the mount in the child's table");
    TEST_EXPECT_EQ(g_sd_leg[5], (s64)-T_E_NOENT, "which the child crosses");
    TEST_EXPECT_EQ(g_sd_leg[6], (s64)1, "and its noexec mark");
    TEST_EXPECT_EQ(g_sd_leg[7], (s64)0, "and runs");
}

// A handle opened on a union: its whole union stays reachable from the unopened form, which
// comes from the member's unopened Spoor, because a server may refuse even a copy of an
// opened one.
static volatile s64 g_su_leg[6];
static void su_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t dir;
    u64    u;
    int    why = 0;
    struct Spoor *open = st_fixture(self, &dir, &u), *first = stalk_unopened(open, &why);
    struct Spoor *lib = sr_dir(self, "/lib", STALK_OPEN), *at = sr_dir(self, "/bin", STALK_MOUNT);
    if (!first || !lib || !at || mount(self->territory, first, at, MREPL) != 0 ||
        mount(self->territory, lib, at, MAFTER) != 0) exits("fixture");
    struct Spoor *h = sr_bin(self);
    if (!h) exits("fixture");
    g_st_no_open_clone = true;
    struct Spoor *no = stalk_unopened(open, &why);
    g_su_leg[0] = no ? 0 : -why;
    struct Spoor *d = stalk_unopened(h, &why);
    g_su_leg[1] = d ? 0 : -why;
    g_su_leg[2] = d && d->dev == &g_st_dev && !(d->flag & COPEN);
    static const char *const name[3] = { "here", "libc.so", "hello" };
    static const u64         len[3]  = { 4, 7, 5 };
    for (u32 i = 0; i < 3; i++) {
        struct Spoor *q = d ? stalk_err(self, d, name[i], len[i], STALK_WALK, 0, &why) : NULL;
        g_su_leg[3 + i] = q ? 0 : -why;
        if (q) spoor_clunk(q);
    }
    g_st_no_open_clone = false;
    if (no) spoor_clunk(no);
    if (d) spoor_clunk(d);
    spoor_clunk(h);
    spoor_clunk(at);
    spoor_clunk(lib);
    spoor_clunk(first);
    exits("ok");
}

void test_spawn_root_a_union(void) {
    for (int i = 0; i < 6; i++) g_su_leg[i] = -7777;
    int pid = rfork(RFPROC, su_child, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    g_st_no_open_clone = false;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    TEST_EXPECT_EQ(g_su_leg[0], (s64)-T_E_INVAL, "control: the server copies nothing opened");
    TEST_EXPECT_EQ(g_su_leg[1], (s64)0, "a union's handle has its unopened form all the same");
    TEST_EXPECT_EQ(g_su_leg[2], (s64)1, "which is the first member, unopened");
    TEST_EXPECT_EQ(g_su_leg[3], (s64)0, "from it the first member's names resolve");
    TEST_EXPECT_EQ(g_su_leg[4], (s64)0, "and the second's");
    TEST_EXPECT_EQ(g_su_leg[5], (s64)-T_E_NOENT, "control: and not the covered directory's");
}

// A confined child with a root. It has the names of that root and the mounts there, and all
// else is as for one without: no code, no child, no console, no session, no terminal. Then the
// same of a child with the same root that is not confined.
enum { CR_STAT, CR_MOUNTED, CR_OUTSIDE, CR_OPEN, CR_READ, CR_CODE, CR_SPAWN, CR_CHILD, CR_PUTS, CR_ATTACH, CR_TTY, CR_N };
static volatile s64 g_cr_leg[2][CR_N];
static void cr_child(void *arg) {
    volatile s64 *r = g_cr_leg[(uintptr_t)arg];
    struct Proc *self = current_thread()->proc;
    s64 u = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    if (u <= 0 || !sr_put((u64)u, "/libc.so/bin/hello")) exits("fixture");
    const u64 lib = (u64)u, out = (u64)u + 8, own = (u64)u + 12, scratch = (u64)u + 512;
    r[CR_STAT]    = sr_call(SYS_STAT, own, 6, scratch, 0, 0, 0);
    r[CR_MOUNTED] = sr_call(SYS_STAT, lib, 8, scratch, 0, 0, 0);
    r[CR_OUTSIDE] = sr_call(SYS_STAT, out, 10, scratch, 0, 0, 0);
    r[CR_OPEN]    = sr_call(SYS_OPEN, SYS_WALK_OPEN_FROM_ROOT, own, 6, 0, 0, 0);
    const u64 f = (u64)r[CR_OPEN], rx = BURROW_PROT_READ | BURROW_PROT_EXEC;
    r[CR_READ]    = sr_call(SYS_BURROW_MAP_FILE, f, 0, PAGE_SIZE, BURROW_PROT_READ, 0, 0);
    r[CR_CODE]    = sr_call(SYS_BURROW_MAP_FILE, f, 0, PAGE_SIZE, rx, 0, 0);
    struct sys_spawn_args a = { .name_va = own, .name_len = 6 };
    r[CR_SPAWN]   = uaccess_copy_out(scratch, &a, sizeof(a)) != 0 ? -7777
                  : sr_call(SYS_SPAWN_FULL_ARGV, scratch, 0, 0, 0, 0, 0);
    if (r[CR_SPAWN] > 0) { int st; (void)wait_pid_for((int)r[CR_SPAWN], 0, &st); }
    r[CR_CHILD]   = sr_child();
    r[CR_PUTS]    = sr_console();
    r[CR_ATTACH]  = sr_call(SYS_ATTACH_9P, 900, 900, own, 1, 0, 0);
    r[CR_TTY]     = sr_call(SYS_TTY_ACQUIRE, 900, 0, 0, 0, 0, 0);
    exits("ok");
}

void test_spawn_root_confined_with_a_root(void) {
    struct Proc *self = current_thread()->proc;
    // /lib before /bin's own files, by a mount on the directory that is the root.
    struct Spoor *lib = sr_dir(self, "/lib", STALK_WALK), *bin = sr_dir(self, "/bin", STALK_MOUNT);
    int mounted = lib && bin ? mount(self->territory, lib, bin, MBEFORE) : -9;
    bool ran[2] = { false, false };
    for (u32 k = 0; k < 2 && mounted == 0; k++) {
        for (int i = 0; i < CR_N; i++) g_cr_leg[k][i] = -7777;
        const struct proc_birth birth = { .root_set = true, .root = bin, .confined = k == 0 };
        int st = -1, pid = rfork_spawn_under(RFPROC, cr_child, (void *)(uintptr_t)k, CAP_NONE, &birth);
        ran[k] = pid > 0 && wait_pid_for(pid, 0, &st) == pid && st == 0;
    }
    int undone = mounted == 0 ? unmount(self->territory, bin) : -1;
    if (lib) spoor_clunk(lib);
    if (bin) spoor_clunk(bin);
    TEST_ASSERT(mounted == 0 && undone == 0 && ran[0] && ran[1], "both ran");
    for (int k = 0; k < 2; k++) {
        volatile s64 *r = g_cr_leg[k];
        TEST_ASSERT(r[CR_STAT] == 0 && r[CR_MOUNTED] == 0, "it has the root's names, and those mounted there");
        TEST_EXPECT_EQ(r[CR_OUTSIDE], (s64)-T_E_NOENT, "and none of its spawner's");
        TEST_ASSERT(r[CR_OPEN] >= 0 && r[CR_READ] > 0, "it opens and maps a file, to read");
    }
    for (int i = CR_CODE; i < CR_N; i++) {
        TEST_EXPECT_EQ(g_cr_leg[0][i], (s64)-T_E_ACCES, "confined, it gets no code, child, console, session or terminal");
        TEST_ASSERT(g_cr_leg[1][i] != -T_E_ACCES && g_cr_leg[1][i] != -7777, "control: that is not why the other is refused");
    }
    TEST_ASSERT(g_cr_leg[1][CR_CODE] >= 0 && g_cr_leg[1][CR_SPAWN] > 0, "control: which gets code, and starts a program");
}

// A child whose root is a joined directory that was mounted elsewhere: [/bin, /lib itself] on
// /srv, then what is left of it when /bin has gone, while /lib is still both.
void test_spawn_root_a_joined_root(void) {
    struct Proc *self = current_thread()->proc;
    static struct sr_ns n;
    struct Spoor *bin = sr_dir(self, "/bin", STALK_WALK), *lib = sr_dir(self, "/lib", STALK_MOUNT);
    struct Spoor *srv = sr_dir(self, "/srv", STALK_MOUNT);
    int  before = territory_nmounts(self->territory);
    bool base = bin && lib && srv && mount(self->territory, bin, lib, MBEFORE) == 0;
    struct Spoor *joined = base ? sr_dir(self, "/lib", STALK_OPEN) : NULL;
    int  made = joined ? mount(self->territory, joined, srv, MREPL) : -9;
    enum { OF_BIN, OF_LIB, UP, NOTHING, N };
    static const char *const name[N] = { "/hello", "/libc.so", "/../hello", "/not-there" };
    s64  got[3][N];
    int  ended[3] = { -1, -1, -1 }, left = -1;
    bool born[3] = { false, false, false };
    // The mounted union, by its directory and by a handle on it; then the copy alone.
    for (int k = 0; k < 3 && made == 0; k++) {
        if (k == 2) left = unmount(self->territory, srv);
        struct Spoor *h = k == 0 ? srv : sr_dir(self, "/srv", STALK_OPEN), *root = NULL;
        int why = 0;
        if (h) root = k == 0 ? srv : stalk_unopened(h, &why);
        int pid = root ? sr_spawn_as(NULL, 0u, true, root, k == 1) : -1;
        struct Proc *c = pid > 0 ? proc_find_by_pid(pid) : NULL;
        sr_look(c, &n);
        born[k] = c && n.root == root && proc_confined(c) == (k == 1);
        for (int i = 0; i < N; i++) got[k][i] = sr_stat(c, name[i]);
        ended[k] = sr_finish(pid);
        if (k != 0 && root) spoor_clunk(root);
        if (k != 0 && h) spoor_clunk(h);
    }
    int undone = made == 0 ? unmount(self->territory, srv) : -1;
    if (base) undone |= unmount(self->territory, lib);
    int after = territory_nmounts(self->territory);
    if (joined) spoor_clunk(joined);
    if (srv) spoor_clunk(srv);
    if (lib) spoor_clunk(lib);
    if (bin) spoor_clunk(bin);

    TEST_ASSERT(made == 0 && left == 0 && undone == 0 && after == before, "the mounts, made and undone");
    for (int k = 0; k < 3; k++) {
        TEST_ASSERT(born[k] && ended[k] == 0, "a child with that root, which runs");
        TEST_EXPECT_EQ(got[k][OF_LIB], (s64)0, "it finds what is in the covered directory");
        TEST_EXPECT_EQ(got[k][NOTHING], (s64)-T_E_NOENT, "control: and not what is not");
        s64 want = k < 2 ? 0 : -T_E_NOENT;
        TEST_EXPECT_EQ(got[k][OF_BIN], want, "and what was joined to it, while that is mounted there");
        TEST_EXPECT_EQ(got[k][UP], want, "as from its top");
    }
}

// =============================================================================
// What a spawn may not pass on.
// =============================================================================

void test_spawn_root_a_service_file_stays(void) {
    struct Proc *self = current_thread()->proc;
    hidx_t rd = -1, wr = -1;
    int mk = sys_pipe_for_proc(self, &rd, &wr);
    struct Spoor *srv = devsrv.attach("");
    hidx_t h = srv ? handle_alloc(self, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER, srv) : -1;
    struct Handle s;
    int fd_refs = -1, after = -1, pid = -1, ok = -1, st = -1, dup = 0;
    if (mk == 0 && h >= 0 && handle_get(self, wr, &s) == 0) {
        struct Spoor *w = s.obj;
        fd_refs = __atomic_load_n(&w->fd_refs, __ATOMIC_ACQUIRE);
        u32 fds[2] = { (u32)wr, (u32)h };
        dup = handle_dup(self, h, RIGHT_READ);
        pid = sys_spawn_full_argv_for_proc(self, "/bin/hello", 10, NULL, 0u, 0u, fds, 2u, CAP_NONE, 0u);
        after = __atomic_load_n(&w->fd_refs, __ATOMIC_ACQUIRE);
        ok  = sys_spawn_full_argv_for_proc(self, "/bin/hello", 10, NULL, 0u, 0u, fds, 1u, CAP_NONE, 0u);
        if (ok > 0) (void)wait_pid_for(ok, 0, &st);
        if (pid > 0) { int x; (void)wait_pid_for(pid, 0, &x); }
        handle_put(&s);
    }
    if (h >= 0) (void)handle_close(self, h);
    if (mk == 0) {
        (void)handle_close(self, rd);
        (void)handle_close(self, wr);
    }
    TEST_ASSERT(mk == 0 && h >= 0 && fd_refs == 1, "fixture");
    TEST_ASSERT(dup < 0, "control: dup refuses a /srv file");
    TEST_EXPECT_EQ(pid, -(int)T_E_OPNOTSUPP, "and so does a spawn");
    TEST_EXPECT_EQ(after, fd_refs, "giving back what it had taken for the child");
    TEST_ASSERT(ok > 0, "control: the pipe alone is passed on");
}

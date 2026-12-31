/* Executes the series-produced posix_spawn C, not a second interpreter.
 * Mock only native handles/spawn/open/close. The host's POSIX ABI is not the
 * target ABI; the separate Pouch cross-compile checks that translation unit. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* musl's values. */
#define POSIX_SPAWN_RESETIDS 1
#define POSIX_SPAWN_SETPGROUP 2
#define POSIX_SPAWN_SETSIGDEF 4
#define POSIX_SPAWN_SETSIGMASK 8
#define POSIX_SPAWN_USEVFORK 64
#define POSIX_SPAWN_SETSID 128
typedef struct { int __flags; pid_t __pgrp; unsigned long long __caps; int __root; unsigned __more; unsigned long long __incarnation; int __account; } posix_spawnattr_t;
typedef struct { void *__actions; } posix_spawn_file_actions_t;
#include "fdop-test.h"
#define hidden
#include "_pouch_process.h"
#include "_pouch_fs.h"

static int deny_probe, query_error;
#define SYS_thyla_handle_flags_get 129
#ifndef QUERY_MODE
#define QUERY_MODE 1
#endif
static int descriptor_flags[256], want_count=3;
/* The number that is a service's post and no file, -1 for none. */
static int post = -1;
static int handles[256], spawned[16], nspawned, calls, opens, fails;
/* What the kernel was handed: the program's name, the child's directory ("" for
 * no tail), its environment; and the last path opened in the parent. */
static char got_name[64], got_cwd[64], got_env[64], got_open[64], found[64];
static const char *search_path;
/* The one group with a member; the group of the job tail, -1 for no tail; and
 * the program that was opened for execution, "" when none was. */
#define LIVE_GROUP 500
static int got_group; static char got_probe[64];
/* The root tail: the caller's number, NO_ROOT for the flag that asks for none, UNASKED
 * without a tail. And the record's mask of capabilities. */
#define NO_ROOT (-1)
#define UNASKED (-2)
#define DIRECTORY 700
static int got_root, got_confined, confine; static unsigned long long got_caps;
/* The account tail: the caller's number, -1 without a tail; the account of that number was made
 * as the ACCOUNT_BORN-th. */
#define ACCOUNT 701
#define ACCOUNT_BORN 0x100000007ull
static int got_account; static unsigned long long got_incarnation;
static int alloc_handle(int object) {
    for (int i = 0; i < 256; ++i) if (!handles[i]) {
        handles[i] = object; return i;
    }
    return -1;
}
static int mock_close(int fd) {
    assert(fd >= 0 && fd < 256 && handles[fd]);
    handles[fd] = 0; return 0;
}
/* The public close is a cancellation point, and posix_spawn is none. */
static int points;
static int __attribute__((unused)) a_cancellation_point(int fd) { ++points; return mock_close(fd); }
static int mock_open(const char *path, int flags, ...) {
    (void)flags; ++opens; snprintf(got_open, sizeof got_open, "%s", path);
    if (!strcmp(path, "fail")) { errno = EACCES; return -1; }
    return alloc_handle(900);
}
/* The walk of "dir/.": one name each for the three ways it fails. */
static int mock_stat(const char *path, struct stat *st) {
    (void)st;
    if (strlen(path) < 2 || strcmp(path + strlen(path) - 2, "/.")) { errno = EIO; return -1; }
    errno = strstr(path, "missing") ? ENOENT : strstr(path, "file") ? ENOTDIR :
        strstr(path, "locked") ? EACCES : 0;
    return errno ? -1 : 0;
}
static int mock_access(const char *path, int mode) {
    assert(mode == X_OK);
    if (!strcmp(path, found)) return 0;
    errno = ENOENT; return -1;
}
static const char *mock_getenv(const char *name) {
    assert(!strcmp(name, "PATH")); return search_path;
}
static long __attribute__((unused)) mock_syscall2(long number, long fd, long rights) {
    assert(number == SYS_thyla_dup);
    assert(rights == POUCH_RIGHT_READ || rights == POUCH_RIGHT_WRITE);
    if (fd < 0 || fd >= 256 || !handles[fd] || fd == deny_probe) return -1;
    return alloc_handle(handles[fd]);
}
/* The kernel's answer to "may this be run", for a program named "locked". */
static long mock_syscall4(long number, long from, const char *path, size_t len, unsigned how) {
    assert(number == SYS_thyla_open && from == POUCH_FROM_ROOT && how == POUCH_OEXEC);
    snprintf(got_probe, sizeof got_probe, "%.*s", (int)len, path);
    return strstr(got_probe, "locked") ? -EACCES : alloc_handle(901);
}
static long mock_syscall1(long number, long arg) {
    if (number == SYS_thyla_handle_flags_get) {
        if (query_error) return -query_error;
        return arg < 0 || arg >= 256 || !handles[arg] ? -EBADF : descriptor_flags[arg];
    }
    if (number == SYS_thyla_fd_devclass)
        return arg < 0 || arg >= 256 || !handles[arg] || handles[arg] == ACCOUNT || arg == post ? -EBADF : 'c';
    if (number == SYS_thyla_close) return mock_close((int)arg);
    assert(number == SYS_thyla_spawn_full_argv);
    struct pouch_spawn_args *sa = (void *)(uintptr_t)arg;
    unsigned int *fds = (void *)(uintptr_t)sa->fd_list_va;
    ++calls; nspawned = sa->fd_count;
    snprintf(got_name, sizeof got_name, "%.*s", (int)sa->name_len, (const char *)(uintptr_t)sa->name_va);
    /* The tails as the kernel reads them: after the 104 bytes, in bit order. */
    const char *tail = (const char *)sa + 104;
    if (sa->ext_flags & 1u) {
        struct pouch_spawn_ext_cwd c; memcpy(&c, tail, sizeof c); tail += sizeof c;
        assert(!c.cwd_flags && c.cwd_len);
        snprintf(got_cwd, sizeof got_cwd, "%.*s", (int)c.cwd_len, (const char *)(uintptr_t)c.cwd_va);
    }
    assert((sa->ext_flags & ~(1u | 1u << 3 | 1u << 4 | 1u << 5)) == 4u);
    struct pouch_spawn_ext_env e; memcpy(&e, tail, sizeof e); tail += sizeof e;
    /* Another tail's words read as an address: a number or a handle below, and flags above. */
    if (e.env_len && (e.env_va <= 1ull << 32 || (unsigned)e.env_va < 256)) return -EFAULT;
    if (e.env_len && e.env_len < sizeof got_env) memcpy(got_env, (const char *)(uintptr_t)e.env_va, e.env_len);
    got_caps = sa->cap_mask;
    if (sa->ext_flags & 1u << 3) {
        struct pouch_spawn_ext_account a; memcpy(&a, tail, sizeof a); tail += sizeof a;
        if (a.account_flags) return -1;
        got_account = (int)a.account_h; got_incarnation = a.incarnation;
        if (a.account_h >= 256 || handles[a.account_h] != ACCOUNT) return -EBADF;
        if (!a.incarnation) return -EINVAL;
        if (a.incarnation != ACCOUNT_BORN) return -ESTALE;
    }
    if (sa->ext_flags & 1u << 4) {
        struct pouch_spawn_ext_root r; memcpy(&r, tail, sizeof r); tail += sizeof r;
        const int none = r.root_flags & 1u;
        if (r.root_flags & ~3u) return -1;
        if (sa->ext_flags & 1u || (none && (r.root_fd || r.root_flags != 1u))) return -EINVAL;
        got_root = none ? NO_ROOT : (int)r.root_fd; got_confined = !!(r.root_flags & 2u);
        if (!none && (r.root_fd >= 256 || !handles[r.root_fd])) return -EBADF;
        if (!none && handles[r.root_fd] != DIRECTORY) return -ENOTDIR;
    }
    if (sa->ext_flags & 1u << 5) {
        struct pouch_spawn_ext_job j; memcpy(&j, tail, sizeof j); got_group = (int)j.pgid;
        if (j.job_flags || j.tty_fd || j.job_reserved) return -1;
        if (got_group < 0) return -EINVAL;
    }
    /* The program is judged before the group, with the same answer. */
    if (strstr(got_name, "locked")) return -EACCES;
    if (got_group > 0 && got_group != LIVE_GROUP) return -EACCES;
    assert(nspawned <= 16);
    for (int i = 0; i < nspawned; ++i) {
        if (fds[i] >= 256 || !handles[fds[i]] || handles[fds[i]] == ACCOUNT || (int)fds[i] == post) return -1;
        spawned[i] = handles[fds[i]];
    }
    return 42;
}
#define posix_spawn pouch_spawn_under_test
#define open mock_open
#define close a_cancellation_point
#define stat(path, st) mock_stat(path, st)
#define access mock_access
#define getenv mock_getenv
#define __syscall1 mock_syscall1
#define __syscall2 mock_syscall2
#define __syscall mock_syscall4
#include "spawn-under-test.c"
#define posix_spawnp pouch_spawnp_under_test
#include "spawnp-under-test.c"
#undef posix_spawnp
#undef posix_spawn
#include "setroot-under-test.c"
#include "setconfinedroot-under-test.c"
#include "setcaps-under-test.c"
#include "setaccount-under-test.c"
#undef stat
#undef access
#undef getenv
#undef open
#undef close

static struct fdop *head;
static void add(int cmd, int dst, int src) {
    struct fdop *op = calloc(1, sizeof(*op) + 16);
    assert(op); op->cmd = cmd; op->fd = dst; op->srcfd = src;
    strcpy(op->path, "fixture");
    op->next = head;
    if (head) head->prev = op;
    head = op;
}
static void reset(void) {
    while (head) { struct fdop *next = head->next; free(head); head = next; }
    memset(handles, 0, sizeof handles);
    memset(descriptor_flags, 0, sizeof descriptor_flags); want_count=3;
    /* Real FLAGS_GET words carry the open-file status beside bit0: write
     * mode on the output streams, read-write + nonblock on fd 8. */
    descriptor_flags[1] = descriptor_flags[2] = 0x100; descriptor_flags[8] = 0x600;
    memset(spawned, 0, sizeof spawned);
    for (int i = 0; i < 3; ++i) handles[i] = 100 + i;
    handles[8] = 108; handles[100] = 200;
    calls = opens = nspawned = 0; deny_probe = post = -1; query_error = 0;
    got_name[0] = got_cwd[0] = got_open[0] = found[0] = 0; search_path = NULL;
    memset(got_env, 0, sizeof got_env);
    got_group = -1; got_probe[0] = 0;
    got_root = UNASKED; got_confined = confine = 0; got_caps = 0; handles[9] = DIRECTORY; got_account = -1; got_incarnation = 0; handles[10] = ACCOUNT;
}
static void check(const char *name, int want, int stdout_object, int want_opens) {
    int before[256], before_flags[256]; memcpy(before, handles, sizeof before);
    memcpy(before_flags,descriptor_flags,sizeof before_flags);
    posix_spawn_file_actions_t fa = { .__actions = head };
    pid_t pid = -123;
    char *argv[] = { "child", NULL };
    int r = pouch_spawn_under_test(&pid, "/child", &fa, NULL, argv, NULL);
    int ok = r == want && opens == want_opens && !memcmp(before, handles, sizeof before) && !memcmp(before_flags,descriptor_flags,sizeof before_flags);
    if (!want) ok &= calls == 1 && pid == 42 && nspawned == want_count && spawned[1] == stdout_object;
    else ok &= calls == (want == ENOENT || want == EIO) && pid == -123;
    printf("%s %s: result=%d spawn=%d opens=%d stdout=%d\n", ok ? "PASS" : "FAIL", name, r, calls, opens, spawned[1]);
    fails += !ok;
}
static void path_action(int cmd, int dst, const char *path) {
    add(cmd, dst, 0); assert(strlen(path) < 16); strcpy(head->path, path);
}
/* `cwd` and `opened`: what the kernel and the parent's open must have been given. */
static void check_dir(const char *name, int search, const char *prog, int want,
                      const char *cwd, const char *sent, const char *opened) {
    posix_spawn_file_actions_t fa = { .__actions = head };
    pid_t pid = -123;
    char *argv[] = { "child", NULL }, *envp[] = { "K=v", NULL };
    int r = (search ? pouch_spawnp_under_test : pouch_spawn_under_test)(&pid, prog, &fa, NULL, argv, envp);
    int ok = r == want && !strcmp(got_open, opened) && opens == !!opened[0];
    if (!want) ok &= calls == 1 && pid == 42 && !strcmp(got_cwd, cwd) && !strcmp(got_name, sent) && !strcmp(got_env, "K=v");
    else ok &= !calls && pid == -123;
    printf("%s %s: result=%d spawn=%d cwd='%s' name='%s' open='%s' env='%s'\n", ok ? "PASS" : "FAIL",
           name, r, calls, got_cwd, got_name, got_open, got_env);
    fails += !ok;
}
/* `group`: what the job tail must have named, -1 for no tail. `probe`: the program
 * asked about after a refusal. `sent`: whether the kernel was called at all. */
static void check_attr(const char *name, int search, const char *prog, int flags, pid_t pgrp,
                       int want, int sent, int group, const char *cwd, const char *probe) {
    int before[256]; memcpy(before, handles, sizeof before);
    posix_spawn_file_actions_t fa = { .__actions = head };
    posix_spawnattr_t attr = { .__flags = flags, .__pgrp = pgrp };
    pid_t pid = -123;
    char *argv[] = { "child", NULL }, *envp[] = { "K=v", NULL };
    int r = (search ? pouch_spawnp_under_test : pouch_spawn_under_test)(&pid, prog, &fa, &attr, argv, envp);
    int ok = r == want && calls == sent && pid == (want ? -123 : 42) && !strcmp(got_probe, probe) &&
        !memcmp(before, handles, sizeof before);
    if (sent) ok &= got_group == group && !strcmp(got_cwd, cwd) && !strcmp(got_env, "K=v");
    printf("%s %s: result=%d spawn=%d group=%d cwd='%s' env='%s' probe='%s'\n", ok ? "PASS" : "FAIL",
           name, r, calls, got_group, got_cwd, got_env, got_probe);
    fails += !ok;
}
/* `root` and `caps`: what is asked of the setters, UNASKED and NULL for nothing. With
 * `confine` the root is asked for with confinement. */
static void check_root(const char *name, int search, const char *prog, int flags, int root,
                       const unsigned long long *caps, int want, int sent, int group) {
    int before[256]; memcpy(before, handles, sizeof before);
    posix_spawn_file_actions_t fa = { .__actions = head };
    for (int first = 0; first < 2; first++) {
        posix_spawnattr_t attr = { .__flags = flags, .__pgrp = group > 0 ? group : 0 };
        int set = 0;
        if (first && caps) set |= posix_spawnattr_setcaps_np(&attr, *caps);
        if (root != UNASKED) set |= (confine ? posix_spawnattr_setconfinedroot_np : posix_spawnattr_setroot_np)(&attr, root);
        if (!first && caps) set |= posix_spawnattr_setcaps_np(&attr, *caps);
        pid_t pid = -123;
        char *argv[] = { "child", NULL }, *envp[] = { "K=v", NULL };
        got_root = UNASKED; got_confined = 0; got_group = -1; got_caps = 0; calls = opens = 0;
        int r = (search ? pouch_spawnp_under_test : pouch_spawn_under_test)(&pid, prog, &fa, &attr, argv, envp);
        int ok = !set && attr.__flags == flags && r == want && calls == sent && pid == (want ? -123 : 42) &&
            !memcmp(before, handles, sizeof before) && (sent || !opens);
        if (sent) ok &= got_root == root && got_confined == confine && got_group == group && got_caps == (caps ? *caps : ~0ULL) &&
            !strcmp(got_env, "K=v");
        printf("%s %s: result=%d spawn=%d opens=%d root=%d confined=%d group=%d caps=%llx\n", ok ? "PASS" : "FAIL",
               name, r, calls, opens, got_root, got_confined, got_group, got_caps);
        fails += !ok;
    }
}
/* `root`: as above. The account is asked for before the root or after it, which is the same, and each
 * once more for a child that keeps no capability, which is asked for first, as a browser does it. */
static void check_account(const char *name, int search, const char *prog, int flags, int account, unsigned long long incarnation,
                          int root, int want, int sent) {
    int before[256]; memcpy(before, handles, sizeof before);
    posix_spawn_file_actions_t fa = { .__actions = head };
    for (int way = 0; way < 4; way++) {
        int first = way & 1, cut = way & 2;
        posix_spawnattr_t attr = { .__flags = flags, .__pgrp = flags ? LIVE_GROUP : 0 };
        int set = cut ? posix_spawnattr_setcaps_np(&attr, 0) : 0;
        if (first && root != UNASKED) set |= posix_spawnattr_setroot_np(&attr, root);
        set |= posix_spawnattr_setaccount_np(&attr, account, incarnation);
        if (!first && root != UNASKED) set |= posix_spawnattr_setroot_np(&attr, root);
        pid_t pid = -123;
        char *argv[] = { "child", NULL }, *envp[] = { "K=v", NULL };
        got_root = UNASKED; got_group = got_account = -1; got_incarnation = 0; got_caps = 1; calls = opens = 0;
        int r = (search ? pouch_spawnp_under_test : pouch_spawn_under_test)(&pid, prog, &fa, &attr, argv, envp);
        int ok = !set && attr.__flags == flags && r == want && calls == sent && pid == (want ? -123 : 42) &&
            !memcmp(before, handles, sizeof before) && (sent || !opens);
        if (sent) ok &= got_account == account && got_incarnation == incarnation && got_caps == (cut ? 0 : ~0ULL) && !strcmp(got_env, "K=v");
        if (!want) ok &= got_root == root && got_group == (flags ? LIVE_GROUP : -1);
        printf("%s %s: result=%d spawn=%d opens=%d account=%d of %llx root=%d group=%d\n", ok ? "PASS" : "FAIL",
               name, r, calls, opens, got_account, got_incarnation, got_root, got_group);
        fails += !ok;
    }
}
int main(void) {
    reset(); add(FDOP_CLOSE, 8, 0); add(FDOP_DUP2, 1, 8);
    check("closed-low-source", EBADF, 0, 0);
    reset(); add(FDOP_CLOSE, 100, 0); add(FDOP_DUP2, 1, 100);
    check("closed-high-source", EBADF, 0, 0);
    reset(); add(FDOP_CLOSE, 1, 0); add(FDOP_DUP2, 1, 1);
    check("closed-self-dup", EBADF, 0, 0);
    reset(); add(FDOP_OPEN, 1, 0); add(FDOP_DUP2, 2, 3);
    check("temporary-does-not-create-child-source", EBADF, 0, QUERY_MODE ? 0 : 1);
    reset(); handles[2] = 0; add(FDOP_OPEN, 1, 0); add(FDOP_DUP2, 2, 2);
    check("temporary-does-not-resurrect-missing-stderr", EBADF, 0, QUERY_MODE ? 0 : 1);
    reset(); add(FDOP_DUP2, 1, 99);
    check("missing-original-source", QUERY_MODE ? EBADF : ENOENT, 0, 0);
    reset(); add(FDOP_DUP2, 1, -1);
    check("negative-source", EBADF, 0, 0);
    reset(); add(FDOP_DUP2, 1, 8); add(FDOP_CLOSE, 8, 0);
    check("dup-then-close", 0, 108, 0);
    reset(); add(FDOP_DUP2, 1, 100); add(FDOP_CLOSE, 100, 0);
    check("high-dup-then-close", 0, 200, 0);
    reset(); add(FDOP_CLOSE, 8, 0); add(FDOP_OPEN, 8, 0);
    add(FDOP_DUP2, 1, 8); add(FDOP_CLOSE, 8, 0);
    check("close-open-dup-close", 0, 900, 1);
    reset(); add(FDOP_DUP2, 4, 8); add(FDOP_CLOSE, 8, 0);
    add(FDOP_DUP2, 1, 4); add(FDOP_CLOSE, 4, 0);
    check("chain-survives-original-close", 0, 108, 0);
    reset(); add(FDOP_DUP2, 4, 8); add(FDOP_CLOSE, 4, 0);
    add(FDOP_DUP2, 1, 4);
    check("chain-close-invalidates", EBADF, 0, 0);
    reset(); add(FDOP_CLOSE, 8, 0); add(FDOP_DUP2, 8, 100);
    add(FDOP_DUP2, 1, 8); add(FDOP_CLOSE, 8, 0);
    check("close-dup-reestablishes", 0, 200, 0);
    reset(); add(FDOP_OPEN, 1, 0); strcpy(head->path, "fail");
    add(FDOP_DUP2, 2, 1);
    check("open-failure-no-spawn", EACCES, 0, 1);
    reset(); add(FDOP_DUP2, 4, 3); add(FDOP_OPEN, 1, 0);
    add(FDOP_DUP2, 2, 4); add(FDOP_CLOSE, 4, 0);
    check("temporary-cannot-capture-earlier-alias", EBADF, 0, QUERY_MODE ? 0 : 1);
    reset(); add(FDOP_DUP2, 4, 3); add(FDOP_CLOSE, 4, 0);
    add(FDOP_OPEN, 1, 0);
    check("temporary-cannot-capture-discarded-alias", EBADF, 0, QUERY_MODE ? 0 : 1);
    reset(); add(FDOP_OPEN, 3, 0); add(FDOP_DUP2, 1, 3); add(FDOP_CLOSE, 3, 0);
    check("child-open-may-establish-same-number", 0, 900, 1);
    reset(); deny_probe = 8; add(FDOP_DUP2, 1, 8);
    check("original-source-not-reprobed", 0, 108, 0);
    reset(); check("standard-streams", 0, 101, 0);
    reset(); add(FDOP_DUP2, 4, 99); add(FDOP_CLOSE, 4, 0);
    check("discarded-invalid-source-no-open", EBADF, 0, 0);
    reset(); add(FDOP_DUP2, 4, 99); add(FDOP_DUP2, 4, 8); add(FDOP_CLOSE, 4, 0);
    check("overwritten-invalid-source-no-open", EBADF, 0, 0);
    reset(); for (int i=3;i<256;i++) handles[i]=100+i;
    add(FDOP_DUP2, 1, 8);
    check("full-parent-table-needs-no-probes", 0, 108, 0);
    reset(); query_error = ENOSYS; add(FDOP_DUP2, 1, 8);
    check("query-unavailable-fails-before-spawn", ENOSYS, 0, 0);
    reset(); query_error = 1; add(FDOP_DUP2, 1, 8);
    check("legacy-query-unavailable-fails-before-spawn", ENOSYS, 0, 0);
    reset(); query_error = 1;
    check("legacy-query-unavailable-standard-streams", ENOSYS, 0, 0);
    reset(); descriptor_flags[2]|=1; want_count=2;
    check("flagged-trailing-stream-excluded",0,101,0);
    reset(); descriptor_flags[1]|=1;
    check("flagged-interior-stream-refused",EINVAL,0,0);
    reset(); post = 2; want_count = 2;
    check("a-listener-where-a-stream-was-is-left-out", 0, 101, 0);
    reset(); handles[1] = handles[2] = 0; post = 0; want_count = 0;
    check("a-listener-and-no-stream", 0, 0, 0);
    reset(); post = 2; add(FDOP_OPEN, 2, 0);
    check("a-stream-opened-in-a-listeners-place", 0, 101, 1);
    reset(); post = 2; add(FDOP_DUP2, 2, 2);
    check("a-listener-asked-for-is-refused", EIO, 0, 0);
    reset(); post = 8; add(FDOP_DUP2, 1, 8);
    check("a-listener-asked-for-as-output-is-refused", EIO, 0, 0);
    reset(); descriptor_flags[1]|=1; add(FDOP_DUP2,1,1);
    check("spawn-self-action-clears-child-flag",0,101,0);
    reset(); descriptor_flags[1]|=1; add(FDOP_DUP2,1,8);
    check("spawn-distinct-action-clears-child-flag",0,108,0);
    reset(); descriptor_flags[1]|=1; add(FDOP_OPEN,1,0);
    check("spawn-open-clears-child-flag",0,900,1);
    reset(); descriptor_flags[2]|=1; add(FDOP_DUP2,1,2); want_count=2;
    check("flagged-source-available-before-final-close",0,102,0);
    reset(); add(FDOP_OPEN,1,0); add(FDOP_OPEN,2,0); head->oflag=O_CLOEXEC;
    check("unsupported-open-flags-before-temporaries",ENOSYS,0,0);
    reset(); check_dir("no-directory", 0, "prog", 0, "", "prog", "");
    reset(); path_action(FDOP_CHDIR, -1, "/a");
    check_dir("absolute", 0, "/child", 0, "/a", "/child", "");
    reset(); path_action(FDOP_CHDIR, -1, "a");
    check_dir("relative-program-goes-as-it-is", 0, "prog", 0, "a", "prog", "");
    reset(); path_action(FDOP_CHDIR, -1, "a"); path_action(FDOP_CHDIR, -1, "../b");
    check_dir("relative-after-relative", 0, "/child", 0, "a/../b", "/child", "");
    reset(); path_action(FDOP_CHDIR, -1, "/"); path_action(FDOP_CHDIR, -1, "b");
    check_dir("one-separator", 0, "/child", 0, "/b", "/child", "");
    reset(); path_action(FDOP_CHDIR, -1, "a"); path_action(FDOP_CHDIR, -1, "/b");
    check_dir("absolute-replaces", 0, "/child", 0, "/b", "/child", "");
    reset(); path_action(FDOP_CHDIR, -1, "/a"); path_action(FDOP_OPEN, 1, "f");
    check_dir("open-in-the-directory", 0, "/child", 0, "/a", "/child", "/a/f");
    reset(); path_action(FDOP_OPEN, 1, "f"); path_action(FDOP_CHDIR, -1, "/a");
    check_dir("open-before-the-directory", 0, "/child", 0, "/a", "/child", "f");
    reset(); path_action(FDOP_CHDIR, -1, "/a"); path_action(FDOP_OPEN, 1, "/f");
    check_dir("absolute-open", 0, "/child", 0, "/a", "/child", "/f");
    reset(); path_action(FDOP_CHDIR, -1, "missing"); path_action(FDOP_OPEN, 1, "/f"); path_action(FDOP_CHDIR, -1, "/a");
    check_dir("missing-directory-stops-the-later-ones", 0, "/child", ENOENT, "", "", "");
    reset(); path_action(FDOP_CHDIR, -1, "/file"); path_action(FDOP_CHDIR, -1, "/a");
    check_dir("not-a-directory", 0, "/child", ENOTDIR, "", "", "");
    reset(); path_action(FDOP_CHDIR, -1, "/locked"); path_action(FDOP_CHDIR, -1, "/a");
    check_dir("not-searchable", 0, "/child", EACCES, "", "", "");
    reset(); path_action(FDOP_CHDIR, -1, "");
    check_dir("empty-name", 0, "/child", ENOENT, "", "", "");
    reset(); path_action(FDOP_FCHDIR, 8, "");
    check_dir("by-descriptor", 0, "/child", ENOSYS, "", "", "");
    reset(); path_action(FDOP_CHDIR, -1, "/a"); search_path = "/bin:"; strcpy(found, "/a/prog");
    check_dir("search-in-the-directory", 1, "prog", 0, "/a", "prog", "");
    reset(); path_action(FDOP_CHDIR, -1, "/a"); search_path = "sub"; strcpy(found, "/a/sub/prog");
    check_dir("search-below-the-directory", 1, "prog", 0, "/a", "sub/prog", "");
    reset(); path_action(FDOP_CHDIR, -1, "/a"); search_path = ":"; strcpy(found, "prog");
    check_dir("not-in-the-parents-own", 1, "prog", ENOENT, "", "", "");
    reset(); path_action(FDOP_CHDIR, -1, "/file"); search_path = "/bin"; strcpy(found, "/bin/prog");
    check_dir("search-needs-the-directory", 1, "prog", ENOTDIR, "", "", "");
    reset(); path_action(FDOP_FCHDIR, 8, ""); search_path = ":"; strcpy(found, "none");
    check_dir("search-by-descriptor", 1, "prog", ENOSYS, "", "", "");
    reset(); check_attr("group-without-its-flag", 0, "/child", 0, LIVE_GROUP, 0, 1, -1, "", "");
    reset(); check_attr("other-attributes", 0, "/child", POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF |
        POSIX_SPAWN_RESETIDS | POSIX_SPAWN_USEVFORK, 0, 0, 1, -1, "", "");
    reset(); check_attr("new-group", 0, "/child", POSIX_SPAWN_SETPGROUP, 0, 0, 1, 0, "", "");
    reset(); check_attr("join-a-group", 0, "/child", POSIX_SPAWN_SETPGROUP, LIVE_GROUP, 0, 1, LIVE_GROUP, "", "");
    reset(); path_action(FDOP_CHDIR, -1, "/a");
    check_attr("group-and-directory", 0, "/child", POSIX_SPAWN_SETPGROUP, LIVE_GROUP, 0, 1, LIVE_GROUP, "/a", "");
    reset(); search_path = "/bin"; strcpy(found, "/bin/prog");
    check_attr("group-of-a-searched-program", 1, "prog", POSIX_SPAWN_SETPGROUP, 0, 0, 1, 0, "", "");
    reset(); check_attr("group-with-nobody-in-it", 0, "/child", POSIX_SPAWN_SETPGROUP, 501, EPERM, 1, 501, "", "/child");
    reset(); path_action(FDOP_CHDIR, -1, "/a");
    check_attr("the-program-as-the-child-names-it", 0, "prog", POSIX_SPAWN_SETPGROUP, 501, EPERM, 1, 501, "/a", "/a/prog");
    reset(); check_attr("locked-program-and-a-group", 0, "/locked", POSIX_SPAWN_SETPGROUP, LIVE_GROUP, EACCES, 1, LIVE_GROUP, "", "/locked");
    reset(); check_attr("locked-program-in-a-new-group", 0, "/locked", POSIX_SPAWN_SETPGROUP, 0, EACCES, 1, 0, "", "");
    reset(); check_attr("locked-program", 0, "/locked", 0, 0, EACCES, 1, -1, "", "");
    reset(); path_action(FDOP_OPEN, 1, "f");
    check_attr("negative-group-refused-before-an-open", 0, "/child", POSIX_SPAWN_SETPGROUP, -5, EINVAL, 0, -1, "", "");
    if (opens) { printf("FAIL negative-group-refused-before-an-open: %d opens\n", opens); ++fails; }
    reset(); check_attr("negative-group-not-asked-for", 0, "/child", 0, -5, 0, 1, -1, "", "");
    reset(); path_action(FDOP_OPEN, 1, "f");
    check_attr("new-session-refused-before-an-open", 0, "/child", POSIX_SPAWN_SETSID | POSIX_SPAWN_SETPGROUP, 0, ENOSYS, 0, -1, "", "");
    if (opens) { printf("FAIL new-session-refused-before-an-open: %d opens\n", opens); ++fails; }
    const unsigned long long none = 0, some = 0x8001;
    reset(); check_root("neither-root-nor-caps", 0, "/child", 0, UNASKED, NULL, 0, 1, -1);
    reset(); check_root("no-root", 0, "/child", 0, NO_ROOT, NULL, 0, 1, -1);
    reset(); check_root("no-root-and-no-caps", 0, "/child", 0, NO_ROOT, &none, 0, 1, -1);
    reset(); check_root("some-caps", 0, "/child", 0, UNASKED, &some, 0, 1, -1);
    reset(); check_root("a-directory-as-root", 0, "/child", 0, 9, NULL, 0, 1, -1);
    reset(); handles[0] = DIRECTORY; check_root("number-0-is-a-root-too", 0, "/child", 0, 0, NULL, 0, 1, -1);
    reset(); check_root("root-and-group", 0, "/child", POSIX_SPAWN_SETPGROUP, 9, &some, 0, 1, LIVE_GROUP);
    reset(); check_root("no-root-and-group", 0, "/child", POSIX_SPAWN_SETPGROUP, NO_ROOT, NULL, 0, 1, 0);
    reset(); check_root("a-program-with-a-slash-is-not-searched", 1, "/child", 0, NO_ROOT, &none, 0, 1, -1);
    reset(); handles[70] = DIRECTORY; check_root("a-high-number-is-a-root-too", 0, "/child", 0, 70, NULL, 0, 1, -1);
    reset(); check_root("a-root-and-a-group-with-nobody-in-it", 0, "/child", POSIX_SPAWN_SETPGROUP, 9, &none, EPERM, 1, 501);
    reset(); search_path = "/bin"; strcpy(found, "/bin/prog");
    check_root("root-of-a-searched-program", 1, "prog", 0, 9, NULL, 0, 1, -1);
    reset(); path_action(FDOP_OPEN, 1, "f");
    check_root("an-open-beside-no-root", 0, "/child", 0, NO_ROOT, NULL, 0, 1, -1);
    reset(); add(FDOP_DUP2, 3, 8); for (int n = 4; n < 9; n++) add(FDOP_DUP2, n, 8); add(FDOP_DUP2, 9, 8);
    check_root("the-callers-number-not-the-childs", 0, "/child", 0, 9, NULL, 0, 1, -1);
    reset(); path_action(FDOP_OPEN, 1, "f"); path_action(FDOP_CHDIR, -1, "/a");
    check_root("a-directory-beside-a-root", 0, "/child", 0, 9, NULL, EINVAL, 0, -1);
    reset(); path_action(FDOP_CHDIR, -1, "/a"); path_action(FDOP_OPEN, 1, "f");
    check_root("a-directory-beside-no-root", 0, "/child", 0, NO_ROOT, NULL, EINVAL, 0, -1);
    /* 3 is the first free number, the one the open's temporary would get. */
    reset(); path_action(FDOP_OPEN, 1, "f");
    check_root("a-root-that-is-not-there", 0, "/child", 0, 3, NULL, EBADF, 0, -1);
    reset(); query_error = 1; check_root("a-kernel-without-the-query", 0, "/child", 0, 9, NULL, ENOSYS, 0, -1);
    reset(); check_root("a-root-that-is-no-directory", 0, "/child", 0, 8, NULL, ENOTDIR, 1, -1);
    {
        posix_spawnattr_t attr = { 0 };
        int r = posix_spawnattr_setroot_np(&attr, -2);
        int ok = r == EBADF && !attr.__more && !attr.__root;
        printf("%s no-number-of-a-root: result=%d\n", ok ? "PASS" : "FAIL", r); fails += !ok;
    }
    reset(); confine = 1; check_root("a-confined-root", 0, "/child", 0, 9, NULL, 0, 1, -1);
    reset(); confine = 1; check_root("a-confined-root-and-no-caps", 0, "/child", 0, 9, &none, 0, 1, -1);
    reset(); confine = 1; handles[0] = DIRECTORY; check_root("number-0-is-a-confined-root-too", 0, "/child", 0, 0, NULL, 0, 1, -1);
    reset(); confine = 1; check_root("a-confined-root-and-group", 0, "/child", POSIX_SPAWN_SETPGROUP, 9, &some, 0, 1, LIVE_GROUP);
    reset(); confine = 1; path_action(FDOP_OPEN, 1, "f"); path_action(FDOP_CHDIR, -1, "/a");
    check_root("a-directory-beside-a-confined-root", 0, "/child", 0, 9, NULL, EINVAL, 0, -1);
    reset(); confine = 1; path_action(FDOP_OPEN, 1, "f");
    check_root("a-confined-root-that-is-not-there", 0, "/child", 0, 3, NULL, EBADF, 0, -1);
    reset(); confine = 1; check_root("a-confined-root-that-is-no-directory", 0, "/child", 0, 8, NULL, ENOTDIR, 1, -1);
    /* Of the two setters the last one counts, and one that refuses leaves what was asked. */
    for (int last = 0; last < 5; last++) {
        static const struct { const char *name; int then, confined, r, root, want; } two[] = {
            { "confined-and-then-not", 9, 0, 0, 9, 0 }, { "confined-and-then-none", NO_ROOT, 0, 0, NO_ROOT, 0 },
            { "confined-and-then-another", 11, 1, 0, 11, 1 }, { "confined-and-then-none-of-it", NO_ROOT, 1, EINVAL, 9, 1 },
            { "confined-and-then-no-number", -2, 0, EBADF, 9, 1 } };
        reset(); handles[11] = DIRECTORY;
        posix_spawn_file_actions_t fa = { .__actions = head };
        posix_spawnattr_t attr = { 0 };
        int first = posix_spawnattr_setconfinedroot_np(&attr, 9);
        int r = (two[last].confined ? posix_spawnattr_setconfinedroot_np : posix_spawnattr_setroot_np)(&attr, two[last].then);
        pid_t pid = -123;
        char *argv[] = { "child", NULL }, *envp[] = { NULL };
        int s = pouch_spawn_under_test(&pid, "/child", &fa, &attr, argv, envp);
        int ok = !first && r == two[last].r && !s && calls == 1 && got_root == two[last].root && got_confined == two[last].want;
        printf("%s %s: result=%d root=%d confined=%d\n", ok ? "PASS" : "FAIL", two[last].name, r, got_root, got_confined); fails += !ok;
    }
    {
        posix_spawnattr_t attr = { 0 };
        int r = posix_spawnattr_setconfinedroot_np(&attr, -1);
        int ok = r == EINVAL && !attr.__more && !attr.__root;
        printf("%s no-root-is-no-confined-root: result=%d\n", ok ? "PASS" : "FAIL", r); fails += !ok;
    }
    reset(); check_account("an-account", 0, "/child", 0, 10, ACCOUNT_BORN, UNASKED, 0, 1);
    /* An account is no stream: the child gets another one at 0, or there is a hole. */
    reset(); handles[0] = ACCOUNT; add(FDOP_DUP2, 0, 1);
    check_account("number-0-is-an-account-too", 0, "/child", 0, 0, ACCOUNT_BORN, UNASKED, 0, 1);
    reset(); handles[0] = ACCOUNT; check_account("an-account-is-no-stream", 0, "/child", 0, 0, ACCOUNT_BORN, UNASKED, EINVAL, 0);
    reset(); add(FDOP_DUP2, 3, 8); for (int n = 4; n < 11; n++) add(FDOP_DUP2, n, 8);
    check_account("the-callers-account-not-the-childs-stream", 0, "/child", 0, 10, ACCOUNT_BORN, UNASKED, 0, 1);
    reset(); check_account("an-account-and-no-root", 0, "/child", 0, 10, ACCOUNT_BORN, NO_ROOT, 0, 1);
    reset(); check_account("an-account-a-root-and-a-group", 0, "/child", POSIX_SPAWN_SETPGROUP, 10, ACCOUNT_BORN, 9, 0, 1);
    reset(); check_account("an-account-and-a-group", 0, "/child", POSIX_SPAWN_SETPGROUP, 10, ACCOUNT_BORN, UNASKED, 0, 1);
    reset(); path_action(FDOP_CHDIR, -1, "/a"); check_account("a-directory-beside-an-account", 0, "/child", 0, 10, ACCOUNT_BORN, UNASKED, 0, 1);
    if (strcmp(got_cwd, "/a")) { printf("FAIL a-directory-beside-an-account: cwd '%s'\n", got_cwd); ++fails; }
    reset(); search_path = "/bin"; strcpy(found, "/bin/prog");
    check_account("account-of-a-searched-program", 1, "prog", 0, 10, ACCOUNT_BORN, UNASKED, 0, 1);
    /* 3 is the first free number, as above. */
    reset(); path_action(FDOP_OPEN, 1, "f");
    check_account("an-account-that-is-not-there", 0, "/child", 0, 3, ACCOUNT_BORN, UNASKED, EBADF, 0);
    reset(); check_account("a-number-that-holds-no-account", 0, "/child", 0, 9, ACCOUNT_BORN, UNASKED, EBADF, 1);
    reset(); check_account("another-account-than-meant", 0, "/child", 0, 10, ACCOUNT_BORN + 1, UNASKED, ESTALE, 1);
    {
        posix_spawnattr_t attr = { 0 };
        int below = posix_spawnattr_setaccount_np(&attr, -1, ACCOUNT_BORN), unborn = posix_spawnattr_setaccount_np(&attr, 10, 0);
        int ok = below == EBADF && unborn == EINVAL && !attr.__more && !attr.__account && !attr.__incarnation;
        printf("%s no-number-and-no-incarnation: results=%d %d\n", ok ? "PASS" : "FAIL", below, unborn); fails += !ok;
    }
    if (points) { printf("FAIL no-cancellation-point: %d\n", points); ++fails; }
    reset(); printf("failures=%d\n", fails); return !!fails;
}

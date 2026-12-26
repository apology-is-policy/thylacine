#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef AT_REMOVEDIR
#define AT_REMOVEDIR 0x0080
#endif
#define hidden
#include "fs-under-test.h"
#define NCALL 4
static long nums[NCALL], args[NCALL][6];
static int calls, failures, checks;
static long ret;
static char over[POUCH_PATH_MAX + 2], most[POUCH_PATH_MAX + 1];
static long sys(long n, long a, long b, long c, long d, long e, long f) {
 int i = calls++;
 if (i < NCALL) { nums[i] = n; args[i][0] = a; args[i][1] = b; args[i][2] = c; args[i][3] = d; args[i][4] = e; args[i][5] = f; }
 return ret;
}
#define __scc(X) ((long)(X))
#define NARGS_X(a,b,c,d,e,f,g,h,n,...) n
#define NARGS(...) NARGS_X(__VA_ARGS__,7,6,5,4,3,2,1,0,)
#define CAT_X(a,b) a##b
#define CAT(a,b) CAT_X(a,b)
#define __syscall(...) CAT(sc,NARGS(__VA_ARGS__))(__VA_ARGS__)
#define sc4(n,a,b,c,d) sys(n,__scc(a),__scc(b),__scc(c),__scc(d),0,0)
#define sc5(n,a,b,c,d,e) sys(n,__scc(a),__scc(b),__scc(c),__scc(d),__scc(e),0)
#define sc6(n,a,b,c,d,e,f) sys(n,__scc(a),__scc(b),__scc(c),__scc(d),__scc(e),__scc(f))
/* The series' own decoder (src/internal/syscall_ret.c): a -1 reads EIO, as on the device. */
#include "syscall-ret-under-test.c"
/* What a real start descriptor is. */
static int fst_calls, fst_errno;
static unsigned fst_mode;
static int mock_fstat(int fd, struct stat *st) {
 fst_calls++;
 if (fst_errno) { errno = fst_errno; return -1; }
 memset(st, 0, sizeof *st); st->st_mode = (mode_t)(fd == 3 ? fst_mode : 0); return 0;
}
#define __fstat mock_fstat
#define unlinkat tested_unlinkat
#define mkdirat tested_mkdirat
#define renameat tested_renameat
#include "fs-under-test.c"
#include "unlinkat-under-test.c"
#include "mkdirat-under-test.c"
#include "renameat-under-test.c"
/* The one call that was made: its number, and a whole path as its first name. */
static int one(long n, const char *path) {
 return calls == 1 && nums[0] == n && args[0][0] == POUCH_NAME_IS_PATH && args[0][1] == (long)path && args[0][2] == (long)strlen(path);
}
static int refused(int r, int e) { return r == -1 && errno == e && calls == 0; }
#define CASE(name, expr) do { ++checks; int ok = (expr); printf("%s %s\n", ok ? "PASS" : "FAIL", name); failures += !ok; } while (0)
#define RESET(r) do { ret = (r); calls = 0; fst_calls = fst_errno = 0; fst_mode = S_IFDIR; memset(args, 0, sizeof args); errno = EDOM; } while (0)
int main(void) {
 static const char p[] = "a/b/", q[] = "/x/../y";
 memset(over, 'n', sizeof over - 1); memset(most, 'n', sizeof most - 1);
 RESET(0); CASE("unlink", tested_unlinkat(AT_FDCWD, p, 0) == 0 && errno == EDOM && one(SYS_thyla_unlink, p) && args[0][3] == 0);
 RESET(0); CASE("rmdir", tested_unlinkat(AT_FDCWD, p, AT_REMOVEDIR) == 0 && one(SYS_thyla_unlink, p) && args[0][3] == (long)POUCH_REMOVEDIR);
 RESET(0); CASE("mkdir", tested_mkdirat(AT_FDCWD, p, 01750) == 0 && one(SYS_thyla_walk_create, p) && args[0][3] == 0 && args[0][4] == (long)(POUCH_DMDIR | 0750));
 RESET(0); CASE("rename", tested_renameat(AT_FDCWD, p, AT_FDCWD, q) == 0 && one(SYS_thyla_rename, p) && args[0][3] == POUCH_NAME_IS_PATH && args[0][4] == (long)q && args[0][5] == (long)strlen(q));
 /* The kernel's answer is the answer; nothing is asked again. */
 RESET(-EISDIR); CASE("unlink-errno", tested_unlinkat(AT_FDCWD, p, 0) == -1 && errno == EISDIR && calls == 1);
 RESET(-EEXIST); CASE("mkdir-errno", tested_mkdirat(AT_FDCWD, p, 0755) == -1 && errno == EEXIST && calls == 1);
 RESET(-EXDEV); CASE("rename-errno", tested_renameat(AT_FDCWD, p, AT_FDCWD, q) == -1 && errno == EXDEV && calls == 1);
 /* rmdir's too: POSIX has two names for a directory that is not empty, and the kernel says Linux's. */
 RESET(-ENOTEMPTY); CASE("rmdir-not-empty", tested_unlinkat(AT_FDCWD, p, AT_REMOVEDIR) == -1 && errno == ENOTEMPTY);
 RESET(-EEXIST); CASE("rmdir-eexist", tested_unlinkat(AT_FDCWD, p, AT_REMOVEDIR) == -1 && errno == EEXIST);
 RESET(-ENOTDIR); CASE("rmdir-errno", tested_unlinkat(AT_FDCWD, p, AT_REMOVEDIR) == -1 && errno == ENOTDIR);
 RESET(-EEXIST); CASE("unlink-eexist", tested_unlinkat(AT_FDCWD, p, 0) == -1 && errno == EEXIST);
 /* Refused before the kernel is asked. */
 RESET(0); CASE("unlink-flag", refused(tested_unlinkat(AT_FDCWD, p, AT_REMOVEDIR | 1), EINVAL));
 RESET(0); CASE("unlink-dirfd", refused(tested_unlinkat(3, p, 0), ENOTSUP));
 RESET(0); CASE("mkdir-dirfd", refused(tested_mkdirat(3, p, 0755), ENOTSUP));
 RESET(0); CASE("rename-dirfd", refused(tested_renameat(AT_FDCWD, q, 3, p), ENOTSUP) && refused(tested_renameat(3, p, AT_FDCWD, q), ENOTSUP));
 RESET(0); fst_errno = EBADF; CASE("unlink-dirfd-closed", refused(tested_unlinkat(3, p, 0), EBADF));
 RESET(0); fst_mode = S_IFREG; CASE("mkdir-dirfd-file", refused(tested_mkdirat(3, p, 0755), ENOTDIR));
 RESET(0); CASE("rename-dirfd-absolute", tested_renameat(-9, q, -9, q) == 0 && calls == 1 && args[0][1] == (long)q && args[0][4] == (long)q && fst_calls == 0);
 RESET(0); CASE("unlink-null", refused(tested_unlinkat(AT_FDCWD, NULL, 0), EFAULT));
 RESET(0); CASE("unlink-empty", refused(tested_unlinkat(AT_FDCWD, "", 0), ENOENT));
 RESET(0); CASE("rename-empty", refused(tested_renameat(AT_FDCWD, p, AT_FDCWD, ""), ENOENT));
 RESET(0); CASE("mkdir-too-long", refused(tested_mkdirat(AT_FDCWD, over, 0755), ENAMETOOLONG));
 RESET(0); CASE("mkdir-longest", tested_mkdirat(AT_FDCWD, most, 0755) == 0 && args[0][2] == (long)POUCH_PATH_MAX);
 printf("tests=%d failures=%d\n", checks, failures); return !!failures;
}

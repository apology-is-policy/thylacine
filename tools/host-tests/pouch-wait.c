/* Pouch's waits for a child, and the calls that asked for a Linux number no kernel here answers
 * (pclose, tmpnam, tempnam), over a kernel of the test's own. test-pouch-wait.py cuts the files. */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* musl's values; the host's differ. */
#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 8
#define TCSBRK 0x5409
#define hidden
#define pid_t int
#define rusage t_rusage
struct rusage { long ru[18]; };
struct stream { int pipe_pid; };

/* ---- the kernel ---- */
#define NOBODY 0x5a5a5a5a
static struct { int cp; long n, pid, flags; } last;
static int calls, cp_calls, looks, closed, order_ok;
static long answers[4];
static int word;
static long wait_pid(int cp, long n, long pid, long flags, int *status) {
 last.cp = cp; last.n = n; last.pid = pid; last.flags = flags;
 long r = answers[calls < 3 ? calls : 3];
 calls++; cp_calls += cp;
 if (r > 0) *status = word;
 return r;
}
#define __syscall(n, pid, flags, st) wait_pid(0, n, pid, (long)(flags), st)
#define __syscall_cp(n, pid, flags, st) wait_pid(1, n, pid, (long)(flags), st)
static void t_testcancel(void) { looks++; }
static long drained;
static int t_ioctl(int fd, int request, int arg) { drained = fd * 1000000L + request * 10L + arg; order_ok = looks == 1; return 0; }
static int t_fclose(struct stream *f) { closed++; order_ok = !calls; f->pipe_pid = -7; return 0; }

/* ---- names ---- */
static int tries, taken, gone_with;
static char *randname(char *s) { memcpy(s, "aaaaaa", 6); s[5] = (char)('a' + tries++ % 26); return s; }
static ssize_t t_readlink(const char *path, char *buf, size_t n) {
 if (strlen(path) < 6 || n != 1) abort();
 (void)buf;
 if (tries <= taken) { if (tries & 1) return 1; errno = EINVAL; return -1; }   /* a link; a file */
 errno = gone_with;
 return -1;
}

#define pthread_testcancel t_testcancel
#define ioctl t_ioctl
#define fclose t_fclose
#define readlink t_readlink
#define __randname randname
#define waitpid t_waitpid
#define wait t_wait
#define wait4 t_wait4
#define wait3 t_wait3
#define pclose t_pclose
#define tcdrain t_tcdrain
#define tmpnam t_tmpnam
#define tempnam t_tempnam
#undef L_tmpnam
#define L_tmpnam 20
#undef P_tmpdir
#define P_tmpdir "/tmp"
#include "process-under-test.c"
#include "waitpid-under-test.c"
#include "wait-under-test.c"
#include "wait4-under-test.c"
#include "wait3-under-test.c"
#include "tcdrain-under-test.c"
#undef FILE
#define FILE struct stream
#include "pclose-under-test.c"
#undef FILE
#include "tmpnam-under-test.c"
#include "tempnam-under-test.c"

static int failures;
#define CASE(name, expr) do { int good = (expr); printf("%s %s\n", good ? "PASS" : "FAIL", name); failures += !good; } while (0)
static void fresh(long a, long b) {
 memset(&last, 0, sizeof last); calls = cp_calls = looks = closed = order_ok = tries = taken = 0;
 answers[0] = a; answers[1] = b; answers[2] = answers[3] = b; word = 0x0300; errno = 0; gone_with = ENOENT;
}

int main(void) {
 int st = NOBODY;
 fresh(41, 0);
 CASE("a-child-that-ended", waitpid(41, &st, 0) == 41 && st == 0x0300 && last.n == KERNEL_SYS_WAIT_PID && last.pid == 41 && last.flags == KERNEL_WAIT_PACKED);
 fresh(41, 0);
 CASE("options", waitpid(-1, 0, WNOHANG | WUNTRACED | WCONTINUED) == 41 && last.pid == -1
  && last.flags == (KERNEL_WAIT_PACKED | KERNEL_WAIT_WNOHANG | KERNEL_WAIT_UNTRACED | KERNEL_WAIT_CONTINUED));
 fresh(0, 0); st = NOBODY;
 CASE("nobody-yet", waitpid(-1, &st, WNOHANG) == 0 && st == NOBODY && !errno);
 fresh(-1, 0); st = NOBODY;
 CASE("no-child", waitpid(-1, &st, 0) == -1 && errno == ECHILD && st == NOBODY && calls == 1);
 fresh(-EINTR, 41);
 CASE("interrupted", waitpid(-1, &st, 0) == -1 && errno == EINTR && calls == 1);
 fresh(-ECANCELED, 41);
 CASE("told-of-a-cancellation", waitpid(-1, &st, 0) == -1 && errno == ECANCELED && calls == 1);

 fresh(41, 0); st = 0;
 int ok = waitpid(41, &st, 0) == 41 && cp_calls == 1;
 fresh(42, 0);
 CASE("cancellation-points", ok && wait(&st) == 42 && st == 0x0300 && last.pid == -1 && cp_calls == 1);
 struct rusage ru; memset(&ru, 0x55, sizeof ru);
 fresh(43, 0);
 ok = wait4(43, &st, 0, &ru) == 43 && !cp_calls && !ru.ru[0] && !ru.ru[17];
 fresh(44, 0);
 CASE("none-as-musl-has-it", ok && wait3(&st, 0, 0) == 44 && last.pid == -1 && !cp_calls && calls == 1);

 struct stream f = { 45 };
 fresh(45, 0);
 CASE("pclose-has-the-status", pclose(&f) == 0x0300 && closed == 1 && order_ok && last.pid == 45 && last.n == KERNEL_SYS_WAIT_PID && !cp_calls);
 f.pipe_pid = 46; fresh(-EINTR, 46);
 CASE("pclose-waits-on-behind-a-signal", pclose(&f) == 0x0300 && calls == 2 && closed == 1 && !cp_calls);
 f.pipe_pid = 47; fresh(-1, 47);
 CASE("pclose-without-a-child", pclose(&f) == -1 && errno == ECHILD && calls == 1);

 fresh(0, 0);
 CASE("tcdrain-looks-once", tcdrain(5) == 0 && looks == 1 && order_ok && drained == 5 * 1000000L + TCSBRK * 10L + 1);

 char buf[L_tmpnam], *n;
 fresh(0, 0); n = tmpnam(buf);
 ok = n == buf && !strcmp(buf, "/tmp/tmpnam_aaaaaa") && tries == 1;
 fresh(0, 0); taken = 4; n = tmpnam(0);
 CASE("tmpnam", ok && n && n != buf && !strcmp(n, "/tmp/tmpnam_aaaaae") && tries == 5);
 fresh(0, 0); gone_with = EACCES;
 CASE("tmpnam-cannot-look", !tmpnam(buf) && tries == 100);
 fresh(0, 0); taken = 2; n = tempnam("/here", "x");
 ok = n && !strcmp(n, "/here/x_aaaaac") && tries == 3; free(n);
 fresh(0, 0); n = tempnam(0, 0);
 ok = ok && n && !strcmp(n, "/tmp/temp_aaaaaa"); free(n);
 fresh(0, 0); gone_with = ENOSYS;
 CASE("tempnam", ok && !tempnam("/here", "x") && tries == 100);
 printf("%d cases red\n", failures);
 return failures ? 1 : 0;
}

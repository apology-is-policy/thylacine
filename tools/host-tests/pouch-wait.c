/* Pouch's waits for a child, and the calls that asked for a Linux number no kernel here answers
 * (pclose, tmpnam, tempnam, times, sbrk, a signal behind an aio request), over a kernel of the
 * test's own. test-pouch-wait.py cuts the files. */
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/times.h>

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
/* What was done, a letter each: S spawn, W a wait that is a cancellation point, w one that is
 * none, K the end of the child. */
static char trace[16];
static void did(char c) { size_t n = strlen(trace); if (n < sizeof trace - 1) trace[n] = c; }
/* An answer: the caller is cancelled in the wait. Its handlers run, and it is gone. */
#define CANCELLED (-9999)
static struct { void (*f)(void *); void *x; } handlers[4];
static int nhandlers;
static jmp_buf gone;
static void __attribute__((unused)) nothing(void *x) { (void)x; }
static long answers[4];
static int word;
static long wait_pid(int cp, long n, long pid, long flags, int *status) {
 last.cp = cp; last.n = n; last.pid = pid; last.flags = flags;
 long r = answers[calls < 3 ? calls : 3];
 did(cp ? 'W' : 'w');
 calls++; cp_calls += cp;
 if (r == CANCELLED && cp) {
  while (nhandlers) { nhandlers--; handlers[nhandlers].f(handlers[nhandlers].x); }
  longjmp(gone, 1);
 }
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

/* ---- a shell */
static int shell_answer, set_in_child, mask_in_wait;
static long killed_pid; static int killed_with;
static struct sigaction disp[2], given[2];
static struct sigaction *disp_of(int sig) { return &disp[sig == SIGQUIT]; }
static void on_int(int sig) { (void)sig; }
static int t_sigaction(int sig, const struct sigaction *n, struct sigaction *o) {
 if (sig != SIGINT && sig != SIGQUIT) abort();
 if (o) *o = *disp_of(sig);
 if (n) *disp_of(sig) = *n;
 return 0;
}
static int t_kill(int pid, int sig) { did('K'); killed_pid = pid; killed_with = sig; return 0; }
static int t_sigprocmask(int how, const sigset_t *set, sigset_t *old) {
 static sigset_t now;
 if (old) *old = now;
 now = how == SIG_BLOCK || how == SIG_SETMASK ? *set : now;
 mask_in_wait = sigismember(&now, SIGCHLD);
 return 0;
}
static int t_posix_spawn(int *pid, const char *path, const void *fa, const posix_spawnattr_t *at, char *const av[], char *const ev[]) {
 sigset_t s; posix_spawnattr_getsigdefault(at, &s);
 set_in_child = sigismember(&s, SIGINT) + 2 * sigismember(&s, SIGQUIT);
 did('S');
 order_ok = !fa && ev && !strcmp(path, "/bin/sh") && !strcmp(av[2], "true") && !av[3]
  && disp[0].sa_handler == SIG_IGN && disp[1].sa_handler == SIG_IGN && mask_in_wait;
 if (!shell_answer) *pid = 51;
 return shell_answer;
}
static char *no_environment[1], **t_environ = no_environment;
#define __environ t_environ
#undef pthread_cleanup_push
#undef pthread_cleanup_pop
#define pthread_cleanup_push(g, y) do { handlers[nhandlers].f = (g); handlers[nhandlers++].x = (y)
#define pthread_cleanup_pop(run) nhandlers--; if (run) handlers[nhandlers].f(handlers[nhandlers].x); } while (0)

/* ---- what nothing here answers */
#define SYS_times 0xffff
#define SYS_brk 0xffff
static long t_syscall_ret(long r) { if (r < 0) { errno = (int)-r; return -1; } return r; }

/* ---- aio */
struct t_aiocb { int aio_lio_opcode; struct sigevent aio_sigevent; int __ret, __err; };
static int queues, refuse_with;
static int queued(struct t_aiocb *cb, int op) { (void)cb; (void)op; queues++; return 0; }
static int one_of_a_list(struct t_aiocb *cb) { (void)cb; queues++; if (refuse_with) { errno = refuse_with; return -1; } return 0; }

#define pthread_testcancel t_testcancel
#define sigaction(sig, n, o) t_sigaction(sig, n, o)
#define sigprocmask t_sigprocmask
#define posix_spawn t_posix_spawn
#define kill t_kill
#define system t_system
#define times t_times
#define sbrk t_sbrk
#define __syscall_ret t_syscall_ret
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
#include "system-under-test.c"
#undef sigaction
#undef __syscall
#define __syscall(n, x) ((void)(x), (long)-ENOSYS)
#include "times-under-test.c"
#include "sbrk-under-test.c"
#define aiocb t_aiocb
#define aio_read one_of_a_list
#define aio_write one_of_a_list
#define lio_listio t_lio_listio
#undef SIGEV_SIGNAL
#undef SIGEV_NONE
#undef SIGEV_THREAD
#undef LIO_READ
#undef LIO_WRITE
#undef LIO_WAIT
#undef LIO_NOWAIT
#define SIGEV_SIGNAL MUSL_SIGEV_SIGNAL
#define SIGEV_NONE MUSL_SIGEV_NONE
#define SIGEV_THREAD MUSL_SIGEV_THREAD
#define LIO_READ MUSL_LIO_READ
#define LIO_WRITE MUSL_LIO_WRITE
#define LIO_WAIT MUSL_LIO_WAIT
#define LIO_NOWAIT MUSL_LIO_NOWAIT
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
#include "aio-under-test.c"
#include "lio-under-test.c"
#pragma clang diagnostic pop

static int failures;
#define CASE(name, expr) do { int good = (expr); printf("%s %s\n", good ? "PASS" : "FAIL", name); failures += !good; } while (0)
static void fresh(long a, long b) {
 memset(&last, 0, sizeof last); calls = cp_calls = looks = closed = order_ok = tries = taken = 0;
 memset(trace, 0, sizeof trace); nhandlers = shell_answer = set_in_child = killed_with = queues = refuse_with = 0; killed_pid = 0;
 memset(disp, 0, sizeof disp); disp[0].sa_handler = on_int; disp[1].sa_handler = SIG_DFL; memcpy(given, disp, sizeof disp);
 answers[0] = a; answers[1] = b; answers[2] = answers[3] = b; word = 0x0300; errno = 0; gone_with = ENOENT;
}

/* 1 when system() came back, with its answer in `r`; 0 when the thread ended in it. */
static int shell(int *r) {
 if (setjmp(gone)) return 0;
 *r = t_system("true");
 return 1;
}
static int as_it_was(void) { return disp[0].sa_handler == given[0].sa_handler && disp[1].sa_handler == given[1].sa_handler && !nhandlers; }
static int ended_and_reaped(void) { return killed_pid == 51 && killed_with == SIGKILL && last.pid == 51 && !last.cp && as_it_was(); }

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
 int r = 0;
 fresh(51, 0);
 CASE("system-waits", shell(&r) && r == 0x0300 && !strcmp(trace, "SW") && order_ok && looks == 1 && set_in_child == 3 && as_it_was());
 fresh(-EINTR, 51);
 CASE("system-interrupted", shell(&r) && r == 0x0300 && !strcmp(trace, "SWW") && as_it_was());
 fresh(CANCELLED, 51);
 CASE("system-cancelled", !shell(&r) && !strcmp(trace, "SWKw") && ended_and_reaped());
 fresh(CANCELLED, -EINTR); answers[2] = 51;
 CASE("system-cancelled-and-interrupted", !shell(&r) && !strcmp(trace, "SWKww") && ended_and_reaped());
 fresh(-ECANCELED, 51);
 CASE("system-told-of-a-cancellation", shell(&r) && r == -1 && errno == ECANCELED && !strcmp(trace, "SWKw") && ended_and_reaped());
 fresh(-1, 0);
 CASE("system-shell-reaped-by-another", shell(&r) && r == -1 && errno == ECHILD && !strcmp(trace, "SW") && as_it_was());
 fresh(0, 0); shell_answer = ENOENT;
 CASE("system-without-a-shell", shell(&r) && r == -1 && errno == ENOENT && !strcmp(trace, "S") && as_it_was());

 struct tms tms;
 fresh(0, 0); ok = times(&tms) == (clock_t)-1 && errno == ENOSYS; errno = 0;
 ok = ok && sbrk(0) == (void *)-1 && errno == ENOSYS; errno = 0;
 CASE("times-and-sbrk-refuse", ok && sbrk(8) == (void *)-1 && errno == ENOMEM);

 struct t_aiocb cb; memset(&cb, 0, sizeof cb);
 fresh(0, 0);
 CASE("aio-cleared-event", submit(&cb, 0) == 0 && queues == 1 && cb.aio_sigevent.sigev_notify == SIGEV_SIGNAL);
 cb.aio_sigevent.sigev_notify = SIGEV_THREAD; cb.aio_sigevent.sigev_signo = SIGUSR1;
 ok = submit(&cb, 0) == 0 && queues == 2;
 cb.aio_sigevent.sigev_notify = SIGEV_NONE;
 CASE("aio-other-events", ok && submit(&cb, 0) == 0 && queues == 3);
 cb.aio_sigevent.sigev_notify = SIGEV_SIGNAL; fresh(0, 0);
 CASE("aio-signal-refused", submit(&cb, 0) == -1 && errno == ENOSYS && cb.__err == ENOSYS && cb.__ret == -1 && !queues);

 struct t_aiocb *const list[2] = { &cb, 0 };
 struct sigevent ev; memset(&ev, 0, sizeof ev); cb.aio_lio_opcode = LIO_WRITE;
 fresh(0, 0); ok = lio_listio(LIO_NOWAIT, list, 2, &ev) == 0 && lio_listio(LIO_NOWAIT, list, 2, 0) == 0 && queues == 2;
 ev.sigev_signo = SIGUSR1;
 CASE("lio-cleared-event", ok && lio_listio(LIO_WAIT, list, 2, &ev) == 0 && queues == 3);
 fresh(0, 0); ok = lio_listio(LIO_NOWAIT, list, 2, &ev) == -1 && errno == ENOSYS && !queues;
 refuse_with = ENOSYS; ok = ok && lio_listio(LIO_WAIT, list, 2, 0) == -1 && errno == ENOSYS;
 refuse_with = EBADF;
 CASE("lio-signal-refused", ok && lio_listio(LIO_WAIT, list, 2, 0) == -1 && errno == EAGAIN);
 printf("%d cases red\n", failures);
 return failures ? 1 : 0;
}

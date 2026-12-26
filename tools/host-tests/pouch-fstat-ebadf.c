/* Pouch fstat(), ioctl() and isatty() over a mocked kernel SYS_fstat: a dead
 * descriptor answers EBADF, a live one a request does not fit answers ENOTTY,
 * and the kernel's other errnos cross fstat() unchanged. ioctl()'s descriptor
 * requests (FIOCLEX, FIONCLEX, FIONBIO) run over a mocked fcntl() with state. */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>

/* The kernel speaks Linux errno values; the musl sources compare against the
 * host's. The ones these cases use must agree. */
_Static_assert(EPERM == 1 && EIO == 5 && EBADF == 9 && EACCES == 13 &&
               EFAULT == 14 && EINVAL == 22 && ENOTTY == 25,
               "host errno values differ from Linux's");

#define hidden __attribute__((__visibility__("hidden")))
#define weak_alias(old, new)
#include "linux-stat.h"
#include "linux-tty.h"
#include "sysnums.h"
#include "dispatch-under-test.h"
#include "_pouch_net.h"
#include "_pouch_pair.h"

/* The kernel's handle table: each listed fd answers `reply` to SYS_fstat and,
 * when that is 0, the record given; any other fd names nothing (-EBADF). */
struct kfd { int fd; long reply; unsigned mode; unsigned long qid; int fl, cloexec; };
#define HIGH 0x40000003   /* open nowhere; the library keeps no numbers of its own */
static struct kfd g_kfds[16];
static int g_nkfds, g_fstat_calls, g_other_calls;

#define SYS_thyla_fd_devclass 80
enum { FD_DEAD = 7, FD_FILE, FD_OLD, FD_MASTER, FD_SLAVE, FD_CONS, FD_EACCES, FD_EFAULT, FD_EIO, FD_PAIR, FD_ACCEPTED,
       FD_LISTENER, FD_FRESH /* a socket that is nothing yet */,
       FD_DGRAM /* one of 7 bytes waits */, FD_DGRAM_EMPTY, FD_STREAM /* 9 bytes wait */ };
/* The kernel's answers to the terminal calls, and the group last given. */
static struct { long acquire, get, set; int gave; } g_tty = { -EINVAL, -EINVAL, -EINVAL, -1 };
/* The one file the library may open: the console's window, or the ctl file of a pts. */
#define FD_CTL 9000
static const char *g_ctl_name, *g_ctl_says;
static char g_ctl_got[48];
static int g_ctl_open;
/* Calls of the public read, write and close, which are cancellation points and ioctl is none. */
static int g_points;
static int cancellable(void) {
    int was;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &was);
    pthread_setcancelstate(was, 0);
    return was == PTHREAD_CANCEL_ENABLE;
}
static long harness_sys(long n, long a, long b, long c) {
    if (n == SYS_close || n == SYS_read || n == SYS_write) {
        if (a != FD_CTL || !g_ctl_open) return -EBADF;
        if (n == SYS_close) return g_ctl_open = 0;
        if (n == SYS_write) {
            snprintf(g_ctl_got, sizeof g_ctl_got, "%.*s", (int)c, (const char *)b);
            return c;
        }
        assert(strlen(g_ctl_says) < (size_t)c);
        memcpy((void *)b, g_ctl_says, strlen(g_ctl_says));
        return (long)strlen(g_ctl_says);
    }
    if (n == SYS_tty_acquire || n == SYS_tty_get_fg || n == SYS_tty_set_fg) {
        if (n == SYS_tty_set_fg) g_tty.gave = (int)b;
        return n == SYS_tty_acquire ? g_tty.acquire : n == SYS_tty_get_fg ? g_tty.get : g_tty.set;
    }
    if (n == SYS_thyla_fd_devclass) {
        return a == FD_LISTENER ? -EBADF : a == FD_PAIR || a == FD_FRESH ? 'y' : 's';
    }
    if (n == SYS_poll) {
        struct pollfd *k = (struct pollfd *)a;
        assert(b == 1 && c == 0);
        k->revents = k->fd == FD_FRESH ? POLLHUP : 0;
        return k->revents != 0;
    }
    if (n != SYS_fstat) { ++g_other_calls; return -EINVAL; }
    ++g_fstat_calls;
    for (int i = 0; i < g_nkfds; i++) {
        if (g_kfds[i].fd != a) continue;
        if (g_kfds[i].reply == 0) {
            unsigned char *t = (unsigned char *)b;
            unsigned long size = a == FD_FRESH ? 0 : 42;
            memset(t, 0, 88);
            memcpy(t + 0, &size, 8);
            memcpy(t + 8, &g_kfds[i].qid, 8);
            memcpy(t + 40, &g_kfds[i].mode, 4);
            unsigned largest = a == FD_FRESH ? POUCH_FRESH_QUEUE / 2 : POUCH_PAIR_STREAM_QUEUE / 2;
            memcpy(t + 56, &largest, 4);
        }
        return g_kfds[i].reply;
    }
    return -EBADF;
}
#define __syscall1(n, a) harness_sys((n), (long)(a), 0, 0)
#define __syscall2(n, a, b) harness_sys((n), (long)(a), (long)(b), 0)
#define __syscall3(n, a, b, c) harness_sys((n), (long)(a), (long)(b), (long)(c))
#define syscall_cp syscall
long __syscall_ret(unsigned long r);

static int mock_open(const char *path, int flags, ...) {
    (void)flags;
    if (!g_ctl_name || strcmp(path, g_ctl_name)) return -1;
    assert(!g_ctl_open);
    g_ctl_open = 1;
    return FD_CTL;
}
static ssize_t __attribute__((unused)) mock_read(int fd, void *buf, size_t n) {
    g_points++;
    return harness_sys(SYS_read, fd, (long)buf, (long)n);
}
static ssize_t __attribute__((unused)) mock_write(int fd, const void *buf, size_t n) {
    g_points++;
    return harness_sys(SYS_write, fd, (long)buf, (long)n);
}
static int __attribute__((unused)) mock_close(int fd) {
    g_points++;
    return (int)harness_sys(SYS_close, fd, 0, 0);
}
/* fcntl() as src/fcntl/fcntl.c answers it: a dead fd first, then the command. */
static struct kfd *live(int fd) {
    for (int i = 0; i < g_nkfds; i++) if (g_kfds[i].fd == fd) return &g_kfds[i];
    return 0;
}
static int mock_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    int arg = cmd == F_GETFL ? 0 : va_arg(ap, int);
    va_end(ap);
    struct kfd *k = live(fd);
    if (!k) { errno = EBADF; return -1; }
    switch (cmd) {
    case F_GETFL: return k->fl;
    case F_SETFD:
        if (arg & ~FD_CLOEXEC) break;
        k->cloexec = arg;
        return 0;
    case F_SETFL:
        if ((arg ^ k->fl) & O_APPEND) break;
        k->fl = (k->fl & ~O_NONBLOCK) | (arg & O_NONBLOCK);
        return 0;
    default: ++g_other_calls;
    }
    errno = EINVAL;
    return -1;
}
#define S_CHR 0020000u
#define S_REG 0100000u
#define S_SOCK 0140000u

/* What netd's conversations answer: the kind of a descriptor, and a datagram's length. */
int __pouch_sock_kind(int fd, struct pouch_conv *v) {
    if (fd == FD_DGRAM || fd == FD_DGRAM_EMPTY || fd == FD_STREAM) {
        *v = (struct pouch_conv){ .proto = fd == FD_STREAM ? POUCH_NET_TCP : POUCH_NET_UDP,
                                  .waiting = 9 };
        return 0;
    }
    if (live(fd) && (live(fd)->mode & 0170000u) == S_SOCK) return 1;
    errno = live(fd) ? ENOTSOCK : EBADF;
    return -1;
}
ssize_t __pouch_dgram_recv(int fd, const struct iovec *iov, int cnt, int flags,
                           struct pouch_dgram_info *info) {
    (void)iov;
    assert(cnt == 0 && !info && flags == (MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT));
    g_points += cancellable();
    if (fd == FD_DGRAM) return 7;
    assert(fd == FD_DGRAM_EMPTY);
    errno = EAGAIN;
    return -1;
}
#define __pthread_setcancelstate pthread_setcancelstate
#define fcntl mock_fcntl
#define open mock_open
#define read mock_read
#define write mock_write
#define close mock_close
#define __fstat tested_fstat
#define fstat tested_fstat
#define ioctl tested_ioctl
#define isatty tested_isatty
#include "syscall-ret-under-test.c"
#include "fstat-under-test.c"
#include "pair-under-test.c"
#include "ioctl-under-test.c"
#include "isatty-under-test.c"
#undef fcntl
#undef open
#undef read
#undef write
#undef close


static int failures, tests;

static void verdict(const char *name, int ok, int rc, int err) {
    ++tests;
    ok = ok && !g_points && !g_ctl_open && cancellable();
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, 0);
    failures += !ok;
    printf("%s %s rc=%d errno=%d fstat-calls=%d\n",
           ok ? "PASS" : "FAIL", name, rc, err, g_fstat_calls);
}

static void reset(void) {
    g_fstat_calls = g_other_calls = g_points = g_ctl_open = 0;
    g_ctl_got[0] = 0;
    errno = EDOM;
}

static void fstat_case(const char *name, int fd, int want_rc, int want_errno, int want_calls) {
    struct stat st;
    memset(&st, 0xa5, sizeof st);
    reset();
    int rc = tested_fstat(fd, &st);
    int err = errno;
    int ok = rc == want_rc && err == want_errno && g_fstat_calls == want_calls && !g_other_calls;
    if (ok && fd == FD_FILE)
        ok = st.st_size == 42 && (unsigned)st.st_mode == (S_REG | 0644) && st.st_ino == 0x1234;
    if (ok && fd == FD_LISTENER)
        ok = (unsigned)st.st_mode == (S_SOCK | 0666) && st.st_ino == 0x79;
    verdict(name, ok, rc, err);
}

static void ioctl_case(const char *name, int fd, int req, int want_rc, int want_errno,
                       int want_calls) {
    union { struct termios tio; struct winsize ws; int n; } arg;
    memset(&arg, 0, sizeof arg);
    reset();
    int rc = tested_ioctl(fd, req, &arg);
    int err = errno;
    int ok = rc == want_rc && err == want_errno && g_fstat_calls == want_calls &&
             !g_other_calls;
    if (ok && req == (int)TIOCGPTN && rc == 0) ok = arg.n == 3;
    if (ok && req == (int)FIONREAD && rc == 0) ok = arg.n == (fd == FD_DGRAM ? 7 : fd == FD_STREAM ? 9 : 0);
    verdict(name, ok, rc, err);
}

/* A terminal call on a slave the kernel answers with `acquire`, `get` and `set`. */
static void tty_case(const char *name, int req, long acquire, long get, long set, int want_errno) {
    int group = 501;
    reset();
    g_tty.acquire = acquire; g_tty.get = get; g_tty.set = set; g_tty.gave = -1;
    int rc = tested_ioctl(FD_SLAVE, req, &group);
    int err = errno;
    int ok = rc == (want_errno == EDOM ? 0 : -1) && err == want_errno && !g_other_calls;
    if (ok && req == (int)TIOCSPGRP) ok = g_tty.gave == 501;
    if (ok && req == (int)TIOCGPGRP) ok = group == (rc ? 501 : (int)get);
    verdict(name, ok, rc, err);
}

/* A terminal's window, whose file is there: what it says, and what it is told. */
static void window_case(const char *name, int fd, const char *file, const char *says) {
    struct winsize ws;
    g_ctl_name = file; g_ctl_says = says;
    memset(&ws, 0, sizeof ws);
    reset();
    int rc = tested_ioctl(fd, TIOCGWINSZ, &ws);
    int err = errno;
    verdict(name, rc == 0 && err == EDOM && ws.ws_col == 80 && ws.ws_row == 24, rc, err);
    g_ctl_name = 0;
}
static void set_window_case(const char *name) {
    struct winsize ws;
    g_ctl_name = "/dev/pts/3ctl"; g_ctl_says = "";
    memset(&ws, 0, sizeof ws);
    ws.ws_col = 132; ws.ws_row = 43;
    reset();
    int rc = tested_ioctl(FD_SLAVE, TIOCSWINSZ, &ws);
    int err = errno;
    verdict(name, rc == 0 && err == EDOM && !strcmp(g_ctl_got, "winsize 132 43"), rc, err);
    g_ctl_name = 0;
}

/* A NULL argument: the descriptor and the file are judged before the pointer. */
static void ioctl_null_case(const char *name, int fd, int req, int want_errno, int want_calls) {
    reset();
    int rc = tested_ioctl(fd, req, (void *)0);
    int err = errno;
    verdict(name, rc == -1 && err == want_errno && g_fstat_calls == want_calls &&
            !g_other_calls, rc, err);
}

/* An end of a socketpair(2): a plain descriptor the kernel stats as a socket. */
static void pair_case(const char *name, int req, int want_value) {
    int arg = -1;
    reset();
    int rc = tested_ioctl(FD_PAIR, req, &arg);
    int err = errno;
    int ok = rc == 0 && err == EDOM && arg == want_value && g_fstat_calls == 1 && !g_other_calls;
    verdict(name, ok, rc, err);
}

/* What the socket calls ask first: a file that is no socket is refused by name. */
static void not_a_socket_case(const char *name, int fd) {
    struct pouch_pair p;
    reset();
    int rc = __pouch_pair_of(fd, &p);
    int err = errno;
    verdict(name, rc == -1 && err == ENOTSOCK && !g_other_calls, rc, err);
}

/* Which socket it is, from what the kernel says of it alone. */
static void kind_case(const char *name, int fd, enum pouch_unix want) {
    struct pouch_pair p;
    reset();
    int rc = __pouch_pair_of(fd, &p);
    int err = errno;
    verdict(name, rc == 0 && err == EDOM && p.kind == want && !g_other_calls, rc, err);
}

/* A descriptor request: its answer, and the two flags it leaves behind. The
 * file is never asked, so one whose fstat fails takes it too. */
static void flag_case(const char *name, int fd, int req, int *arg, int want_errno, int want_fl,
                      int want_cloexec) {
    reset();
    int rc = tested_ioctl(fd, req, arg);
    int err = errno;
    struct kfd *k = live(fd);
    int ok = rc == (want_errno == EDOM ? 0 : -1) && err == want_errno && !g_fstat_calls && !g_other_calls;
    if (ok && k) ok = k->fl == want_fl && k->cloexec == want_cloexec;
    verdict(name, ok, rc, err);
}

static void isatty_case(const char *name, int fd, int want_rc, int want_errno) {
    reset();
    int rc = tested_isatty(fd);
    int err = errno;
    verdict(name, rc == want_rc && err == want_errno && !g_other_calls, rc, err);
}

static void kfd(int fd, long reply, unsigned mode, unsigned long qid) {
    assert(g_nkfds < (int)(sizeof g_kfds / sizeof g_kfds[0]));
    g_kfds[g_nkfds++] = (struct kfd){ fd, reply, mode, qid, 0, 0 };
}

int main(void) {
    kfd(FD_FILE, 0, S_REG | 0644, 0x1234);
    kfd(FD_OLD, -1, 0, 0);
    kfd(FD_MASTER, 0, S_CHR | 0620, POUCH_PTS_FLAG | (3u << POUCH_PTS_N_SHIFT) | POUCH_PTS_FK_MASTER);
    kfd(FD_SLAVE, 0, S_CHR | 0620, POUCH_PTS_FLAG | (3u << POUCH_PTS_N_SHIFT) | POUCH_PTS_FK_SLAVE);
    kfd(FD_CONS, 0, S_CHR | 0620, POUCH_CONS_FLAG);
    kfd(FD_EACCES, -EACCES, 0, 0);
    kfd(FD_EFAULT, -EFAULT, 0, 0);
    kfd(FD_EIO, -EIO, 0, 0);       /* a live fd whose Dev failed, a server EBADF included */
    kfd(FD_PAIR, 0, S_SOCK | 0600, 0x77);
    kfd(FD_ACCEPTED, 0, S_SOCK | 0666, 0x78);
    kfd(FD_LISTENER, 0, S_SOCK | 0666, 0x79);
    kfd(FD_FRESH, 0, S_SOCK | 0600, 0x7a);

    fstat_case("fstat-live", FD_FILE, 0, EDOM, 1);
    fstat_case("fstat-dead-ebadf", FD_DEAD, -1, EBADF, 1);
    fstat_case("fstat-old-kernel-eio", FD_OLD, -1, EIO, 1);
    fstat_case("fstat-dev-errno", FD_EACCES, -1, EACCES, 1);
    fstat_case("fstat-efault", FD_EFAULT, -1, EFAULT, 1);
    fstat_case("fstat-dev-eio", FD_EIO, -1, EIO, 1);
    fstat_case("fstat-negative", -1, -1, EBADF, 0);
    fstat_case("fstat-listener", FD_LISTENER, 0, EDOM, 1);
    fstat_case("fstat-high-number", HIGH, -1, EBADF, 1);

    isatty_case("isatty-dead-ebadf", FD_DEAD, 0, EBADF);
    isatty_case("isatty-file-enotty", FD_FILE, 0, ENOTTY);
    isatty_case("isatty-old-kernel-enotty", FD_OLD, 0, ENOTTY);
    isatty_case("isatty-dev-eio-enotty", FD_EIO, 0, ENOTTY);
    isatty_case("isatty-negative", -1, 0, EBADF);
    isatty_case("isatty-console", FD_CONS, 1, EDOM);
    isatty_case("isatty-pts", FD_SLAVE, 0, ENOTTY);
    isatty_case("isatty-high-number", HIGH, 0, EBADF);
    isatty_case("isatty-listener", FD_LISTENER, 0, ENOTTY);

    ioctl_case("tcgets-dead", FD_DEAD, TCGETS, -1, EBADF, 2);
    ioctl_case("tcgets-file", FD_FILE, TCGETS, -1, ENOTTY, 2);
    ioctl_case("tcgets-dev-eio", FD_EIO, TCGETS, -1, ENOTTY, 2);
    ioctl_case("unknown-dead", FD_DEAD, 0x7fff, -1, EBADF, 1);
    ioctl_case("unknown-file", FD_FILE, 0x7fff, -1, ENOTTY, 1);
    ioctl_case("fionread-dead", FD_DEAD, FIONREAD, -1, EBADF, 1);
    ioctl_case("fionread-file", FD_FILE, FIONREAD, -1, ENOTTY, 1);
    ioctl_case("fionread-high-number", HIGH, FIONREAD, -1, EBADF, 1);
    ioctl_case("fionbio-dead", FD_DEAD, FIONBIO, -1, EBADF, 0);
    ioctl_case("fionbio-high-number", HIGH, FIONBIO, -1, EBADF, 0);
    ioctl_case("fionread-listener", FD_LISTENER, FIONREAD, -1, ENOTTY, 2);
    ioctl_case("fionread-fresh", FD_FRESH, FIONREAD, -1, ENOTTY, 2);
    ioctl_case("fionread-stream", FD_STREAM, FIONREAD, 0, EDOM, 0);
    ioctl_case("fionread-dgram", FD_DGRAM, FIONREAD, 0, EDOM, 0);
    ioctl_case("fionread-dgram-empty", FD_DGRAM_EMPTY, FIONREAD, 0, EAGAIN, 0);
    pair_case("fionread-pair", FIONREAD, 42);
    not_a_socket_case("pair-of-a-file", FD_FILE);
    kind_case("kind-pair", FD_PAIR, POUCH_UNIX_PAIR);
    kind_case("kind-accepted", FD_ACCEPTED, POUCH_UNIX_CONN);
    kind_case("kind-listener", FD_LISTENER, POUCH_UNIX_LISTENER);
    kind_case("kind-fresh", FD_FRESH, POUCH_UNIX_FRESH);
    ioctl_null_case("fionread-null-pair", FD_PAIR, FIONREAD, EFAULT, 1);
    ioctl_null_case("fionread-null-file", FD_FILE, FIONREAD, ENOTTY, 1);
    ioctl_case("fionread-accepted", FD_ACCEPTED, FIONREAD, -1, ENOTTY, 2);
    ioctl_case("tcgets-pair", FD_PAIR, TCGETS, -1, ENOTTY, 2);
    ioctl_case("ptn-master", FD_MASTER, TIOCGPTN, 0, EDOM, 1);
    ioctl_case("ptn-slave", FD_SLAVE, TIOCGPTN, -1, ENOTTY, 2);
    ioctl_case("ptn-dead", FD_DEAD, TIOCGPTN, -1, EBADF, 2);
    window_case("winsz-console", FD_CONS, "/dev/winsize", "winsize 80 24\n");
    window_case("winsz-pts", FD_SLAVE, "/dev/pts/3ctl", "+icanon +echo +isig +icrnl +onlcr winsize 80 24\n");
    set_window_case("swinsz-pts");
    ioctl_case("winsz-dead", FD_DEAD, TIOCGWINSZ, -1, EBADF, 3);
    ioctl_case("winsz-int-min", INT_MIN, TIOCGWINSZ, -1, EBADF, 2);
    ioctl_case("swinsz-console-eperm", FD_CONS, TIOCSWINSZ, -1, EPERM, 2);
    ioctl_case("swinsz-dead", FD_DEAD, TIOCSWINSZ, -1, EBADF, 3);
    ioctl_case("sctty-dead", FD_DEAD, TIOCSCTTY, -1, EBADF, 2);

    ioctl_null_case("tcgets-null-dead", FD_DEAD, TCGETS, EBADF, 2);
    ioctl_null_case("tcgets-null-file", FD_FILE, TCGETS, ENOTTY, 2);
    ioctl_null_case("tcgets-null-pts", FD_SLAVE, TCGETS, EFAULT, 1);
    ioctl_null_case("tcsets-null-dead", FD_DEAD, TCSETS, EBADF, 2);
    ioctl_null_case("tcsets-null-pts", FD_SLAVE, TCSETS, EFAULT, 1);
    ioctl_null_case("winsz-null-dead", FD_DEAD, TIOCGWINSZ, EBADF, 3);
    ioctl_null_case("winsz-null-cons", FD_CONS, TIOCGWINSZ, EFAULT, 2);
    ioctl_null_case("winsz-null-pts", FD_SLAVE, TIOCGWINSZ, EFAULT, 1);
    ioctl_null_case("swinsz-null-dead", FD_DEAD, TIOCSWINSZ, EBADF, 3);
    ioctl_null_case("swinsz-null-cons", FD_CONS, TIOCSWINSZ, EFAULT, 2);
    ioctl_null_case("swinsz-null-pts", FD_SLAVE, TIOCSWINSZ, EFAULT, 1);
    ioctl_null_case("ptn-null-dead", FD_DEAD, TIOCGPTN, EBADF, 2);
    ioctl_null_case("ptn-null-master", FD_MASTER, TIOCGPTN, EFAULT, 1);
    ioctl_null_case("gpgrp-null-dead", FD_DEAD, TIOCGPGRP, EBADF, 2);
    ioctl_null_case("gpgrp-null-pts", FD_SLAVE, TIOCGPGRP, EFAULT, 1);
    ioctl_null_case("spgrp-null-dead", FD_DEAD, TIOCSPGRP, EBADF, 2);
    ioctl_null_case("spgrp-null-pts", FD_SLAVE, TIOCSPGRP, EFAULT, 1);

    tty_case("sctty", TIOCSCTTY, 0, -EINVAL, -EINVAL, EDOM);
    tty_case("sctty-no-leader", TIOCSCTTY, -EACCES, -EINVAL, -EINVAL, EPERM);
    tty_case("sctty-gone", TIOCSCTTY, -ENOENT, -EINVAL, -EINVAL, ENOENT);
    tty_case("gpgrp", TIOCGPGRP, -EINVAL, 77, -EINVAL, EDOM);
    tty_case("gpgrp-anothers-terminal", TIOCGPGRP, -EINVAL, -EACCES, -EINVAL, ENOTTY);
    tty_case("gpgrp-gone", TIOCGPGRP, -EINVAL, -ENOENT, -EINVAL, ENOENT);
    tty_case("spgrp", TIOCSPGRP, -EINVAL, 77, 0, EDOM);
    tty_case("spgrp-group-with-nobody-in-it", TIOCSPGRP, -EINVAL, 77, -EACCES, EPERM);
    tty_case("spgrp-anothers-terminal", TIOCSPGRP, -EINVAL, -EACCES, -EACCES, ENOTTY);
    tty_case("spgrp-bad-group", TIOCSPGRP, -EINVAL, 77, -EINVAL, EINVAL);

    const int rw = O_RDWR | O_APPEND;
    int on = 1, two = 2, off = 0;
    live(FD_FILE)->fl = rw;
    flag_case("fioclex-file", FD_FILE, FIOCLEX, 0, EDOM, rw, FD_CLOEXEC);
    flag_case("fionbio-file-on", FD_FILE, FIONBIO, &on, EDOM, rw | O_NONBLOCK, FD_CLOEXEC);
    flag_case("fionclex-file", FD_FILE, FIONCLEX, 0, EDOM, rw | O_NONBLOCK, 0);
    flag_case("fionbio-file-off", FD_FILE, FIONBIO, &off, EDOM, rw, 0);
    flag_case("fionbio-file-nonzero", FD_FILE, FIONBIO, &two, EDOM, rw | O_NONBLOCK, 0);
    flag_case("fionbio-file-null", FD_FILE, FIONBIO, 0, EFAULT, rw | O_NONBLOCK, 0);
    flag_case("fionbio-dead-null", FD_DEAD, FIONBIO, 0, EBADF, 0, 0);
    flag_case("fionbio-pair-on", FD_PAIR, FIONBIO, &two, EDOM, O_NONBLOCK, 0);
    flag_case("fionbio-pair-null", FD_PAIR, FIONBIO, 0, EFAULT, O_NONBLOCK, 0);
    flag_case("fionbio-pair-off", FD_PAIR, FIONBIO, &off, EDOM, 0, 0);
    flag_case("fioclex-dev-eio", FD_EIO, FIOCLEX, 0, EDOM, 0, FD_CLOEXEC);
    flag_case("fioclex-pts", FD_SLAVE, FIOCLEX, 0, EDOM, 0, FD_CLOEXEC);
    flag_case("fioclex-dead", FD_DEAD, FIOCLEX, 0, EBADF, 0, 0);
    flag_case("fionclex-dead", FD_DEAD, FIONCLEX, 0, EBADF, 0, 0);
    flag_case("fioclex-negative", -1, FIOCLEX, 0, EBADF, 0, 0);
    flag_case("fionbio-negative", -1, FIONBIO, &on, EBADF, 0, 0);
    flag_case("fioclex-listener", FD_LISTENER, FIOCLEX, 0, EDOM, 0, FD_CLOEXEC);
    flag_case("fionclex-listener", FD_LISTENER, FIONCLEX, 0, EDOM, 0, 0);
    flag_case("fioclex-high-number", HIGH, FIOCLEX, 0, EBADF, 0, 0);
    flag_case("fionbio-listener", FD_LISTENER, FIONBIO, &on, EDOM, O_NONBLOCK, 0);
    flag_case("fionbio-fresh", FD_FRESH, FIONBIO, &on, EDOM, O_NONBLOCK, 0);

    printf("tests=%d failures=%d\n", tests, failures);
    return !!failures;
}

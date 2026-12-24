// /pouch-hello-pair -- the prover of socketpair(2) and memfd_create(2) (patch
// 0073; docs/BROWSER-IPC-DESIGN.md section 11). Runs POST-PIVOT, spawned as
// /bin/pouch-hello-pair, and spawns itself with a mode in argv[1]. A child knows
// one end by its number, 3, and nothing else about it. Legs, each printed +
// boot-fatal through the joey expect string:
//
//   create      : the flags take, both ends are sockets without a name, and the
//                 families and types that are not served say so.
//   inherited   : a child learns the type from the descriptor, a stream carries
//                 100000 bytes sent with ONE write, and the end is read at exit.
//   packets     : SOCK_SEQPACKET keeps messages: a short recv loses the rest and
//                 says MSG_TRUNC, the next one is whole, a long one is EMSGSIZE.
//   vectors     : sendmsg and recvmsg gather and scatter one message.
//   one-call    : MSG_DONTWAIT is EAGAIN on an empty and on a full pair, and the
//                 descriptor waits as before. MSG_WAITALL waits for all of it.
//   closed      : poll says hang-up, readable and writable, and no error; a select
//                 for writing with no timeout answers; read is 0, a send is EPIPE. A
//                 handler of SIGPIPE hears a plain one and not a MSG_NOSIGNAL one.
//   refused     : SCM_RIGHTS, MSG_PEEK, shutdown, a destination, a pipe.
//   memfd       : one size, two mappings of one memory, read-only and executable
//                 ones refused what they lack; an ordinary file is not shared.
//   shared      : a child maps the memfd, and the two count together under a
//                 process-shared mutex and hand a turn over a process-shared
//                 semaphore.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pouch-census.h"

#define SELF  "/bin/pouch-hello-pair"
#define THEIRS 3
#define LONG  100000u
#define MIB   (1u << 20)
#define TURNS 5000

extern char **environ;

static int fail(const char *what) {
    printf("pouch-hello-pair: FAIL %s (errno %d)\n", what, errno);
    return 1;
}
static int ok(const char *leg) {
    printf("pouch-hello-pair: %s ok\n", leg);
    return 0;
}

static unsigned char byte_at(size_t i) {
    return (unsigned char)(i * 31u + (i >> 8));
}

// Self with `mode`, `fd` as its descriptor 3.
static pid_t start(const char *mode, int fd) {
    char *av[] = { SELF, (char *)mode, NULL };
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fd, THEIRS);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, SELF, &fa, NULL, av, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) { errno = rc; return -1; }
    return pid;
}
static int reap(pid_t pid) {
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

static int type_is(int fd, int want) {
    int type = -1;
    socklen_t n = sizeof type;
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &n) == 0 && n == sizeof type
           && type == want;
}

// ---- the child --------------------------------------------------------------

struct shared {
    pthread_mutex_t lock;
    sem_t           mine, yours;
    uint32_t        count;
    uint32_t        said;
};

static void count_turns(struct shared *s) {
    for (int i = 0; i < TURNS; i++) {
        pthread_mutex_lock(&s->lock);
        uint32_t c = s->count;
        if ((i & 63) == 0) sched_yield();       // so that the other finds it held
        s->count = c + 1;
        pthread_mutex_unlock(&s->lock);
    }
}

static int child_main(const char *mode) {
    static unsigned char buf[70000];
    if (!strcmp(mode, "stream")) {
        if (!type_is(THEIRS, SOCK_STREAM)) return 20;
        size_t got = 0;
        while (got < LONG) {
            ssize_t r = read(THEIRS, buf, sizeof buf);
            if (r <= 0) return 21;
            for (ssize_t i = 0; i < r; i++)
                if (buf[i] != byte_at(got + (size_t)i)) return 22;
            got += (size_t)r;
        }
        return got == LONG && write(THEIRS, "all", 3) == 3 ? 0 : 23;
    }
    if (!strcmp(mode, "packet"))
        return type_is(THEIRS, SOCK_SEQPACKET) && send(THEIRS, "one", 3, 0) == 3 &&
               send(THEIRS, "second", 6, 0) == 6 ? 0 : 24;
    if (!strcmp(mode, "pieces")) {
        for (int i = 0; i < 10; i++) {
            if (write(THEIRS, "0123456789", 10) != 10) return 25;
            usleep(2000);
        }
        return 0;
    }
    if (!strcmp(mode, "shared")) {
        struct stat st;
        if (fstat(THEIRS, &st) != 0 || st.st_size != MIB) return 26;
        struct shared *s = mmap(NULL, MIB, PROT_READ | PROT_WRITE, MAP_SHARED, THEIRS, 0);
        if (s == MAP_FAILED) return 27;
        if (sem_wait(&s->yours) != 0 || s->said != 0x5EED) return 28;
        s->said = 0xCAFE;
        if (sem_post(&s->mine) != 0) return 29;
        count_turns(s);
        return 0;
    }
    return 99;
}

// ---- the legs ---------------------------------------------------------------

static int leg_create(void) {
    int p[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, p) != 0)
        return fail("create: with both flags");
    for (int i = 0; i < 2; i++) {
        struct stat st;
        struct sockaddr_un un;
        socklen_t n = sizeof un;
        int err = -1;
        socklen_t en = sizeof err;
        if (fcntl(p[i], F_GETFD) != FD_CLOEXEC) return fail("create: close-on-exec");
        if (!(fcntl(p[i], F_GETFL) & O_NONBLOCK)) return fail("create: nonblocking");
        if (fstat(p[i], &st) != 0 || !S_ISSOCK(st.st_mode)) return fail("create: S_ISSOCK");
        if (getsockname(p[i], (struct sockaddr *)&un, &n) != 0 || un.sun_family != AF_UNIX
            || n != sizeof(sa_family_t)) return fail("create: getsockname");
        n = sizeof un;
        if (getpeername(p[i], (struct sockaddr *)&un, &n) != 0 || n != sizeof(sa_family_t))
            return fail("create: getpeername");
        if (getsockopt(p[i], SOL_SOCKET, SO_ERROR, &err, &en) != 0 || err != 0)
            return fail("create: SO_ERROR");
    }
    close(p[0]); close(p[1]);
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, p) != 0) return fail("create: no flag");
    if (fcntl(p[0], F_GETFD) != 0 || (fcntl(p[1], F_GETFL) & O_NONBLOCK))
        return fail("create: a flag nobody asked for");
    close(p[0]); close(p[1]);
    if (socketpair(AF_INET, SOCK_STREAM, 0, p) != -1 || errno != EOPNOTSUPP)
        return fail("create: AF_INET");
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, p) != -1 || errno != ESOCKTNOSUPPORT)
        return fail("create: SOCK_DGRAM");
    return ok("create");
}

static int leg_inherited(void) {
    static unsigned char out[LONG];
    char back[8];
    int p[2];
    for (size_t i = 0; i < LONG; i++) out[i] = byte_at(i);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) return fail("inherited: socketpair");
    pid_t pid = start("stream", p[1]);
    if (pid < 0) return fail("inherited: spawn");
    close(p[1]);
    if (write(p[0], out, LONG) != (ssize_t)LONG) return fail("inherited: one long write");
    if (read(p[0], back, sizeof back) != 3 || memcmp(back, "all", 3)) return fail("inherited: the answer");
    if (read(p[0], back, sizeof back) != 0) return fail("inherited: the end");
    int st = reap(pid);
    if (st != 0) { errno = st; return fail("inherited: the child"); }
    close(p[0]);
    return ok("inherited");
}

static int leg_packets(void) {
    static char big[40000];
    char buf[16];
    int p[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, p) != 0) return fail("packets: socketpair");
    pid_t pid = start("packet", p[1]);
    if (pid < 0 || reap(pid) != 0) return fail("packets: the child");
    struct iovec two = { .iov_base = buf, .iov_len = 2 };
    struct msghdr m = { .msg_iov = &two, .msg_iovlen = 1 };
    if (recvmsg(p[0], &m, 0) != 2 || memcmp(buf, "on", 2) || !(m.msg_flags & MSG_TRUNC))
        return fail("packets: a short recvmsg");
    if (recv(p[0], buf, sizeof buf, 0) != 6 || memcmp(buf, "second", 6))
        return fail("packets: the next message");
    if (send(p[0], big, sizeof big, 0) != -1 || errno != EMSGSIZE)
        return fail("packets: too long for send");
    if (write(p[0], big, sizeof big) != -1 || errno != EMSGSIZE)
        return fail("packets: too long for write");
    if (recv(p[1], buf, sizeof buf, MSG_DONTWAIT) != -1 || errno != EAGAIN)
        return fail("packets: a part of it was sent");
    close(p[0]); close(p[1]);
    return ok("packets");
}

static int leg_vectors(void) {
    char a[4], b[8];
    int p[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, p) != 0) return fail("vectors: socketpair");
    struct iovec out[3] = { { "ab", 2 }, { "", 0 }, { "cdefg", 5 } };
    struct iovec in[2] = { { a, sizeof a }, { b, sizeof b } };
    struct msghdr s = { .msg_iov = out, .msg_iovlen = 3 };
    struct msghdr r = { .msg_iov = in, .msg_iovlen = 2 };
    if (sendmsg(p[0], &s, 0) != 7) return fail("vectors: sendmsg");
    if (sendmsg(p[0], &s, MSG_NOSIGNAL) != 7) return fail("vectors: a second sendmsg");
    if (recvmsg(p[1], &r, 0) != 7 || r.msg_flags || memcmp(a, "abcd", 4) || memcmp(b, "efg", 3))
        return fail("vectors: recvmsg");
    if (recv(p[1], b, sizeof b, 0) != 7 || memcmp(b, "abcdefg", 7)) return fail("vectors: the second");
    close(p[0]); close(p[1]);
    return ok("vectors");
}

static int leg_one_call(void) {
    static char big[8192], all[100];
    int p[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) return fail("one-call: socketpair");
    if (recv(p[0], big, sizeof big, MSG_DONTWAIT) != -1 || errno != EAGAIN)
        return fail("one-call: an empty pair");
    int sent = 0;
    while (sent < 100 && send(p[0], big, sizeof big, MSG_DONTWAIT) == (ssize_t)sizeof big) sent++;
    if (sent == 0 || sent == 100 || errno != EAGAIN) return fail("one-call: a full pair");
    if ((fcntl(p[0], F_GETFL) | fcntl(p[1], F_GETFL)) & O_NONBLOCK)
        return fail("one-call: the flag stayed");
    close(p[0]); close(p[1]);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) return fail("one-call: a second pair");
    pid_t pid = start("pieces", p[1]);
    if (pid < 0) return fail("one-call: spawn");
    close(p[1]);
    if (recv(p[0], all, sizeof all, MSG_WAITALL) != (ssize_t)sizeof all) return fail("one-call: MSG_WAITALL");
    for (int i = 0; i < (int)sizeof all; i++)
        if (all[i] != '0' + i % 10) return fail("one-call: the bytes");
    if (recv(p[0], all, sizeof all, MSG_WAITALL) != 0) return fail("one-call: the end");
    if (reap(pid) != 0) return fail("one-call: the child");
    close(p[0]);
    return ok("one-call");
}

static volatile sig_atomic_t heard;
static void on_pipe(int sig) { (void)sig; heard++; }

static int leg_closed(void) {
    char c;
    int p[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) return fail("closed: socketpair");
    if (write(p[1], "x", 1) != 1) return fail("closed: write");
    close(p[1]);
    struct pollfd pfd = { .fd = p[0], .events = POLLIN | POLLOUT };
    if (poll(&pfd, 1, 0) != 1 || pfd.revents != (POLLIN | POLLOUT | POLLHUP))
        return fail("closed: poll");
    fd_set w;
    FD_ZERO(&w);
    FD_SET(p[0], &w);
    if (select(p[0] + 1, NULL, &w, NULL, NULL) != 1 || !FD_ISSET(p[0], &w))
        return fail("closed: select for writing");
    if (read(p[0], &c, 1) != 1 || c != 'x' || read(p[0], &c, 1) != 0) return fail("closed: read");
    if (send(p[0], "y", 1, 0) != -1 || errno != EPIPE) return fail("closed: send by default");
    struct sigaction sa = { .sa_handler = on_pipe }, was;
    if (sigaction(SIGPIPE, &sa, &was) != 0) return fail("closed: sigaction");
    if (send(p[0], "y", 1, MSG_NOSIGNAL) != -1 || errno != EPIPE) return fail("closed: MSG_NOSIGNAL");
    usleep(20000);
    if (heard != 0) return fail("closed: MSG_NOSIGNAL was heard");
    if (send(p[0], "y", 1, 0) != -1 || errno != EPIPE) return fail("closed: send with a handler");
    for (int i = 0; i < 200 && !heard; i++) usleep(1000);
    if (heard != 1) return fail("closed: SIGPIPE was not heard once");
    sigaction(SIGPIPE, &was, NULL);
    close(p[0]);
    return ok("closed");
}

static int refuses(const char *what, ssize_t r, int want) {
    if (r == -1 && errno == want) return 0;
    printf("pouch-hello-pair: refused: %s answered %ld, errno %d, not %d\n", what, (long)r,
           errno, want);
    return 1;
}

static int leg_refused(void) {
    int p[2], q[2];
    char c = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0 || pipe(q) != 0) return fail("refused: setup");
    union { struct cmsghdr h; char room[CMSG_SPACE(sizeof(int))]; } u;
    memset(&u, 0, sizeof u);
    u.h.cmsg_level = SOL_SOCKET;
    u.h.cmsg_type  = SCM_RIGHTS;
    u.h.cmsg_len   = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(&u.h), &q[0], sizeof(int));
    struct iovec one = { &c, 1 };
    struct msghdr m = { .msg_iov = &one, .msg_iovlen = 1, .msg_control = &u,
                        .msg_controllen = sizeof u };
    struct sockaddr_un un = { .sun_family = AF_UNIX, .sun_path = "/srv/none" };
    int bad = refuses("SCM_RIGHTS", sendmsg(p[0], &m, 0), EOPNOTSUPP)
            | refuses("recv after it", recv(p[1], &c, 1, MSG_DONTWAIT), EAGAIN)
            | refuses("MSG_PEEK", recv(p[1], &c, 1, MSG_PEEK), EOPNOTSUPP)
            | refuses("shutdown", shutdown(p[0], SHUT_WR), EOPNOTSUPP)
            | refuses("a destination", sendto(p[0], &c, 1, 0, (void *)&un, sizeof un), EISCONN)
            | refuses("send on a pipe", send(q[1], &c, 1, 0), ENOTSOCK)
            | refuses("recv on a closed number", recv(977, &c, 1, 0), EBADF);
    close(p[0]); close(p[1]); close(q[0]); close(q[1]);
    if (bad) return fail("refused");
    return ok("refused");
}

static int leg_memfd(void) {
    struct stat st;
    int fd = memfd_create("pair", MFD_CLOEXEC);
    if (fd < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC) return fail("memfd: create");
    if (memfd_create("sealed", MFD_ALLOW_SEALING) != -1 || errno != EINVAL) return fail("memfd: sealing");
    if (mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) != MAP_FAILED || errno != EINVAL)
        return fail("memfd: a map before the size");
    if (ftruncate(fd, 3 * 4096 + 5) != 0) return fail("memfd: ftruncate");
    if (fstat(fd, &st) != 0 || st.st_size != 3 * 4096 + 5) return fail("memfd: fstat");
    if (ftruncate(fd, 2 * MIB) != -1 || errno != EINVAL) return fail("memfd: a second size");
    unsigned char *a = mmap(NULL, 3 * 4096 + 5, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned char *b = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 4096);
    if (a == MAP_FAILED || b == MAP_FAILED || a == b) return fail("memfd: two maps");
    if (a[4096 + 9] != 0 || b[9] != 0) return fail("memfd: not zero");
    a[4096 + 9] = 0x5A;
    unsigned char c = 0;
    if (b[9] != 0x5A || pread(fd, &c, 1, 4096 + 9) != 1 || c != 0x5A) return fail("memfd: one memory");
    if (mprotect(b, 4096, PROT_READ | PROT_WRITE) == 0) return fail("memfd: a read-only map was raised");
    if (mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0) != MAP_FAILED || errno != EACCES)
        return fail("memfd: executable");
    close(fd);
    if (a[4096 + 9] != 0x5A) return fail("memfd: gone with its descriptor");
    if (munmap(a, 3 * 4096 + 5) != 0 || b[9] != 0x5A || munmap(b, 4096) != 0) return fail("memfd: munmap");
    int f = open(SELF, O_RDONLY);
    if (f < 0 || mmap(NULL, 4096, PROT_READ, MAP_SHARED, f, 0) != MAP_FAILED || errno != ENODEV)
        return fail("memfd: an ordinary file");
    close(f);
    return ok("memfd");
}

static int leg_shared(void) {
    int fd = memfd_create("shared", 0);
    if (fd < 0 || ftruncate(fd, MIB) != 0) return fail("shared: memfd");
    struct shared *s = mmap(NULL, MIB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (s == MAP_FAILED) return fail("shared: mmap");
    pthread_mutexattr_t at;
    if (pthread_mutexattr_init(&at) || pthread_mutexattr_setpshared(&at, PTHREAD_PROCESS_SHARED)
        || pthread_mutex_init(&s->lock, &at) || sem_init(&s->mine, 1, 0) || sem_init(&s->yours, 1, 0))
        return fail("shared: init");
    pid_t pid = start("shared", fd);
    if (pid < 0) return fail("shared: spawn");
    s->said = 0x5EED;
    if (sem_post(&s->yours) != 0) return fail("shared: sem_post");
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 20;
    if (sem_timedwait(&s->mine, &until) != 0 || s->said != 0xCAFE) return fail("shared: the turn");
    count_turns(s);
    int st = reap(pid);
    if (st != 0) { errno = st; return fail("shared: the child"); }
    if (s->count != 2 * TURNS) { errno = (int)s->count; return fail("shared: the count"); }
    close(fd);
    munmap(s, MIB);
    return ok("shared");
}

int main(int argc, char **argv) {
    if (argc >= 2) return child_main(argv[1]);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (leg_create() || leg_inherited() || leg_packets() || leg_vectors() || leg_one_call()
        || leg_closed() || leg_refused() || leg_memfd() || leg_shared())
        return 1;
    puts(POUCH_CENSUS_PAIR);
    return 0;
}

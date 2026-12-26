/* /bin/pouch-hello-sockets — the eighth pouch binary.
 *
 * P6-pouch-sockets (sub-chunk 12) proving binary. Exercises the FULL
 * AF_UNIX SOCK_STREAM round trip end-to-end against Thylacine's /srv
 * registry in BYTE MODE (the new transport mode added to the kernel
 * SrvConn at this sub-chunk). Uses one Proc with two pthreads — a
 * server thread doing bind/listen/accept/read/write and the main
 * thread doing connect/write/read.
 *
 * Why both threads in one Proc:
 *   - One Proc with two threads exercises bind+connect together (the
 *     per-Proc /srv client cap was retired in stalk-3b).
 *   - SYS_srv_peer is an accept-side (server) primitive; the client
 *     endpoint (open=connect, CSRVCLIENT) is rejected by direction, so
 *     the server side has the SO_PEERCRED oracle and the client side
 *     gets ENOPROTOOPT (matching a real two-Proc setup: only the poster
 *     queries who connected).
 *
 * Round-trip pattern (proving the byte transport, not 9P):
 *   1. server thread: socket, bind ("/srv/pouch-sock-demo"), listen,
 *      barrier-wait, accept, read, write, getsockopt(SO_PEERCRED),
 *      close.
 *   2. main thread: barrier-wait, socket, connect, write, read,
 *      getsockopt(SO_PEERCRED), close, pthread_join.
 *
 * The proving claim: every pouch socket call works AND the byte
 * stream is byte-accurate — server reads exactly the bytes the
 * client wrote, with no 9P framing visible to userspace.
 *
 * This binary requires PROC_FLAG_MAY_POST_SERVICE — joey grants it
 * via t_spawn_with_perms(..., T_SPAWN_PERM_MAY_POST_SERVICE).
 */

/* Diagnostics go to STDOUT: joey installs fds 0 and 1 only, and echoes the
 * child's stdout to the boot log. A failure line on fd 2 is a line nobody
 * sees (pouch-hello-threads.c documents the same trap). */
#define _GNU_SOURCE
#include "pouch-census.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

extern char **environ;

/* This prover runs PRE-pivot: the root is the initrd, and the binary sits in
 * its bin/. */
static const char SELF[] = "/bin/pouch-hello-sockets";

static const char SOCK_PATH[]    = "/srv/pouch-sock-demo";
static const char XPROC_PATH[]   = "/srv/pouch-sock-xproc";
static const char NONEXIST_PATH[] = "/srv/pouch-sock-nonex";
static const char MSG_PING[]     = "PING\n";
static const char MSG_PONG[]     = "PONG\n";
static const char MSG_LINE[]     = "LINE 7\n";
static const char MSG_ECHO[]     = "ECHO 7 tail\n";

/* A poll that returns at its event, not at its timeout's last sample: the
 * timeouts below are 10 s, and a missing kernel walk shows only as lateness. */
#define POLL_LATE_MS 2000
static long long mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000LL + t.tv_nsec / 1000000L;
}

static pthread_barrier_t g_ready;
static int               g_server_ok = 0;

/* ---------- subtest A: family / type / protocol refusals ---------- */

static int test_family_refusals(void)
{
    /* net-5 (0016-pouch-net-sockets): AF_INET is now a valid /net socket
     * (pouch-hello-net proves it). AF_INET6 stays unsupported, so it is the
     * family-refusal case here -- this subtest still asserts a refused
     * family, just no longer AF_INET. */
    int s = socket(10 /* AF_INET6 */, SOCK_STREAM, 0);
    if (s >= 0 || errno != EAFNOSUPPORT) {
        printf("test: AF_INET6 should have refused with "
                "EAFNOSUPPORT, got s=%d errno=%d\n", s, errno);
        if (s >= 0) close(s);
        return -1;
    }
    printf("test: socket(AF_INET6) refused EAFNOSUPPORT ok\n");

    s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s >= 0 || errno != EPROTONOSUPPORT) {
        printf("test: SOCK_DGRAM should have refused with "
                "EPROTONOSUPPORT, got s=%d errno=%d\n", s, errno);
        if (s >= 0) close(s);
        return -1;
    }
    printf("test: socket(SOCK_DGRAM) refused EPROTONOSUPPORT ok\n");

    s = socket(AF_UNIX, SOCK_STREAM, 42);
    if (s >= 0 || errno != EPROTONOSUPPORT) {
        printf("test: protocol=42 should have refused with "
                "EPROTONOSUPPORT, got s=%d errno=%d\n", s, errno);
        if (s >= 0) close(s);
        return -1;
    }
    printf("test: socket(protocol=42) refused EPROTONOSUPPORT ok\n");

    return 0;
}

/* ---------- subtest B: connect to nonexistent + path validation ---------- */

static int test_connect_nonexistent(void)
{
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) {
        printf("test: socket failed errno=%d\n", errno);
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, NONEXIST_PATH, sizeof(NONEXIST_PATH));

    int r = connect(c, (struct sockaddr *)&addr, sizeof(addr));
    if (r == 0) {
        printf("test: connect(%s) UNEXPECTEDLY succeeded\n",
                NONEXIST_PATH);
        close(c);
        return -1;
    }
    if (errno != ECONNREFUSED) {
        printf("test: connect(%s) wrong errno=%d (want "
                "ECONNREFUSED)\n", NONEXIST_PATH, errno);
        close(c);
        return -1;
    }
    printf("test: connect(%s) refused ECONNREFUSED ok\n", NONEXIST_PATH);

    if (close(c) != 0) {
        printf("test: close(fresh socket) failed errno=%d\n", errno);
        return -1;
    }
    printf("test: close(fresh socket) ok\n");

    return 0;
}

static int test_path_validation(void)
{
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) {
        printf("test: socket failed errno=%d\n", errno);
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, "/usr/foo", sizeof("/usr/foo"));
    int r = bind(s, (struct sockaddr *)&addr, sizeof(addr));
    if (r == 0 || errno != EINVAL) {
        printf("test: bind(/usr/foo) should have rejected "
                "EINVAL, got r=%d errno=%d\n", r, errno);
        close(s);
        return -1;
    }
    printf("test: bind(/usr/foo) rejected EINVAL ok (path outside /srv/)\n");

    close(s);
    return 0;
}

/* ---------- subtest C: round-trip data via byte-mode SrvConn ---------- */

static void *server_main(void *arg)
{
    (void)arg;

    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) {
        printf("server: socket failed errno=%d\n", errno);
        pthread_barrier_wait(&g_ready);
        return NULL;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, SOCK_PATH, sizeof(SOCK_PATH));

    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("server: bind failed errno=%d\n", errno);
        close(s);
        pthread_barrier_wait(&g_ready);
        return NULL;
    }
    if (listen(s, 1) != 0) {
        printf("server: listen failed errno=%d\n", errno);
        close(s);
        pthread_barrier_wait(&g_ready);
        return NULL;
    }
    printf("server: bind+listen ok at %s\n", SOCK_PATH);

    /* Release the client: server is ready for accept. */
    pthread_barrier_wait(&g_ready);

    struct sockaddr_un peer;
    socklen_t          peerlen = sizeof(peer);
    /* From here on the client meets barriers only this thread can release:
     * every failure says why, flushes, and ends the process, or the boot
     * hangs mute (B-0 audit round 4 F10). */
    int conn = accept(s, (struct sockaddr *)&peer, &peerlen);
    if (conn < 0) {
        printf("server: accept failed errno=%d\n", errno);
        fflush(stdout);
        _exit(1);
    }
    printf("server: accept ok, conn fd=%d\n", conn);

    char buf[64];
    ssize_t n = read(conn, buf, sizeof(buf) - 1);
    if (n != (ssize_t)(sizeof(MSG_PING) - 1)) {
        printf("server: read got %zd want %zu errno=%d\n",
                n, sizeof(MSG_PING) - 1, errno);
        fflush(stdout);
        _exit(1);
    }
    buf[n] = '\0';
    if (memcmp(buf, MSG_PING, sizeof(MSG_PING) - 1) != 0) {
        printf("server: read got '%s' want '%s'\n", buf, MSG_PING);
        fflush(stdout);
        _exit(1);
    }
    printf("server: read PING (%zd bytes byte-accurate) ok\n", n);

    ssize_t w = write(conn, MSG_PONG, sizeof(MSG_PONG) - 1);
    if (w != (ssize_t)(sizeof(MSG_PONG) - 1)) {
        printf("server: write got %zd want %zu errno=%d\n",
                w, sizeof(MSG_PONG) - 1, errno);
        fflush(stdout);
        _exit(1);
    }
    printf("server: write PONG ok\n");

    struct {
        int          pid;
        unsigned int uid;
        unsigned int gid;
    } cred = {0};
    socklen_t credlen = sizeof(cred);
    if (getsockopt(conn, SOL_SOCKET, SO_PEERCRED, &cred, &credlen) != 0) {
        printf("server: getsockopt(SO_PEERCRED) errno=%d\n", errno);
        fflush(stdout);
        _exit(1);
    }
    if (cred.pid == 0) {
        printf("server: peer pid is zero (unexpected)\n");
        fflush(stdout);
        _exit(1);
    }
    printf("server: SO_PEERCRED pid=%d uid=%u gid=%u\n",
           cred.pid, cred.uid, cred.gid);

    /* The client's stdio leg: the server end stays raw, so a byte the
     * client's FILE mangles cannot be un-mangled by a FILE here. */
    n = read(conn, buf, sizeof(buf) - 1);
    if (n != (ssize_t)(sizeof(MSG_LINE) - 1) ||
        memcmp(buf, MSG_LINE, sizeof(MSG_LINE) - 1) != 0) {
        printf("server: stdio leg read got %zd errno=%d\n", n, errno);
        fflush(stdout);
        _exit(1);
    }
    /* The ppoll leg's sequencing, both halves load-bearing:
     *  - the client polls only AFTER its request has been consumed (this
     *    barrier). Polled earlier, a kernel that samples the WRONG end of the
     *    connection calls the client's own unread request "readable" and the
     *    leg goes green over it -- which is what it did for one gate.
     *  - the connection stays open until the client HAS polled (the barrier
     *    after the write), so the only thing that can end its poll is the
     *    reply. The pause makes "parked, then woken by the reply" the usual
     *    schedule; "replied before it looked" is also correct and also passes. */
    pthread_barrier_wait(&g_ready);
    usleep(100 * 1000);
    w = write(conn, MSG_ECHO, sizeof(MSG_ECHO) - 1);
    if (w != (ssize_t)(sizeof(MSG_ECHO) - 1)) {
        printf("server: stdio leg write got %zd errno=%d\n", w, errno);
        fflush(stdout);
        _exit(1);
    }
    pthread_barrier_wait(&g_ready);
    /* The close is the client's second poll: an orderly EOF. */
    usleep(100 * 1000);

    close(conn);
    close(s);
    g_server_ok = 1;
    return NULL;
}

/* The lowest free descriptor number: what a leg left open raises it. */
static int lowest_free(void)
{
    int fd = dup(1);
    if (fd >= 0) close(fd);
    return fd;
}

/* stdio over a connected socket: fdopen() the client end, write a line through
 * the FILE, read the reply back through it (the scanf pushback path included),
 * and fclose() it. Consumes `c` either way. */
static int stdio_over_socket(int c)
{
    FILE *cf = fdopen(c, "r+");
    if (!cf) {
        printf("client: fdopen(socket) failed errno=%d\n", errno);
        close(c);
        return -1;
    }
    if (fputs(MSG_LINE, cf) == EOF || fflush(cf) != 0) {
        printf("client: stdio write over socket failed errno=%d\n", errno);
        fclose(cf);
        return -1;
    }
    /* ppoll() on the socket must report the REPLY, and nothing else, as
     * readable -- and report it WHEN it lands. Three things have each broken
     * this and each reads differently:
     *   - libc hands the kernel the socket fd raw (a tagged value, not a kernel
     *     handle): POLLNVAL at once -- which also counts as "ready", so only
     *     the revents tell it from success;
     *   - the kernel samples the SERVER's end for a client: POLLIN from the
     *     client's own unread request, or -- polled after the server consumed
     *     it, as here -- nothing, ever: pr == 0 after the full timeout;
     *   - the kernel walks no hook list when the reply lands: NOT pr == 0, as
     *     this said until B-0 audit round 5 F4 -- the timeout pass re-samples
     *     and finds the reply, so the poll reports POLLIN ten seconds late.
     *     Only the clock tells that apart, so both legs are timed. (A reply
     *     that landed before the poll began is seen by its first sample; the
     *     kernel test poll.devsrv_client_wakes_on_teardown is the deterministic
     *     witness of the walks.)
     * See server_main for why the barriers sit where they do. */
    pthread_barrier_wait(&g_ready);         /* the request has been consumed */
    {
        struct pollfd pf = { .fd = c, .events = POLLIN };
        struct timespec ts = { .tv_sec = 10 };
        long long t0 = mono_ms();
        int pr = ppoll(&pf, 1, &ts, NULL);
        long long took = mono_ms() - t0;
        if (pr != 1 || pf.revents != POLLIN || took >= POLL_LATE_MS) {
            printf("client: ppoll(socket) = %d revents=%#x errno=%d after %lld ms (want exactly POLLIN, before %d ms)\n",
                   pr, (unsigned)pf.revents, errno, took, POLL_LATE_MS);
            fflush(stdout);
            _exit(1);                       /* the server waits at a barrier */
        }
    }
    pthread_barrier_wait(&g_ready);         /* polled; the server may close */
    int v = -1;
    char rest[16];
    if (fscanf(cf, "ECHO %d", &v) != 1 || v != 7 ||
        !fgets(rest, sizeof rest, cf) || strcmp(rest, " tail\n") != 0) {
        printf("client: stdio read over socket wrong: v=%d errno=%d\n",
                v, errno);
        fclose(cf);
        return -1;
    }
    errno = 0;
    if (fseek(cf, 0, SEEK_CUR) != -1 || errno != ESPIPE) {
        printf("client: fseek(socket FILE) errno=%d (want ESPIPE)\n", errno);
        fclose(cf);
        return -1;
    }
    /* The peer's orderly close, in the shape a socket program expects:
     * POLLIN|POLLHUP and no POLLERR, then a read of 0. The kernel reports a
     * /srv connection pipe-like (POLLHUP|POLLERR, no POLLIN at a drained EOF);
     * libc's poll() supplies the socket shape. Without it the loop every port
     * has -- "POLLIN? then read; 0 means closed" -- never sees its POLLIN and
     * spins on a poll() that returns at once. */
    {
        struct pollfd pf = { .fd = c, .events = POLLIN };
        struct timespec ts = { .tv_sec = 10 };
        long long t0 = mono_ms();
        int pr = ppoll(&pf, 1, &ts, NULL);
        long long took = mono_ms() - t0;
        if (pr != 1 || pf.revents != (POLLIN | POLLHUP) || took >= POLL_LATE_MS) {
            printf("client: ppoll(closed socket) = %d revents=%#x errno=%d after %lld ms (want POLLIN|POLLHUP, before %d ms)\n",
                   pr, (unsigned)pf.revents, errno, took, POLL_LATE_MS);
            fclose(cf);
            return -1;
        }
        if (fgetc(cf) != EOF || !feof(cf)) {
            printf("client: read after POLLHUP was not EOF\n");
            fclose(cf);
            return -1;
        }
    }
    if (fclose(cf) != 0) {
        printf("client: fclose(socket FILE) failed errno=%d\n", errno);
        return -1;
    }
    printf("client: stdio over socket (fputs/ppoll/fscanf/fgets/ppoll-eof/fclose) ok\n");
    return 0;
}

/* ---------- subtest D: the (U) cross-Proc connect gate ---------- */

/* STALK-DESIGN section 5.2 / D8: a byte-mode service posted under the TCB mark
 * (PROC_FLAG_MAY_POST_SERVICE, which joey grants this binary) is cap_posted ==
 * false, so only its poster -- or a CAP_TCB_DIAL holder -- may dial it. The
 * kernel test devsrv.srv_connect_gate already covers the RULE at both
 * polarities from a distinct Proc. What only a device test can settle is the
 * BOUNDARY LINE: that pouch's bind() really posts under the mark rather than a
 * capability, and that a second real Proc's connect() surfaces the refusal as
 * an errno a POSIX caller can act on.
 *
 * Three legs, each one variable from the next:
 *   1. the POSTER dials its own service            -> MUST SUCCEED
 *   2. a distinct Proc dials the same service      -> MUST fail EACCES
 *   3. that same Proc dials a name that is ABSENT  -> MUST fail ECONNREFUSED
 *
 * Leg 1 runs first: a service nothing could reach would satisfy leg 2 on its
 * own.
 *
 * Leg 3's job, stated precisely, because the sabotage matrix corrected the first
 * version of this comment. It is NOT what catches a process-wide blanket errno
 * map: test_connect_nonexistent already REQUIRES ECONNREFUSED one subtest
 * earlier, in the poster's own Proc, so a helper returning EACCES for every
 * failure reddens THAT leg ("wrong errno=13 (want ECONNREFUSED)", measured)
 * before this subtest is reached at all. What leg 3 alone reaches is a
 * CHILD-SPECIFIC spurious EACCES -- one the child would get on any /srv open
 * whatever the gate decided -- and nothing in the shared helper can produce
 * that, so leg 3 is reasoned coverage, NOT sabotage-proven. It also pays for
 * itself diagnostically: when leg 2 fails, leg 3's verdict in the same log
 * separates "the gate misfired" from "the child cannot reach /srv at all".
 *
 * The defect this subtest was written against: connect() mapped EVERY open
 * failure to ECONNREFUSED, so the kernel's EACCES died at the libc boundary and
 * a POSIX caller saw the TRANSIENT error (the one clients retry on) for a
 * permanent denial. Leg 2 is the assertion that catches it, and sabotage proves
 * it load-bearing.
 */

/* The child leg: a genuinely distinct Proc, spawned by the poster, holding no
 * CAP_TCB_DIAL. Distinct exit codes so the parent can name the failed leg from
 * the status alone, since its stdout and the child's share one pipe. */
static int xproc_child(void)
{
    struct sockaddr_un addr;
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) {
        printf("xproc-child: socket failed errno=%d\n", errno);
        return 2;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, XPROC_PATH, sizeof(XPROC_PATH));
    if (connect(c, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        printf("xproc-child: connect(%s) SUCCEEDED -- the (U) gate admits a "
               "second Proc\n", XPROC_PATH);
        close(c);
        return 3;
    }
    if (errno != EACCES) {
        printf("xproc-child: connect(%s) errno=%d want EACCES=%d -- refused, "
               "but on a cause a POSIX caller misreads\n",
               XPROC_PATH, errno, EACCES);
        close(c);
        return 4;
    }
    printf("xproc-child: EACCES on the TCB service ok\n");
    close(c);

    /* The control for the leg above, one variable away: same Proc, same call, a
     * name that is genuinely absent. ECONNREFUSED here proves the child reaches
     * /srv at all -- so the EACCES above was a DECISION, not a namespace
     * missing the service -- and that the two causes stay distinguished. */
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) {
        printf("xproc-child: second socket failed errno=%d\n", errno);
        return 5;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, NONEXIST_PATH, sizeof(NONEXIST_PATH));
    if (connect(c, (struct sockaddr *)&addr, sizeof(addr)) == 0 ||
        errno != ECONNREFUSED) {
        printf("xproc-child: connect(absent) errno=%d want ECONNREFUSED=%d\n",
               errno, ECONNREFUSED);
        close(c);
        return 6;
    }
    printf("xproc-child: ECONNREFUSED on an absent name ok (causes distinct)\n");
    close(c);
    return 0;
}

static int test_cross_proc_gate(void)
{
    struct sockaddr_un addr;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) {
        printf("xproc: socket failed errno=%d\n", errno);
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, XPROC_PATH, sizeof(XPROC_PATH));
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("xproc: bind(%s) failed errno=%d\n", XPROC_PATH, errno);
        close(s);
        return -1;
    }
    if (listen(s, 1) != 0) {
        printf("xproc: listen failed errno=%d\n", errno);
        close(s);
        return -1;
    }
    printf("xproc: bind+listen ok\n");

    /* Leg 1. A connect lands on the accept backlog, so the poster's own dial
     * completes with nothing accepting it -- no second thread needed here. */
    int self_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (self_fd < 0) {
        printf("xproc: control socket failed errno=%d\n", errno);
        close(s);
        return -1;
    }
    if (connect(self_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("xproc: the POSTER's OWN connect was refused errno=%d -- the "
               "self-post exemption is broken, and a refusal in the child "
               "would then prove nothing\n", errno);
        close(self_fd);
        close(s);
        return -1;
    }
    printf("xproc: poster dials its own service ok (self-post exemption)\n");
    close(self_fd);

    /* Legs 2 and 3, in a Proc whose stripes are its own. */
    char *cargv[] = { (char *)SELF, (char *)"xproc", NULL };
    pid_t pid;
    int   st = 0;
    int rc = posix_spawn(&pid, SELF, NULL, NULL, cargv, environ);
    if (rc != 0) {
        printf("xproc: respawn with a listener at %d failed: error %d\n", s, rc);
        close(s);
        return -1;
    }
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        printf("xproc: child status %#x (exit %d) -- its own line says which "
               "leg\n", (unsigned)st, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        close(s);
        return -1;
    }
    printf("xproc: 2nd Proc refused on the service the poster just dialled ok\n");
    close(s);
    return 0;
}

/* A descriptor of FD_SETSIZE or more does not fit an fd_set, and FD_SET must say so
 * instead of storing past the set. The child does exactly that and must die by
 * abort() -- SIGABRT -- not return, and not fault on some unmapped page
 * (SIGSEGV). */
static int test_fdset_guard(void)
{
    char *cargv[] = { (char *)SELF, (char *)"fdsetoob", NULL };
    pid_t pid;
    int st = 0;
    int rc = posix_spawn(&pid, SELF, NULL, NULL, cargv, environ);
    if (rc != 0) {
        printf("test: fdset guard: respawn failed: error %d\n", rc);
        return -1;
    }
    if (waitpid(pid, &st, 0) != pid || !WIFSIGNALED(st) || WTERMSIG(st) != SIGABRT) {
        printf("test: fdset guard: child status %#x (want abort = WIFSIGNALED SIGABRT)\n",
               (unsigned)st);
        return -1;
    }
    printf("test: FD_SET past the set stops the program (abort) ok\n");
    return 0;
}

static int test_round_trip(void)
{
    const int free_before = lowest_free();
    if (free_before < 0) {
        printf("test: no descriptor free at the start errno=%d\n", errno);
        return -1;
    }

    if (pthread_barrier_init(&g_ready, NULL, 2) != 0) {
        printf("test: pthread_barrier_init failed\n");
        return -1;
    }

    pthread_t srv;
    if (pthread_create(&srv, NULL, server_main, NULL) != 0) {
        printf("test: pthread_create failed\n");
        return -1;
    }

    pthread_barrier_wait(&g_ready);
    printf("client: server ready, connecting\n");

    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0) {
        printf("client: socket failed errno=%d\n", errno);
        pthread_join(srv, NULL);
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, SOCK_PATH, sizeof(SOCK_PATH));

    if (connect(c, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        printf("client: connect failed errno=%d\n", errno);
        close(c);
        pthread_join(srv, NULL);
        return -1;
    }
    printf("client: connect ok at %s, conn fd=0x%x\n", SOCK_PATH, c);

    ssize_t w = write(c, MSG_PING, sizeof(MSG_PING) - 1);
    if (w != (ssize_t)(sizeof(MSG_PING) - 1)) {
        printf("client: write got %zd want %zu errno=%d\n",
                w, sizeof(MSG_PING) - 1, errno);
        close(c);
        pthread_join(srv, NULL);
        return -1;
    }
    printf("client: write PING ok\n");

    char buf[64];
    ssize_t n = read(c, buf, sizeof(buf) - 1);
    if (n != (ssize_t)(sizeof(MSG_PONG) - 1)) {
        printf("client: read got %zd want %zu errno=%d\n",
                n, sizeof(MSG_PONG) - 1, errno);
        close(c);
        pthread_join(srv, NULL);
        return -1;
    }
    buf[n] = '\0';
    if (memcmp(buf, MSG_PONG, sizeof(MSG_PONG) - 1) != 0) {
        printf("client: read got '%s' want '%s'\n", buf, MSG_PONG);
        close(c);
        pthread_join(srv, NULL);
        return -1;
    }
    printf("client: read PONG (%zd bytes byte-accurate) ok\n", n);

    /* SO_PEERCRED is the accept side's to ask: what the kernel holds for the
     * client's end is the client itself (SYS_srv_peer rejects it by direction). */
    {
        struct {
            int          pid;
            unsigned int uid;
            unsigned int gid;
        } cred = {0};
        socklen_t credlen = sizeof(cred);
        int r = getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &credlen);
        if (r == 0) {
            printf("client: getsockopt(SO_PEERCRED) UNEXPECTEDLY "
                    "succeeded on client-side fd\n");
            close(c);
            pthread_join(srv, NULL);
            return -1;
        }
        if (errno != ENOPROTOOPT) {
            printf("client: getsockopt(SO_PEERCRED) wrong errno=%d "
                    "(want ENOPROTOOPT on the client's end)\n", errno);
            close(c);
            pthread_join(srv, NULL);
            return -1;
        }
        printf("client: SO_PEERCRED on the client's end is ENOPROTOOPT ok\n");
    }

    int stdio_rc = stdio_over_socket(c);   /* closes c */
    if (stdio_rc != 0) {
        /* Do NOT join: on a libc whose fclose() leaves the connection open the
         * server thread is blocked in read(), and the join never returns. The
         * failure would then arrive as joey's reap deadline with no line. */
        printf("pouch-hello-sockets: FAIL stdio over socket\n");
        fflush(stdout);
        _exit(1);
    }
    pthread_join(srv, NULL);
    pthread_barrier_destroy(&g_ready);
    if (!g_server_ok) {
        printf("test: server thread reported failure\n");
        return -1;
    }

    /* Every descriptor this test took must be back: the listener, the accepted end
     * and the client's, which was closed through its FILE. */
    const int free_after = lowest_free();
    if (free_after != free_before) {
        printf("test: a descriptor stayed open: %d was the lowest free, now %d\n",
               free_before, free_after);
        return -1;
    }
    printf("test: the lowest free descriptor is %d again ok\n", free_after);
    return 0;
}

/* ---------- one listener for the legs that follow ---------- */

/* The boot's registry has sixteen names, and closing a listener gives none back: a name
 * is its poster's until that exits, and is never free for another. So these legs share one. */
#define LEGS_PATH "/srv/pouch-hello-intr"

static int legs_listener(struct sockaddr_un *addr)
{
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    memcpy(addr->sun_path, LEGS_PATH, sizeof(LEGS_PATH));
    if (s < 0 || bind(s, (struct sockaddr *)addr, sizeof(*addr)) != 0 || listen(s, 1) != 0) {
        printf("test: the legs' listener errno=%d\n", errno);
        return -1;
    }
    return s;
}

/* ---------- a caught note in accept and in a byte-stream read ---------- */

#define INTR_DEADLINE_MS 20000LL

static volatile sig_atomic_t g_intr_caught;

static void intr_handler(int sig)
{
    (void)sig;
    g_intr_caught++;
}

static long long intr_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

/* Main reads this while running, and no third thread exists, so a sleeping row is the
 * waiter's. */
static int intr_waiter_asleep(void)
{
    char path[32], buf[512];
    snprintf(path, sizeof path, "/proc/%d/sched", (int)getpid());
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return strstr(buf, " SLP\n") != NULL;
}

/* Post each second until the waiter writes one byte on `from`, by the deadline. A post
 * that beat the wait ran the handler early and left the wait standing. Undirected, the
 * post finds the waiter because main has the note blocked; directed, it names the
 * thread. */
static int intr_post_until_byte(pthread_t w, int directed, int from, long long deadline)
{
    int seen = 0;
    while (intr_now_ms() < deadline && seen < 2) {
        seen = intr_waiter_asleep() ? seen + 1 : 0;
        usleep(5000);
    }
    if (seen < 2) return -1;
    for (;;) {
        if (directed) pthread_kill(w, SIGUSR1);
        else kill(getpid(), SIGUSR1);
        struct pollfd pf = { from, POLLIN, 0 };
        long long left = deadline - intr_now_ms();
        if (left <= 0) return -1;
        int r = poll(&pf, 1, left < 1000 ? (int)left : 1000);
        if (r > 0) {
            char c;
            return read(from, &c, 1) == 1 ? 0 : -1;
        }
        if (r < 0 && errno != EINTR) return -1;
    }
}

struct intr_waiter {
    int fd;              /* the listener, or the connected socket */
    int said;            /* one byte here on seeing EINTR, or on giving up */
    volatile int rc;     /* -1 while it runs, then 0 or the step that went wrong */
};

static void *intr_gives_up(struct intr_waiter *w, int rc)
{
    w->rc = rc;
    (void)write(w->said, "X", 1);
    return NULL;
}

/* A waiter still in its wait cannot be joined, so this does not return. */
static int intr_stuck(const char *what, const struct intr_waiter *w)
{
    printf("test: note-intr: %s (waiter rc=%d)\n", what, w->rc);
    fflush(stdout);
    _exit(1);
}

/* A new thread starts with its creator's mask, and main has the note blocked. */
static void intr_open_mask(void)
{
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
}

static void *intr_accept_waiter(void *arg)
{
    struct intr_waiter *w = arg;
    intr_open_mask();
    int r = accept(w->fd, NULL, NULL);
    if (!(r == -1 && errno == EINTR && g_intr_caught >= 1)) return intr_gives_up(w, 40);
    (void)write(w->said, "E", 1);
    do {
        r = accept(w->fd, NULL, NULL);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return intr_gives_up(w, 41);
    char b = 0;
    w->rc = read(r, &b, 1) == 1 && b == 'A' ? 0 : 42;
    close(r);
    return NULL;
}

static void *intr_recv_waiter(void *arg)
{
    struct intr_waiter *w = arg;
    intr_open_mask();
    char b = 0;
    ssize_t n = recv(w->fd, &b, 1, 0);
    if (!(n == -1 && errno == EINTR && g_intr_caught >= 1)) return intr_gives_up(w, 43);
    (void)write(w->said, "E", 1);
    do {
        n = recv(w->fd, &b, 1, 0);
    } while (n < 0 && errno == EINTR);
    w->rc = n == 1 && b == 'B' ? 0 : 44;
    return NULL;
}

/* The waiter catches the note with no SA_RESTART, sees EINTR, says so, and then finishes
 * the same call, because the interrupted call must have left the service and the
 * connection whole. It is a thread because Pouch has no fork, and because a second Proc
 * may not dial this one's service. A kernel that does not unwind these waits leaves it
 * asleep, and main reports that at the deadline. */
static int test_note_intr(int s, const struct sockaddr_un *addr)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = intr_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("test: note-intr: sigaction errno=%d\n", errno);
        return 1;
    }
    int said[2];
    if (pipe(said) != 0) {
        printf("test: note-intr: pipe errno=%d\n", errno);
        return 1;
    }
    sigset_t usr1, old;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &usr1, &old) != 0) {
        printf("test: note-intr: mask failed\n");
        return 1;
    }

    /* accept: the waiter blocks in the open of the service. The post names no thread. */
    struct intr_waiter w = { s, said[1], -1 };
    pthread_t t;
    if (pthread_create(&t, NULL, intr_accept_waiter, &w) != 0) {
        printf("test: note-intr: pthread_create failed\n");
        return 1;
    }
    if (intr_post_until_byte(t, 0, said[0], intr_now_ms() + INTR_DEADLINE_MS) != 0) {
        return intr_stuck("accept not interrupted", &w);
    }
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0 || connect(c, (const struct sockaddr *)addr, sizeof(*addr)) != 0 ||
        write(c, "A", 1) != 1) {
        printf("test: note-intr: connect after EINTR errno=%d\n", errno);
        return intr_stuck("no connection for the waiter", &w);
    }
    pthread_join(t, NULL);
    close(c);
    if (w.rc != 0) {
        printf("test: note-intr: accept waiter rc=%d\n", w.rc);
        return 1;
    }
    printf("test: accept reads EINTR, and the next accept takes the connection\n");

    /* recv: the waiter blocks reading its connected socket. The post names it. */
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0 || connect(c, (const struct sockaddr *)addr, sizeof(*addr)) != 0) {
        printf("test: note-intr: connect for recv errno=%d\n", errno);
        return 1;
    }
    int conn = accept(s, NULL, NULL);
    if (conn < 0) {
        printf("test: note-intr: accept for recv errno=%d\n", errno);
        return 1;
    }
    g_intr_caught = 0;
    w.fd = c;
    w.rc = -1;
    if (pthread_create(&t, NULL, intr_recv_waiter, &w) != 0) {
        printf("test: note-intr: pthread_create failed\n");
        return 1;
    }
    if (intr_post_until_byte(t, 1, said[0], intr_now_ms() + INTR_DEADLINE_MS) != 0) {
        return intr_stuck("recv not interrupted", &w);
    }
    if (write(conn, "B", 1) != 1) {
        printf("test: note-intr: write errno=%d\n", errno);
        return intr_stuck("no byte for the waiter", &w);
    }
    pthread_join(t, NULL);
    if (w.rc != 0) {
        printf("test: note-intr: recv waiter rc=%d\n", w.rc);
        return 1;
    }
    printf("test: recv reads EINTR, and the next recv takes the byte\n");

    /* Unblocked under the handler, so a post still queued ends here and not in the
     * default. */
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    sa.sa_handler = SIG_DFL;
    sigaction(SIGUSR1, &sa, NULL);
    close(conn);
    close(c);
    close(said[0]);
    close(said[1]);
    return 0;
}

/* ---------- recv on an accepted connection ---------- */

/* A short header first, and the body after it, as every length-prefixed protocol reads.
 * A connection is bytes with no messages, so what the first recv does not take waits for
 * the second. The accepted end is the kernel's own descriptor and stats as a socket, as
 * an end of a pair does, and only a pair of packets may drop the rest. Everything has
 * arrived before the first recv: a rest that came later would hide a dropped one. */
static int test_recv_in_parts(int s, const struct sockaddr_un *addr)
{
    static const char sent[] = "HDR4the body after it";
    enum { ALL = sizeof(sent) - 1, HEAD = 4 };
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c < 0 || connect(c, (const struct sockaddr *)addr, sizeof(*addr)) != 0) {
        printf("test: recv-parts: connect errno=%d\n", errno);
        return 1;
    }
    int conn = accept(s, NULL, NULL);
    if (conn < 0 || write(c, sent, ALL) != ALL) {
        printf("test: recv-parts: accept or write errno=%d\n", errno);
        return 1;
    }
    int type = -1;
    socklen_t len = sizeof(type);
    if (getsockopt(conn, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_STREAM) {
        printf("test: recv-parts: the accepted end reads as type %d errno=%d\n", type, errno);
        return 1;
    }
    char got[64];
    ssize_t n = recv(conn, got, HEAD, 0);
    if (n != HEAD || memcmp(got, sent, HEAD) != 0) {
        printf("test: recv-parts: the header gave %zd errno=%d\n", n, errno);
        return 1;
    }
    /* Asked before it is read: a recv for a rest that was dropped would wait for ever. */
    struct pollfd pf = { conn, POLLIN, 0 };
    int ready = poll(&pf, 1, 5000);
    if (ready != 1 || !(pf.revents & POLLIN)) {
        printf("test: recv-parts: nothing is left after the header (poll %d)\n", ready);
        return 1;
    }
    n = recv(conn, got, sizeof(got), 0);
    if (n != ALL - HEAD || memcmp(got, sent + HEAD, ALL - HEAD) != 0) {
        printf("test: recv-parts: the body gave %zd want %d errno=%d\n", n, ALL - HEAD, errno);
        return 1;
    }
    if (send(conn, "ok", 2, 0) != 2 || recv(c, got, sizeof(got), 0) != 2 ||
        memcmp(got, "ok", 2) != 0) {
        printf("test: recv-parts: the answer errno=%d\n", errno);
        return 1;
    }
    close(conn);
    close(c);
    printf("test: an accepted connection gives a header, and then the body\n");
    return 0;
}

/* ---------- a socket is a descriptor like any other ---------- */

#define NEED(cond, what) \
    do { \
        errno = 0; \
        if (!(cond)) { \
            printf("test: unix: %s (line %d) errno=%d\n", what, __LINE__, errno); \
            return -1; \
        } \
    } while (0)
#define SAYS(call, err) ((call) == -1 && errno == (err))

/* Sockets nobody is joined to yet: as many as the table holds, each its own; the
 * flags socket() was given; and what a call on another end answers. */
static int test_unix_fresh(void)
{
    enum { MANY = 40 };
    int f[MANY];
    struct stat st, other;
    const int low = lowest_free();
    for (int i = 0; i < MANY; i++) {
        NEED((f[i] = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0, "one of 40 sockets");
        NEED(fstat(f[i], &st) == 0 && S_ISSOCK(st.st_mode), "a socket's type");
    }
    NEED(fstat(f[0], &other) == 0 && other.st_ino != st.st_ino, "two sockets are two files");
    for (int i = 0; i < MANY; i++) NEED(close(f[i]) == 0, "close");
    NEED(lowest_free() == low, "40 sockets given back");

    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    NEED(s >= 0, "socket with flags");
    NEED(fcntl(s, F_GETFL) & O_NONBLOCK, "SOCK_NONBLOCK");
    NEED(fcntl(s, F_GETFD) == FD_CLOEXEC, "SOCK_CLOEXEC");
    char b = 0;
    struct { int pid; unsigned uid, gid; } cred;
    socklen_t n = sizeof cred;
    NEED(SAYS(read(s, &b, 1), ENOTCONN), "read of a socket nobody is joined to");
    NEED(SAYS(recv(s, &b, 1, 0), ENOTCONN), "recv of one");
    NEED(SAYS(write(s, &b, 1), ENOTCONN), "write to one");
    NEED(SAYS(send(s, &b, 1, MSG_NOSIGNAL), ENOTCONN), "send to one");
    NEED(SAYS(getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cred, &n), ENOTCONN), "SO_PEERCRED of one");
    NEED(SAYS(listen(s, 1), EINVAL), "listen before bind");
    NEED(SAYS(accept(s, NULL, NULL), EINVAL), "accept on no listener");
    close(s);
    printf("test: unix: 40 sockets, their flags and their refusals ok\n");
    return 0;
}

/* A listener that does not wait, and its two ends. */
static int test_unix_listener(int s, const struct sockaddr_un *addr)
{
    const int low = lowest_free();
    int on = -1;
    socklen_t n = sizeof on;
    struct pollfd p = { .fd = s, .events = POLLIN };
    NEED(getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, &on, &n) == 0 && on == 1, "SO_ACCEPTCONN of the listener");
    NEED(fcntl(s, F_SETFL, O_NONBLOCK) == 0 && (fcntl(s, F_GETFL) & O_NONBLOCK), "O_NONBLOCK on the listener");
    NEED(SAYS(accept(s, NULL, NULL), EAGAIN), "accept with no client");
    NEED(poll(&p, 1, 0) == 0, "poll of a listener with no client");

    /* A copy made before is a socket of its own: it connects, the first one stays. */
    int first = socket(AF_UNIX, SOCK_STREAM, 0), c = dup(first);
    NEED(first >= 0 && c >= 0, "socket and dup");
    NEED(connect(c, (const struct sockaddr *)addr, sizeof *addr) == 0, "connect of a copy");
    NEED(SAYS(connect(c, (const struct sockaddr *)addr, sizeof *addr), EISCONN), "connect twice");
    NEED(SAYS(write(first, "x", 1), ENOTCONN), "the socket it was copied from");
    close(first);
    p.revents = 0;
    NEED(poll(&p, 1, 10000) == 1 && p.revents == POLLIN, "poll of a listener with a client");
    fd_set r;
    struct timeval tv = { 10, 0 };
    FD_ZERO(&r);
    FD_SET(s, &r);
    NEED(select(s + 1, &r, NULL, NULL, &tv) == 1 && FD_ISSET(s, &r), "select of the listener");
    int a = accept4(s, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    NEED(a >= 0, "accept4");
    NEED((fcntl(a, F_GETFL) & O_NONBLOCK) && fcntl(a, F_GETFD) == FD_CLOEXEC, "accept4's flags");
    n = sizeof on;
    NEED(getsockopt(a, SOL_SOCKET, SO_ACCEPTCONN, &on, &n) == 0 && on == 0, "SO_ACCEPTCONN of a connection");
    char b[16] = { 0 };
    NEED(SAYS(read(a, b, 1), EAGAIN), "read with nothing there");

    char head[] = "head", body[] = "+body", got[2][5] = { { 0 } };
    struct iovec out[2] = { { head, 4 }, { body, 5 } }, in[2] = { { got[0], 4 }, { got[1], 5 } };
    struct msghdr m = { .msg_iov = out, .msg_iovlen = 2 };
    NEED(sendmsg(c, &m, MSG_NOSIGNAL) == 9, "sendmsg of two vectors");
    tv = (struct timeval){ 10, 0 };
    FD_ZERO(&r);
    FD_SET(a, &r);
    NEED(select(a + 1, &r, NULL, NULL, &tv) == 1 && FD_ISSET(a, &r), "select of a connection");
    m = (struct msghdr){ .msg_iov = in, .msg_iovlen = 2 };
    NEED(recvmsg(a, &m, 0) == 9 && !memcmp(got[0], "head", 4) && !memcmp(got[1], "+body", 5), "recvmsg into two");
    NEED(SAYS(shutdown(c, SHUT_WR), EOPNOTSUPP), "shutdown of the client's end");
    close(c);
    p = (struct pollfd){ .fd = a, .events = POLLIN };
    NEED(poll(&p, 1, 10000) == 1 && read(a, b, sizeof b) == 0, "end of file after the client's close");
    close(a);
    NEED(fcntl(s, F_SETFL, 0) == 0 && !(fcntl(s, F_GETFL) & O_NONBLOCK), "the listener waits again");
    NEED(lowest_free() == low, "every descriptor given back");
    printf("test: unix: a listener that does not wait, select, sendmsg ok\n");
    return 0;
}

int main(int argc, char **argv)
{
    /* CHILD (self-respawn, the fd_set guard leg). */
    if (argc >= 2 && !strcmp(argv[1], "xproc")) return xproc_child();

    if (argc >= 2 && !strcmp(argv[1], "fdsetoob")) {
        int s = fcntl(1, F_DUPFD, FD_SETSIZE);
        if (s < FD_SETSIZE) return 3;
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        return 0;                /* reached only if the guard is missing */
    }

    printf("pouch-hello-sockets: AF_UNIX SOCK_STREAM byte-mode /srv\n");

    if (test_family_refusals() != 0)     return 1;
    if (test_path_validation() != 0)     return 1;
    if (test_connect_nonexistent() != 0) return 1;
    if (test_round_trip() != 0)          return 1;
    if (test_cross_proc_gate() != 0)     return 1;
    if (test_fdset_guard() != 0)         return 1;
    struct sockaddr_un addr;
    int s = legs_listener(&addr);
    if (s < 0 || test_unix_fresh() != 0 || test_unix_listener(s, &addr) != 0) return 1;
    if (test_recv_in_parts(s, &addr) != 0 || test_note_intr(s, &addr) != 0) return 1;
    close(s);
    fflush(stdout);

    /* The census is what joey matches: a stale binary prints the old marker. */
    puts(POUCH_CENSUS_SOCKETS);
    return 0;
}

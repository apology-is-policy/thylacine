// /pouch-hello-poll — the polling pouch hello (Phase 6 sub-chunk 10).
//
// Closes POUCH-DESIGN.md §6.3 / §14 sub-chunk 10's exit criterion:
//   "POSIX poll / select work end-to-end against Thylacine pollable
//    objects (devpipe at v1.0)."
//
// First POSIX C program Thylacine runs that exercises:
//   - poll(2)    : musl's src/select/poll.c routed through SYS_POLL (=29)
//                  via the __NR_poll 29 entry the boundary-line patch adds.
//   - select(2)  : musl's src/select/select.c rewritten to translate
//                  fd_set <-> pollfd[] in userspace and call SYS_POLL.
//   - the same kernel poll primitive audited in P5-poll-a (see
//                  docs/reference/72-poll.md).
//
// Design: create a pipe pair via SYS_PIPE (musl's pipe(2) calls SYS_pipe2
// which the seam sentinels to ENOSYS — there is no native pipe-into-array
// shape on the kernel side, so we use inline asm to capture the kernel's
// rd-in-x0 / wr-in-x1 two-register return directly).
//
// Then four poll-shape probes:
//   1. poll the read end with timeout=100ms, no data       -> expect 0
//   2. write one byte to the write end, poll the read end  -> expect 1
//      (POLLIN set)
//   3. read the byte, build an fd_set, call select         -> expect 1
//      after re-writing the byte (POLLIN's fd_set re-set)
//   4. select(0, NULL, NULL, NULL, {0,0}) — the zero-timeout no-fds
//      portable-sleep edge case                            -> expect 0
//   5. ppoll / select / pselect with a HUGE timeout while a helper thread
//      writes the pipe ~50 ms later                        -> expect 1
//      (B-0 audit round 4 F12, pouch 0042: the ms conversion was
//      tv_sec * 1000 in signed long long, so tv_sec = 2^62 wrapped to a
//      0 ms timeout and returned 0 at once; pselect's microsecond carry
//      at TIME_MAX went negative and answered EINVAL)
//   6. select on the read end's copies at 64, 200 and FD_SETSIZE - 1, the
//      byte waiting                                        -> expect 3, all
//      set; the copy at 200 closed                         -> expect EBADF;
//      65 fds set                                          -> expect 65,
//      all set, and with one of them out                   -> expect 64
//      (pouch 0081: the count has no bound of its own)
//   7. a plain file in both sets                           -> expect 2;
//      a pipe's read end in both, its writer gone          -> expect 1, the
//      read bit alone (pouch 0075)
//   8. that read end in the write set alone, for 60 ms     -> expect 0, and
//      not before the 60 ms; with no timeout and a second pipe that a
//      thread writes to                                    -> expect 1, its bit
//
// fd 1 is the pipe joey relays to the boot-log UART. Output:
//   pouch-hello-poll: pipe rd=N wr=M
//   pouch-hello-poll: poll empty -> 0 (ok)
//   pouch-hello-poll: poll with byte -> 1 POLLIN (ok)
//   pouch-hello-poll: select with byte -> 1 rfds (ok)
//   pouch-hello-poll: select(0,...) zero-tv -> 0 (ok)
//   pouch-hello-poll: huge ppoll -> 1 (ok)
//   pouch-hello-poll: huge select -> 1 (ok)
//   pouch-hello-poll: huge pselect -> 1 (ok)
//   pouch-hello-poll: select past fd 64 -> 3 (ok)
//   pouch-hello-poll: select on 65 fds -> 65, on 64 -> 64 (ok)
//   pouch-hello-poll: select counts bits; a hang-up is not writable (ok)
//   pouch-hello-poll: select waits on past a hang-up (ok)
//   pouch-hello-poll: legs=...: exit 0
//
// Return non-zero on any failed assertion — joey treats it as a regression.

#define _GNU_SOURCE   // ppoll
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#include "pouch-census.h"

// SYS_PIPE = 8. No args. Returns:
//   rc <  0  -> error
//   rc >= 0  -> rd in x0, wr in x1.
// musl's pipe(2) speaks SYS_pipe2(fd_array, 0) which the pouch seam
// sentinels to ENOSYS — Thylacine's kernel doesn't write fd[2] from a
// user pointer; the registers ARE the return. Capture both directly.
static int sys_pipe_pair(int fds[2]) {
    register long x8 asm("x8") = 8;
    register long x0 asm("x0");
    register long x1 asm("x1");
    asm volatile ("svc 0"
                  : "=r"(x0), "=r"(x1)
                  : "r"(x8)
                  : "memory", "cc");
    if (x0 < 0) {
        errno = (int)-x0;
        return -1;
    }
    fds[0] = (int)x0;
    fds[1] = (int)x1;
    return 0;
}

// Leg 5's helper: write one byte to the pipe after a pause, so a poll with a
// huge timeout has something to END it -- a correct conversion waits for it,
// a wrapped one returns before it.
static int g_late_wr;
static void *late_writer(void *arg) {
    (void)arg;
    usleep(50 * 1000);
    const char byte = 'L';
    if (write(g_late_wr, &byte, 1) != 1) {
        printf("pouch-hello-poll: FAIL late write errno=%d\n", errno);
        fflush(stdout);
        _exit(20);
    }
    return NULL;
}

// Start the late writer; returns 0 or the failing leg's exit code.
static int late_start(pthread_t *t, int wr, int code) {
    g_late_wr = wr;
    if (pthread_create(t, NULL, late_writer, NULL) != 0) {
        printf("pouch-hello-poll: FAIL pthread_create\n");
        fflush(stdout);
        return code;
    }
    return 0;
}

// Join the writer and drain its byte; returns 0 or the failing leg's code.
static int late_finish(pthread_t t, int rd, int code) {
    char drain;
    pthread_join(t, NULL);
    if (read(rd, &drain, 1) != 1) {
        printf("pouch-hello-poll: FAIL late drain\n");
        fflush(stdout);
        return code;
    }
    return 0;
}

static void *write_late(void *fd) {
    usleep(50000);
    write(*(int *)fd, "x", 1);
    return NULL;
}

// Started as "pouch-hello-poll sleeper": a byte after each of ten sleeps of 50 ms. joey reads
// two of them and steps the wall clock back, which must not make the sleep under way longer.
static int sleeper(void) {
    for (int i = 0; i < 10; i++)
        if (usleep(50 * 1000) != 0 || write(1, "z", 1) != 1) return 21;
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "sleeper") == 0) return sleeper();
    int pipefd[2];
    if (sys_pipe_pair(pipefd) != 0) {
        printf("pouch-hello-poll: pipe failed: errno=%d\n", errno);
        fflush(stdout);
        return 1;
    }
    printf("pouch-hello-poll: pipe rd=%d wr=%d\n", pipefd[0], pipefd[1]);
    fflush(stdout);

    // 1. poll empty read end with a real (non-zero) timeout.
    //    Exercises tsleep + the per-pipe poll_waiter list. 50 ms is small
    //    enough to keep the boot-log latency budget but big enough that
    //    sub-ms host-timer jitter doesn't false-positive a wakeup.
    {
        struct pollfd p = { .fd = pipefd[0], .events = POLLIN, .revents = 0 };
        int rc = poll(&p, 1, 50);
        if (rc != 0 || p.revents != 0) {
            printf("pouch-hello-poll: FAIL poll-empty rc=%d revents=0x%x errno=%d\n",
                   rc, (unsigned)p.revents, errno);
            fflush(stdout);
            return 2;
        }
        printf("pouch-hello-poll: poll empty -> 0 (ok)\n");
        fflush(stdout);
    }

    // 2. write a byte, poll again with timeout=0 (the non-blocking
    //    fast-path arm — readiness sampled in the first scan, no sleep).
    {
        const char byte = 'P';
        if (write(pipefd[1], &byte, 1) != 1) {
            printf("pouch-hello-poll: FAIL write\n");
            fflush(stdout);
            return 3;
        }
        struct pollfd p = { .fd = pipefd[0], .events = POLLIN, .revents = 0 };
        int rc = poll(&p, 1, 0);
        if (rc != 1 || !(p.revents & POLLIN)) {
            printf("pouch-hello-poll: FAIL poll-byte rc=%d revents=0x%x\n",
                   rc, (unsigned)p.revents);
            fflush(stdout);
            return 4;
        }
        printf("pouch-hello-poll: poll with byte -> 1 POLLIN (ok)\n");
        fflush(stdout);
    }

    // 3. drain the byte, write another, exercise select() over the same
    //    pipe. select internally translates the fd_set to a pollfd[] of
    //    one entry, calls SYS_POLL, and translates revents back.
    {
        char drain;
        if (read(pipefd[0], &drain, 1) != 1) {
            printf("pouch-hello-poll: FAIL drain read\n");
            fflush(stdout);
            return 5;
        }
        const char byte = 'S';
        if (write(pipefd[1], &byte, 1) != 1) {
            printf("pouch-hello-poll: FAIL write 2\n");
            fflush(stdout);
            return 6;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(pipefd[0], &rfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };
        int rc = select(pipefd[0] + 1, &rfds, NULL, NULL, &tv);
        if (rc != 1 || !FD_ISSET(pipefd[0], &rfds)) {
            printf("pouch-hello-poll: FAIL select-byte rc=%d isset=%d\n",
                   rc, FD_ISSET(pipefd[0], &rfds));
            fflush(stdout);
            return 7;
        }
        printf("pouch-hello-poll: select with byte -> 1 rfds (ok)\n");
        fflush(stdout);
        // drain so close doesn't strand a byte.
        if (read(pipefd[0], &drain, 1) != 1) {
            printf("pouch-hello-poll: FAIL drain read 2\n");
            fflush(stdout);
            return 8;
        }
    }

    // 4. the zero-fds, zero-timeout edge case. POSIX says return 0
    //    immediately. The pouch select wrapper short-circuits before
    //    SYS_POLL (which itself rejects nfds=0). This proves the
    //    short-circuit arm.
    {
        struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };
        int rc = select(0, NULL, NULL, NULL, &tv);
        if (rc != 0) {
            printf("pouch-hello-poll: FAIL select(0,..., {0,0}) rc=%d errno=%d\n",
                   rc, errno);
            fflush(stdout);
            return 9;
        }
        printf("pouch-hello-poll: select(0,...) zero-tv -> 0 (ok)\n");
        fflush(stdout);
    }

    // 5. huge timeouts are long waits, not zero ones. Each call must still be
    //    parked when the helper's byte lands and report it.
    {
        pthread_t t;
        int rc;
        if ((rc = late_start(&t, pipefd[1], 10)) != 0) return rc;
        struct pollfd p = { .fd = pipefd[0], .events = POLLIN, .revents = 0 };
        struct timespec huge = { .tv_sec = (time_t)1 << 62, .tv_nsec = 0 };
        int pr = ppoll(&p, 1, &huge, NULL);
        if ((rc = late_finish(t, pipefd[0], 11)) != 0) return rc;
        if (pr != 1 || !(p.revents & POLLIN)) {
            printf("pouch-hello-poll: FAIL huge ppoll rc=%d revents=0x%x errno=%d\n",
                   pr, (unsigned)p.revents, errno);
            fflush(stdout);
            return 12;
        }
        printf("pouch-hello-poll: huge ppoll -> 1 (ok)\n");
        fflush(stdout);

        if ((rc = late_start(&t, pipefd[1], 13)) != 0) return rc;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(pipefd[0], &rfds);
        struct timeval htv = { .tv_sec = (time_t)1 << 62, .tv_usec = 0 };
        int sr = select(pipefd[0] + 1, &rfds, NULL, NULL, &htv);
        if ((rc = late_finish(t, pipefd[0], 14)) != 0) return rc;
        if (sr != 1 || !FD_ISSET(pipefd[0], &rfds)) {
            printf("pouch-hello-poll: FAIL huge select rc=%d errno=%d\n", sr, errno);
            fflush(stdout);
            return 15;
        }
        printf("pouch-hello-poll: huge select -> 1 (ok)\n");
        fflush(stdout);

        if ((rc = late_start(&t, pipefd[1], 16)) != 0) return rc;
        FD_ZERO(&rfds);
        FD_SET(pipefd[0], &rfds);
        // tv_nsec rounds up to a whole second's worth of microseconds: the
        // carry into a TIME_MAX tv_sec.
        struct timespec maxts = { .tv_sec = LONG_MAX, .tv_nsec = 999999999L };
        int psr = pselect(pipefd[0] + 1, &rfds, NULL, NULL, &maxts, NULL);
        if ((rc = late_finish(t, pipefd[0], 17)) != 0) return rc;
        if (psr != 1 || !FD_ISSET(pipefd[0], &rfds)) {
            printf("pouch-hello-poll: FAIL huge pselect rc=%d errno=%d\n", psr, errno);
            fflush(stdout);
            return 18;
        }
        printf("pouch-hello-poll: huge pselect -> 1 (ok)\n");
        fflush(stdout);
    }

    // 6. the set is read by number up to FD_SETSIZE and bounded by count.
    {
        const char byte = 'H';
        if (write(pipefd[1], &byte, 1) != 1) {
            printf("pouch-hello-poll: FAIL write 6\n");
            fflush(stdout);
            return 19;
        }
        static const int at[3] = { 64, 200, FD_SETSIZE - 1 };
        fd_set rfds;
        FD_ZERO(&rfds);
        for (int i = 0; i < 3; i++) {
            int got = fcntl(pipefd[0], F_DUPFD, at[i]);
            if (got != at[i]) {
                printf("pouch-hello-poll: FAIL copy at %d gave %d errno=%d\n", at[i], got, errno);
                fflush(stdout);
                return 20;
            }
            FD_SET(at[i], &rfds);
        }
        const fd_set asked = rfds;
        struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };
        int rc = select(FD_SETSIZE, &rfds, NULL, NULL, &tv);
        if (rc != 3 || memcmp(&rfds, &asked, sizeof rfds) != 0) {
            printf("pouch-hello-poll: FAIL select past fd 64 rc=%d errno=%d\n", rc, errno);
            fflush(stdout);
            return 21;
        }
        close(200);
        rfds = asked;
        errno = 0;
        rc = select(FD_SETSIZE, &rfds, NULL, NULL, &tv);
        if (rc != -1 || errno != EBADF || memcmp(&rfds, &asked, sizeof rfds) != 0) {
            printf("pouch-hello-poll: FAIL select with fd 200 closed rc=%d errno=%d\n", rc, errno);
            fflush(stdout);
            return 22;
        }
        close(FD_SETSIZE - 1);
        printf("pouch-hello-poll: select past fd 64 -> 3 (ok)\n");
        fflush(stdout);

        // 64 is still open: 65 copies in all, at 64 to 128.
        FD_ZERO(&rfds);
        FD_SET(64, &rfds);
        for (int fd = 65; fd <= 128; fd++) {
            if (fcntl(pipefd[0], F_DUPFD, fd) != fd) {
                printf("pouch-hello-poll: FAIL copy at %d errno=%d\n", fd, errno);
                fflush(stdout);
                return 23;
            }
            FD_SET(fd, &rfds);
        }
        const fd_set many = rfds;
        errno = 0;
        rc = select(129, &rfds, NULL, NULL, &tv);
        if (rc != 65 || memcmp(&rfds, &many, sizeof rfds) != 0) {
            printf("pouch-hello-poll: FAIL select on 65 fds rc=%d errno=%d\n", rc, errno);
            fflush(stdout);
            return 24;
        }
        FD_CLR(128, &rfds);
        rc = select(129, &rfds, NULL, NULL, &tv);
        if (rc != 64 || !FD_ISSET(127, &rfds) || FD_ISSET(128, &rfds)) {
            printf("pouch-hello-poll: FAIL select on 64 fds rc=%d errno=%d\n", rc, errno);
            fflush(stdout);
            return 25;
        }
        for (int fd = 64; fd <= 128; fd++) close(fd);
        char drain;
        if (read(pipefd[0], &drain, 1) != 1) {
            printf("pouch-hello-poll: FAIL drain read 6\n");
            fflush(stdout);
            return 26;
        }
        printf("pouch-hello-poll: select on 65 fds -> 65, on 64 -> 64 (ok)\n");
        fflush(stdout);
    }

    // 7. what select answers: bits, and a hang-up in the read set alone.
    {
        int file = open("/ctl/memory", O_RDONLY);
        if (file < 0 || file >= FD_SETSIZE) {
            printf("pouch-hello-poll: FAIL open /ctl/memory gave %d errno=%d\n", file, errno);
            fflush(stdout);
            return 27;
        }
        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_SET(file, &rfds);
        FD_SET(file, &wfds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };
        int rc = select(file + 1, &rfds, &wfds, NULL, &tv);
        if (rc != 2 || !FD_ISSET(file, &rfds) || !FD_ISSET(file, &wfds)) {
            printf("pouch-hello-poll: FAIL a file ready both ways gave rc=%d r=%d w=%d\n",
                   rc, !!FD_ISSET(file, &rfds), !!FD_ISSET(file, &wfds));
            fflush(stdout);
            return 28;
        }
        close(file);

        int gone[2];
        if (sys_pipe_pair(gone) != 0) {
            printf("pouch-hello-poll: FAIL second pipe errno=%d\n", errno);
            fflush(stdout);
            return 29;
        }
        close(gone[1]);
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_SET(gone[0], &rfds);
        FD_SET(gone[0], &wfds);
        rc = select(gone[0] + 1, &rfds, &wfds, NULL, &tv);
        if (rc != 1 || !FD_ISSET(gone[0], &rfds) || FD_ISSET(gone[0], &wfds)) {
            printf("pouch-hello-poll: FAIL a hung-up pipe gave rc=%d r=%d w=%d\n",
                   rc, !!FD_ISSET(gone[0], &rfds), !!FD_ISSET(gone[0], &wfds));
            fflush(stdout);
            return 30;
        }
        printf("pouch-hello-poll: select counts bits; a hang-up is not writable (ok)\n");
        fflush(stdout);

        // 8. 0 is the timeout's answer and not the hang-up's.
        struct timespec t0, t1;
        tv.tv_usec = 60000;
        FD_ZERO(&wfds);
        FD_SET(gone[0], &wfds);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        rc = select(gone[0] + 1, NULL, &wfds, NULL, &tv);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
        if (rc != 0 || FD_ISSET(gone[0], &wfds) || ms < 30) {
            printf("pouch-hello-poll: FAIL a hung-up pipe in the write set gave rc=%d w=%d after %ld ms\n",
                   rc, !!FD_ISSET(gone[0], &wfds), ms);
            fflush(stdout);
            return 31;
        }
        int late[2];
        pthread_t th;
        if (sys_pipe_pair(late) != 0 || pthread_create(&th, NULL, write_late, &late[1]) != 0) {
            printf("pouch-hello-poll: FAIL third pipe or its thread errno=%d\n", errno);
            fflush(stdout);
            return 32;
        }
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_SET(late[0], &rfds);
        FD_SET(gone[0], &wfds);
        rc = select((late[0] > gone[0] ? late[0] : gone[0]) + 1, &rfds, &wfds, NULL, NULL);
        pthread_join(th, NULL);
        if (rc != 1 || !FD_ISSET(late[0], &rfds) || FD_ISSET(gone[0], &wfds)) {
            printf("pouch-hello-poll: FAIL beside a hung-up pipe rc=%d r=%d w=%d\n",
                   rc, !!FD_ISSET(late[0], &rfds), !!FD_ISSET(gone[0], &wfds));
            fflush(stdout);
            return 33;
        }
        close(late[0]);
        close(late[1]);
        close(gone[0]);
        printf("pouch-hello-poll: select waits on past a hang-up (ok)\n");
        fflush(stdout);
    }

    // Don't close — pouch programs at v1.0 exit via SYS_EXITS, which
    // tears down the handle table. close(2) on the pipe ends would be
    // additional noise.

    // What joey matches: a stale binary prints an older line and cannot pass.
    puts(POUCH_CENSUS_POLL);
    fflush(stdout);
    return 0;
}

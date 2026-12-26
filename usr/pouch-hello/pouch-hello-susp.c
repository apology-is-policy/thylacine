// /pouch-hello-susp — the job-control vehicle: a POUCH (musl) program that can
// be stopped and resumed in a pts foreground group.
//
// Exists because the interactive suite had no leg that puts a POUCH program in
// a pts foreground process group and ^Zs it. pty-4.exp already drives the whole
// ladder (login -> ptyhost -> inner ut takes job control -> ^Z -> Stopped -> fg
// -> re-stop -> bg -> ^C), but its subject is `debug-child fgtick`, a NATIVE
// libthyla-rs program -- so no program whose dispositions the kernel reads from
// the Pouch note table is on the line. This program is that subject and nothing
// else. It installs no handler: the stop it takes is the kernel's default,
// applied when the key is posted.
//
// Output contract (the .exp matches on these, so they are ABI for the scenario):
//   SUSP-READY
//   SUSP-TICK <n> held     one line every 250 ms for as long as the program
//   SUSP-TICK <n> away     runs, n strictly increasing from 1: `held` while it
//                          holds the terminal, `away` while it does not
//   SUSP-NOTTY             fd 0 is no terminal of this session; exit status 2
//
// A LINE SAYS THE PROGRAM RUNS; `held` SAYS THE TERMINAL IS OURS. A ^Z typed
// while the shell has the terminal reaches the shell: the program runs on and
// the scenario waits for a stop that never comes. So a line says `held` only
// while this program leads a process group of its own and that group is the
// terminal's foreground group, and the scenario types its stop key after
// reading one. The group must be its own because a shell may place a job only
// after starting it. Until then the job is in the shell's group, which holds
// the terminal, so "my group is the foreground group" says nothing. Run it
// alone, never in a pipeline.
//
// The line is written whoever holds the terminal, because the shell takes the
// terminal back as soon as it hears of a stop. A program that wrote only while
// it held the terminal would fall silent then whether or not it was ever
// parked, and its silence would say nothing about the stop.
//
// `pouch-hello-susp ppoll` (tools/interactive/pty-susp-wait.exp) holds the stop back
// itself: it blocks SIGTSTP, waits until one is pending, and calls ppoll with an empty
// mask, which lets it in.
//   SUSP-MASKED            SIGTSTP is blocked, and the key may come
//   SUSP-HELD              it is pending, and the program still runs
//   SUSP-PAST <rc>         ppoll has answered: 0, at its deadline, after the resume
//
// `pouch-hello-susp suspend` (the same scenario) has a caught SIGUSR1 pending ahead of the
// stop, and lets both in with sigsuspend.
//   SUSP-MASKED, SUSP-HELD as above
//   SUSP-HANDLER           SIGUSR1's handler runs, after the resume
//   SUSP-PAST <rc>         sigsuspend has answered: -1
//
// THE COUNTER IS THE POINT, not decoration. Proving "^Z stopped it" needs a
// NEGATIVE assertion (no output while stopped), and a negative is satisfied by
// a fixture that broke for any other reason -- a crash, a failed spawn, a shell
// that never put it in the foreground. So the scenario brackets the negative
// with two positives: lines ADVANCE before the stop, are ABSENT during it, and
// ADVANCE AGAIN after fg. The number is what makes the third leg real: a replay
// of buffered pre-stop output would show OLD numbers, so the post-resume leg
// demands one strictly greater than the last seen before ^Z. Without the
// counter that leg passes on stale bytes.
//
// Two constraints inherited from pty-4.exp's design, which paid for them:
//
//   NO TERMINAL READ. Who may read the terminal is another subject (PTY-DESIGN
//   4.2; jc-probe's cat legs), and a read would stop this one from behind by
//   tty:ttin, not by the ^Z it is here for. It only ever WRITES, and asks who
//   holds the terminal (tcgetpgrp), which reads no input.
//
//   NEVER EXITS ON ITS OWN. A job with its own deadline races the stop window
//   from both sides -- wall clock keeps running while stopped, which is the
//   artifact that originally masked PTY-4e F2's re-stop leg. This runs until
//   killed.
//
// The sleep is a RE-ARMING loop rather than sleep(3). SIGCONT interrupts the
// nanosleep, and whether musl restarts it or returns EINTR with the remainder
// is a detail this must not depend on: retrying on EINTR is correct under
// either, so the vehicle cannot introduce a phantom that looks like a kernel
// resume bug.

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Slow enough that a human-scale expect window sees distinct ticks, fast enough
// that the scenario is not dominated by waiting.
#define TICK_NS (250 * 1000 * 1000L)

static void tick_sleep(void) {
    struct timespec req = { .tv_sec = 0, .tv_nsec = TICK_NS };
    struct timespec rem;
    while (nanosleep(&req, &rem) != 0) {
        if (errno != EINTR) return;
        req = rem;
    }
}

// A minute for the key, past the scenario's own limit, so that a program nobody
// drives does not stay.
#define HELD_TICKS_MAX 240
// The program goes on for this many ticks with the stop pending.
#define HOLD_TICKS     3

// Blocks SIGTSTP and `also` (0 for none), raises that one, and returns once a stop is
// pending behind it.
static int hold_a_stop(int also) {
    sigset_t held, pending;
    sigemptyset(&held);
    sigaddset(&held, SIGTSTP);
    if (also) sigaddset(&held, also);
    if (sigprocmask(SIG_BLOCK, &held, NULL) != 0) return 3;
    if (also && raise(also) != 0) return 3;
    printf("SUSP-MASKED\n");
    for (int n = 0;; n++) {
        if (sigpending(&pending) != 0 || n == HELD_TICKS_MAX) return 3;
        if (sigismember(&pending, SIGTSTP) == 1) break;
        tick_sleep();
    }
    for (int n = 0; n < HOLD_TICKS; n++) tick_sleep();
    printf("SUSP-HELD\n");
    return 0;
}

static void say_handler(int sig) {
    static const char word[] = "SUSP-HANDLER\n";
    (void)sig;
    (void)write(STDOUT_FILENO, word, sizeof(word) - 1);
}

static int stop_by_suspend(void) {
    struct sigaction act;
    memset(&act, 0, sizeof(act));
    act.sa_handler = say_handler;
    if (sigaction(SIGUSR1, &act, NULL) != 0) return 3;
    int bad = hold_a_stop(SIGUSR1);
    if (bad) return bad;
    sigset_t none;
    sigemptyset(&none);
    int r = sigsuspend(&none);
    bool ended = r == -1 && errno == EINTR;
    printf("SUSP-PAST %d\n", r);
    return ended ? 0 : 3;
}

static int stop_by_ppoll(void) {
    int bad = hold_a_stop(0);
    if (bad) return bad;
    sigset_t none;
    sigemptyset(&none);
    struct timespec limit = { .tv_sec = 4, .tv_nsec = 0 };
    int r = ppoll(NULL, 0, &limit, &none);
    printf("SUSP-PAST %d\n", r);
    return r == 0 ? 0 : 3;
}

int main(int argc, char **argv) {
    // Unbuffered: a stopped process must produce NO bytes, and stdio holding a
    // full buffer that flushes on resume would forge exactly the output the
    // scenario reads as "it never stopped".
    setvbuf(stdout, NULL, _IONBF, 0);

    if (argc > 1 && strcmp(argv[1], "ppoll") == 0) return stop_by_ppoll();
    if (argc > 1 && strcmp(argv[1], "suspend") == 0) return stop_by_suspend();

    printf("SUSP-READY\n");

    for (unsigned long n = 1;; n++) {
        pid_t fg = tcgetpgrp(STDIN_FILENO);
        if (fg < 0) {
            printf("SUSP-NOTTY\n");
            return 2;
        }
        pid_t own = getpgrp();
        printf("SUSP-TICK %lu %s\n", n, own == getpid() && fg == own ? "held" : "away");
        tick_sleep();
    }
}

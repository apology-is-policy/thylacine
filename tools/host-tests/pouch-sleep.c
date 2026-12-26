/* Pouch's sleeps and timed waits against a clock that the test holds in its hand. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
/* The guest's clock numbers: the host's differ. */
#undef CLOCK_REALTIME
#undef CLOCK_MONOTONIC
#undef CLOCK_THREAD_CPUTIME_ID
#undef TIMER_ABSTIME
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#define CLOCK_THREAD_CPUTIME_ID 3
#define TIMER_ABSTIME 1
#define clockid_t int
#define FUTEX_WAIT 0
#define FUTEX_PRIVATE 128

#define NS 1000000000LL
#define HOUR (3600 * NS)

/* The kernel: one counter, and a wall clock at a distance from it that a step changes. */
static long long counter, wall;
static int waits, clock_bad;
static long last_us;
/* What wait number i does: `run` of the time it was asked for goes by (-1: all of it), the wall
 * clock steps by `step`, and it answers `ret` (0 for all of it: -ETIMEDOUT). */
static struct { long long run, step; int ret; } plan[8];

static long sys_clock(int clk, struct timespec *out) {
 long long t = clk == CLOCK_REALTIME ? counter + wall : counter;
 if (clk != CLOCK_REALTIME && clk != CLOCK_MONOTONIC) { clock_bad++; return -EINVAL; }
 out->tv_sec = t / NS; out->tv_nsec = t % NS;
 return 0;
}
static long sys_wait(volatile void *addr, int val, long us) {
 int i = waits++ < 8 ? waits - 1 : 7;
 last_us = us;
 if (us > KERNEL_MAX_US) return -EINVAL;
 if (us >= 0 && *(volatile int *)addr != val) return 0;
 long long all = us * 1000LL, run = plan[i].run < 0 ? all : plan[i].run;
 if (us < 0) return 0;
 if (run > all) run = all;
 counter += run; wall += plan[i].step;
 return run == all && !plan[i].ret ? -ETIMEDOUT : plan[i].ret;
}
/* Every number the code under test asks for has to be the kernel's. */
static long sys(long n, long a, long b, long c) {
 if (n == KERNEL_SYS_CLOCK_GETTIME) return sys_clock((int)a, (struct timespec *)b);
 if (n == KERNEL_SYS_TORPOR_WAIT) return sys_wait((volatile void *)a, (int)b, c);
 return -ENOSYS;
}
#define PICK(a,b,c,d,n,...) n
#define __syscall(...) PICK(__VA_ARGS__,sc3,sc2,0,0)(__VA_ARGS__)
#define sc2(n,a,b) sys(n,(long)(a),(long)(b),0)
#define sc3(n,a,b,c) sys(n,(long)(a),(long)(b),(long)(c))
static int cp_waits, looks;                        /* the waits at which pthread_cancel ends the thread; its looks at the flag alone */
#define pthread_testcancel() ((void)looks++)
#define __syscall_cp(...) (cp_waits++, __syscall(__VA_ARGS__))
#define weak_alias(old, new) struct weak_alias_unused
#define __eintr_valid_flag dummy
static int __clock_gettime(clockid_t clk, struct timespec *ts) { return sys_clock(clk, ts) ? -1 : 0; }
#define __pthread_setcancelstate(a, b) ((void)(b))
#include "sleep-under-test.c"
#include "timedwait-under-test.c"

static int failures;
#define CASE(name, expr) do { int ok = (expr); printf("%s %s\n", ok ? "PASS" : "FAIL", name); failures += !ok; } while (0)
static long long t0;
static struct timespec rem;
static void reset(void) {
 counter = 5000 * NS + 123; cp_waits = looks = 0; wall = 1766700000 * NS; t0 = counter; waits = 0; clock_bad = 0; last_us = 0;
 for (int i = 0; i < 8; i++) { plan[i].run = -1; plan[i].step = 0; plan[i].ret = 0; }
 rem = (struct timespec){ -7, -7 };
 dummy = 1; /* a handler that interrupts is installed: an EINTR is passed on */
}
#define PLAN(i, r, s, e) (plan[i].run = (r), plan[i].step = (s), plan[i].ret = (e))
static long long gone(void) { return counter - t0; }
/* A wait asks for whole microseconds, rounded up. */
static int lasted(long long ns) { return gone() >= ns && gone() < ns + 2000; }
static int sleeps(int clk, int flags, long long s, long ns) {
 struct timespec req = { (time_t)s, ns };
 return __clock_nanosleep(clk, flags, &req, &rem);
}
/* What every caller of the timed wait does: again until the time is over or the word changed. */
static int waits_until(int clk, long long abs_ns, volatile int *word) {
 struct timespec at = { (time_t)(abs_ns / NS), abs_ns % NS };
 int e;
 do e = __timedwait(word, 0, clk, &at, 1); while (*word == 0 && (!e || e == EINTR) && waits < 100);
 return e;
}

int main(void) {
 volatile int word = 0;

 reset(); CASE("interval", sleeps(CLOCK_MONOTONIC, 0, 2, 500) == 0 && lasted(2 * NS + 500) && waits == 1);
 reset(); CASE("interval-carries", sleeps(CLOCK_MONOTONIC, 0, 1, NS - 1) == 0 && lasted(2 * NS - 1) && waits == 1);
 reset(); PLAN(0, NS / 4, -1000 * NS, 0);
 CASE("interval-wall-steps-back", sleeps(CLOCK_REALTIME, 0, 1, 0) == 0 && lasted(NS));
 reset(); PLAN(0, NS / 4, 1000 * NS, 0);
 CASE("interval-wall-steps-forward", sleeps(CLOCK_REALTIME, 0, 1, 0) == 0 && lasted(NS));
 reset(); PLAN(0, NS / 4, -1000 * NS, -EINTR);
 CASE("interval-interrupted", sleeps(CLOCK_REALTIME, 0, 1, 0) == EINTR && gone() == NS / 4 && rem.tv_sec == 0 && rem.tv_nsec == 3 * NS / 4);
 reset(); CASE("a-cancellation-point", sleeps(CLOCK_REALTIME, 0, 3 * 3600, 0) == 0 && waits > 3 && cp_waits == waits);
 reset(); CASE("a-sleep-that-is-over-looks-too", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1, 0) == 0 && looks == 1 && sleeps(CLOCK_MONOTONIC, 0, 0, 0) == 0 && looks == 2 && waits == 0);
 reset(); CASE("three-hours", sleeps(CLOCK_REALTIME, 0, 3 * 3600, 0) == 0 && lasted(3 * HOUR) && waits > 3);
 reset(); PLAN(3, 0, 0, -EINTR);
 CASE("for-ever", sleeps(CLOCK_REALTIME, 0, LONG_MAX, 999999999) == EINTR && waits == 4 && rem.tv_sec > 200LL * 365 * 86400);
 reset(); PLAN(0, NS, 1000 * NS, 0);
 CASE("time-of-day-steps-forward", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1766700000 + 5000 + 600, 0) == 0 && gone() == NS && waits == 1);
 reset(); PLAN(0, NS, -1000 * NS, 0);
 CASE("time-of-day-steps-back", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1766700000 + 5000 + 600, 0) == 0 && lasted(1600 * NS - 123));
 reset(); PLAN(0, NS, 0, -EINTR);
 CASE("time-of-day-interrupted", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1766700000 + 5000 + 600, 0) == EINTR && rem.tv_sec == -7);
 reset(); PLAN(3, 0, 0, -EINTR);
 CASE("time-of-day-for-ever", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, LONG_MAX, 0) == EINTR && waits == 4);
 /* The machine stands still for 500 s, and the kernel steps the clock by that: ten seconds into a wait of 600. */
 reset(); PLAN(0, 10 * NS, 500 * NS, 0);
 CASE("time-of-day-steps-within-a-chunk", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1766700000 + 5000 + 600, 0) == 0 && lasted(100 * NS - 123));
 reset(); PLAN(1, -1, 500 * NS, 0);
 CASE("time-of-day-after-a-stop", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1766700000 + 5000 + 600, 0) == 0 && gone() <= 120 * NS && waits == 2);
 reset(); PLAN(0, -1, -500 * NS, 0);
 CASE("time-of-day-set-back", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1766700000 + 5000 + 600, 0) == 0 && lasted(1100 * NS - 123) && waits == 19);
 reset(); CASE("long-interval-is-not-cut", sleeps(CLOCK_REALTIME, 0, 2400, 0) == 0 && lasted(2400 * NS) && waits == 1
  && sleeps(CLOCK_MONOTONIC, TIMER_ABSTIME, counter / NS + 2400, 0) == 0 && waits == 2);
 reset(); CASE("time-of-day-past", sleeps(CLOCK_REALTIME, TIMER_ABSTIME, 1, 0) == 0 && waits == 0);
 reset(); CASE("refused", sleeps(CLOCK_REALTIME, 0, -1, 0) == EINVAL && sleeps(CLOCK_REALTIME, TIMER_ABSTIME, LONG_MIN, 0) == EINVAL
  && sleeps(CLOCK_MONOTONIC, 0, 0, -1) == EINVAL && sleeps(CLOCK_MONOTONIC, 0, 0, NS) == EINVAL
  && sleeps(CLOCK_THREAD_CPUTIME_ID, 0, 1, 0) == EINVAL && sleeps(7, 0, 1, 0) == EINVAL && waits == 0 && clock_bad == 0);

 reset(); CASE("wait-short", waits_until(CLOCK_MONOTONIC, t0 + 2 * NS, &word) == ETIMEDOUT && lasted(2 * NS) && waits == 1);
 reset(); CASE("wait-over-an-hour", waits_until(CLOCK_MONOTONIC, t0 + 5 * HOUR / 2, &word) == ETIMEDOUT && lasted(5 * HOUR / 2) && waits == 3);
 reset(); CASE("wait-just-over-an-hour", waits_until(CLOCK_MONOTONIC, t0 + HOUR + NS / 2, &word) == ETIMEDOUT && lasted(HOUR + NS / 2) && waits == 2);
 reset(); CASE("wait-not-before-its-time", waits_until(CLOCK_MONOTONIC, t0 + 1500, &word) == ETIMEDOUT && gone() >= 1500 && waits == 1);
 reset(); CASE("wait-past", waits_until(CLOCK_MONOTONIC, t0 - NS, &word) == ETIMEDOUT && waits == 0);
 reset(); PLAN(0, NS, 0, -EINTR);
 { struct timespec at = { (time_t)(t0 / NS + 7200), 0 }; CASE("wait-interrupted", __timedwait(&word, 0, CLOCK_MONOTONIC, &at, 1) == EINTR && gone() == NS); }
 long long wall0 = 1766700000 * NS + 5000 * NS + 123;
 reset(); CASE("wall-wait-short", waits_until(CLOCK_REALTIME, wall0 + 59 * NS, &word) == ETIMEDOUT && lasted(59 * NS) && waits == 1);
 reset(); CASE("wall-wait-long", waits_until(CLOCK_REALTIME, wall0 + 3000 * NS + 5, &word) == ETIMEDOUT && gone() >= 3000 * NS + 5 && gone() < 3000 * NS + 5000 && waits == 51);
 reset(); PLAN(1, -1, 500 * NS, 0);
 CASE("wall-wait-after-a-stop", waits_until(CLOCK_REALTIME, wall0 + 600 * NS, &word) == ETIMEDOUT && gone() <= 120 * NS && waits == 2);
 /* The clock is set back while the last chunk runs: the wait goes on until the clock shows its time. */
 reset(); PLAN(0, -1, -500 * NS, 0);
 CASE("wall-wait-set-back", waits_until(CLOCK_REALTIME, wall0 + 30 * NS, &word) == ETIMEDOUT && lasted(530 * NS) && waits == 10);
 reset(); PLAN(2, -1, -HOUR, 0);
 CASE("wall-wait-set-back-late", waits_until(CLOCK_REALTIME, wall0 + 150 * NS, &word) == ETIMEDOUT && lasted(HOUR + 150 * NS) && waits == 63);
 reset(); PLAN(0, -1, -NS / 4, 0);
 CASE("wall-wait-set-back-a-little", waits_until(CLOCK_REALTIME, wall0 + 30 * NS + NS / 2, &word) == ETIMEDOUT && lasted(30 * NS + 3 * NS / 4) && waits == 2);
 reset(); CASE("wait-before-the-epoch", waits_until(CLOCK_REALTIME, LONG_MIN / NS * NS, &word) == ETIMEDOUT && waits == 0
  && __timedwait(&word, 0, CLOCK_REALTIME, &(struct timespec){ LONG_MIN, 0 }, 1) == ETIMEDOUT
  && __timedwait(&word, 0, CLOCK_MONOTONIC, &(struct timespec){ LONG_MIN, 0 }, 1) == ETIMEDOUT && waits == 0);
 reset(); PLAN(0, NS, 0, -EINTR);
 { struct timespec at = { (time_t)(wall0 / NS + 7200), 0 }; CASE("wall-wait-interrupted", __timedwait(&word, 0, CLOCK_REALTIME, &at, 1) == EINTR && gone() == NS); }
 reset(); CASE("long-wait-is-not-cut", waits_until(CLOCK_MONOTONIC, t0 + 2400 * NS, &word) == ETIMEDOUT && lasted(2400 * NS) && waits == 1);
 reset(); CASE("wait-without-end", __timedwait(&word, 0, CLOCK_MONOTONIC, 0, 1) == 0 && last_us == -1);
 reset(); word = 1; CASE("wait-word-changed", waits_until(CLOCK_MONOTONIC, t0 + 2 * HOUR, &word) == 0 && waits == 1 && gone() == 0);
 return failures ? 1 : 0;
}

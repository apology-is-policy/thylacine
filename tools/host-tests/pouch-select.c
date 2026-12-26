// Pouch's select, pselect, poll and ppoll over a scripted kernel with a clock of its own
// (tools/test-pouch-select.py). A descriptor says `bits` from `at` ms on; a signal is caught at `intr`.
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

int pouch_select(int n, fd_set *restrict r, fd_set *restrict w, fd_set *restrict e, struct timeval *restrict tv);
int pouch_pselect(int n, fd_set *restrict r, fd_set *restrict w, fd_set *restrict e, const struct timespec *restrict ts,
                  const sigset_t *restrict mask);
int pouch_poll(struct pollfd *p, nfds_t n, int ms);
int pouch_ppoll(struct pollfd *p, nfds_t n, const struct timespec *to, const sigset_t *mask);
long harness_call(long nr, long a, long b, long c, long d, long e);

#define DAY 86400000LL
#define MASK 0x181L   // what the thread has blocked, as the kernel counts it
static struct { int fd; long long at; short bits; } said[4];
static int nsaid, rounds;
static long long clock_ms, intr;
static long mask = MASK, under;   // and the mask of the last wait, 0 for SYS_POLL
static const char *leg;

static void bad(const char *what, long long got, long long want)
{
	printf("FAIL %s: %s is %lld, not %lld\n", leg, what, got, want);
	exit(1);
}
#define IS(got, want) do { long long g_ = (got), w_ = (want); if (g_ != w_) bad(#got, g_, w_); } while (0)

int harness_clock(clockid_t id, struct timespec *ts)
{
	IS(id, CLOCK_MONOTONIC);
	ts->tv_sec = 7 + (clock_ms + 990) / 1000;
	ts->tv_nsec = (clock_ms + 990) % 1000 * 1000000L;
	return 0;
}

static int kernel_poll(struct pollfd *k, nfds_t n, long long ms)
{
	if (++rounds > 9) bad("rounds without an end", rounds, 9);
	IS(k == 0, n == 0);
	const long long never = LLONG_MAX, end = ms < 0 ? never : clock_ms + ms;
	for (;;) {
		int hits = 0;
		long long next = end;
		for (nfds_t i = 0; i < n; i++) {
			k[i].revents = 0;
			for (int s = 0; s < nsaid; s++) {
				if (said[s].fd != k[i].fd) continue;
				if (said[s].at <= clock_ms)
					k[i].revents = said[s].bits & (k[i].events | POLLERR | POLLHUP | POLLNVAL);
				else if (said[s].at < next)
					next = said[s].at;
			}
			if (k[i].fd < 0) k[i].revents = POLLNVAL;
			hits += k[i].revents != 0;
		}
		if (hits) return hits;
		if (intr && clock_ms >= intr) { errno = EINTR; return -1; }
		if (clock_ms >= end) return 0;
		if (intr && intr < next) next = intr;
		if (next == never) bad("asleep for good", 1, 0);
		clock_ms = next;
	}
}

long harness_call(long nr, long a, long b, long c, long d, long e)
{
	if (nr == SYS_note_mask) {
		long old = mask;
		if (b) *(uint64_t *)b = (uint64_t)old;
		mask = a;
		return old;
	}
	IS(mask, MASK);   // no wait begins with notes held back that the program has not
	if (nr == SYS_poll) {
		IS(c, (int)c);
		under = 0;
		return kernel_poll((struct pollfd *)a, (nfds_t)b, c);
	}
	IS(nr, SYS_note_wait); IS(a, 2);
	under = b;
	return kernel_poll((struct pollfd *)c, (nfds_t)e, d < 0 ? -1 : d / 1000000 + (d % 1000000 != 0));
}
uint64_t __pouch_note_mask_hold(void) { uint64_t old = (uint64_t)mask; mask = 0x3af; return old; }
uint64_t __pouch_sigset_to_note(const sigset_t *s) { return sigismember(s, SIGINT) ? 1 : 0x20; }

static fd_set r, w, e;
static int has(int fd, const fd_set *s) { return FD_ISSET(fd, s) != 0; }
static void begin(const char *name)
{
	leg = name;
	nsaid = rounds = errno = 0;
	clock_ms = intr = under = 0;
	FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&e);
}
static void says(int fd, long long at, short bits) { said[nsaid].fd = fd; said[nsaid].at = at; said[nsaid++].bits = bits; }
static int call(long long ms)
{
	struct timeval tv = { ms / 1000, ms % 1000 * 1000 };
	return pouch_select(40, &r, &w, &e, ms < 0 ? 0 : &tv);
}
static struct timespec ts_of(long long ms) { struct timespec t = { ms / 1000, ms % 1000 * 1000000 }; return t; }
static int wait_for(struct pollfd *p, nfds_t n, struct timespec t, const sigset_t *m) { return pouch_ppoll(p, n, &t, m); }
static int bits(const fd_set *s) { int c = 0; for (int i = 0; i < 64; i++) c += has(i, s); return c; }

int main(void)
{
	begin("both ways");
	FD_SET(3, &r); FD_SET(3, &w); FD_SET(6, &r);
	says(3, 0, POLLIN | POLLOUT);
	IS(call(-1), 2);
	IS(has(3, &r) && has(3, &w), 1); IS(bits(&r) + bits(&w) + bits(&e), 2);

	begin("an error is both");
	FD_SET(3, &r); FD_SET(4, &w); FD_SET(5, &e);
	says(3, 0, POLLERR); says(4, 0, POLLERR); says(5, 5, POLLPRI);
	IS(call(-1), 2);
	IS(has(3, &r) && has(4, &w), 1); IS(bits(&e), 0);

	begin("an exception");
	FD_SET(5, &e); says(5, 5, POLLPRI);
	IS(call(-1), 1); IS(has(5, &e), 1); IS(clock_ms, 5);

	begin("a hang-up is read");
	FD_SET(3, &r); FD_SET(3, &w); says(3, 0, POLLHUP);
	IS(call(-1), 1); IS(has(3, &r), 1); IS(bits(&w), 0);

	begin("a writer waits past a hang-up");
	FD_SET(4, &w); FD_SET(5, &r); says(4, 0, POLLHUP); says(5, 30, POLLIN);
	IS(call(-1), 1); IS(has(5, &r), 1); IS(bits(&w), 0); IS(clock_ms, 30);

	begin("and no longer than it asked");
	FD_SET(4, &w); FD_SET(5, &r); says(4, 13, POLLHUP); says(5, 300, POLLIN);
	IS(call(20), 0); IS(bits(&r) + bits(&w), 0); IS(clock_ms, 20);

	begin("nor at all");
	FD_SET(4, &w); FD_SET(5, &r); says(4, 0, POLLHUP); says(5, 300, POLLIN);
	IS(call(0), 0); IS(bits(&r) + bits(&w), 0); IS(clock_ms, 0);

	begin("alone, it sleeps the time");
	FD_SET(4, &w); says(4, 0, POLLHUP);
	IS(call(1200), 0); IS(bits(&w), 0); IS(clock_ms, 1200);

	begin("a timeout clears");
	FD_SET(3, &r); FD_SET(4, &w); FD_SET(5, &e);
	IS(call(10), 0); IS(bits(&r) + bits(&w) + bits(&e), 0);

	begin("a signal");
	FD_SET(5, &r); intr = 3;
	IS(call(-1), -1); IS(errno, EINTR); IS(has(5, &r), 1);

	begin("a signal past a hang-up");
	FD_SET(4, &w); FD_SET(5, &r); FD_SET(6, &e); says(4, 0, POLLHUP); says(5, 30, POLLIN); intr = 3;
	IS(call(-1), -1); IS(errno, EINTR);
	IS(has(4, &w) && has(5, &r) && has(6, &e), 1); IS(bits(&r) + bits(&w) + bits(&e), 3);
	intr = 0;
	IS(call(-1), 1); IS(has(5, &r), 1); IS(clock_ms, 30);

	begin("a closed one");
	FD_SET(5, &r); FD_SET(6, &r); says(5, 0, POLLIN); says(6, 0, POLLNVAL);
	IS(call(-1), -1); IS(errno, EBADF); IS(bits(&r), 2);

	begin("one closed past a hang-up");
	FD_SET(4, &w); FD_SET(5, &r); says(4, 0, POLLHUP); says(5, 9, POLLNVAL);
	IS(call(-1), -1); IS(errno, EBADF); IS(has(4, &w) && has(5, &r), 1);

	begin("every number at once");
	for (int fd = 0; fd < FD_SETSIZE; fd++) FD_SET(fd, &r);
	says(0, 9, POLLIN); says(FD_SETSIZE - 1, 9, POLLIN);
	IS(pouch_select(FD_SETSIZE, &r, 0, 0, 0), 2); IS(clock_ms, 9);
	IS(has(0, &r) && has(FD_SETSIZE - 1, &r), 1);
	for (int fd = 1; fd < FD_SETSIZE - 1; fd++) IS(has(fd, &r), 0);

	begin("a set as long as it needs");
	int whole = 128;   /* a whole number of words, whatever a word is */
	for (int fd = 0; fd < FD_SETSIZE; fd++) FD_SET(fd, &r);
	says(70, 0, POLLIN);
	IS(pouch_select(whole, &r, 0, 0, 0), 1); IS(has(70, &r), 1);
	for (int fd = 0; fd < FD_SETSIZE; fd++) if (fd != 70) IS(has(fd, &r), fd >= whole);

	begin("nothing asked");
	IS(call(15), 0); IS(clock_ms, 15); IS(rounds, 1);

	// Longer than the int of milliseconds that SYS_POLL takes.
	sigset_t set;
	sigemptyset(&set); sigaddset(&set, SIGINT);
	begin("thirty days");
	FD_SET(5, &r); says(5, 29 * DAY, POLLIN);
	IS(call(30 * DAY), 1); IS(clock_ms, 29 * DAY); IS(rounds, 1); IS(under, MASK); IS(mask, MASK);
	begin("thirty days and nothing");
	FD_SET(5, &r);
	IS(call(30 * DAY), 0); IS(bits(&r), 0); IS(clock_ms, 30 * DAY); IS(mask, MASK);
	begin("thirty days of sleep");
	IS(call(30 * DAY), 0); IS(clock_ms, 30 * DAY); IS(rounds, 1);
	begin("thirty days past a hang-up");
	FD_SET(4, &w); FD_SET(5, &r); says(4, DAY, POLLHUP);
	IS(call(30 * DAY), 0); IS(clock_ms, 30 * DAY); IS(rounds, 2);
	begin("for ever past a hang-up");
	FD_SET(4, &w); FD_SET(5, &r); says(4, DAY, POLLHUP); says(5, 4000 * DAY, POLLIN);
	struct timeval ever = { LONG_MAX, 999999 };
	IS(pouch_select(40, &r, &w, 0, &ever), 1); IS(clock_ms, 4000 * DAY); IS(under, MASK);
	begin("thirty days under a mask");
	FD_SET(5, &r);
	struct timespec t = ts_of(30 * DAY);
	IS(pouch_pselect(40, &r, 0, 0, &t, &set), 0); IS(clock_ms, 30 * DAY); IS(under, 1); IS(mask, MASK);
	begin("thirty days without a mask");
	FD_SET(5, &r);
	IS(pouch_pselect(40, &r, 0, 0, &t, 0), 0); IS(clock_ms, 30 * DAY); IS(under, MASK); IS(mask, MASK);
	begin("no end at all");
	FD_SET(5, &r); says(5, 4000 * DAY, POLLIN);
	IS(pouch_pselect(40, &r, 0, 0, 0, 0), 1); IS(clock_ms, 4000 * DAY); IS(under, 0);

	struct pollfd p[2] = { { .fd = 5, .events = POLLIN }, { .fd = -1, .events = POLLIN } };
	begin("ppoll, thirty days");
	IS(wait_for(p, 1, t, 0), 0); IS(clock_ms, 30 * DAY); IS(rounds, 1); IS(under, MASK); IS(mask, MASK);
	begin("ppoll, thirty days under a mask");
	IS(wait_for(p, 2, t, &set), 0); IS(clock_ms, 30 * DAY); IS(rounds, 1); IS(under, 1); IS(mask, MASK);
	begin("ppoll, for ever");
	says(5, 4000 * DAY, POLLIN);
	IS(wait_for(p, 1, (struct timespec){ LONG_MAX, 999999999 }, 0), 1); IS(clock_ms, 4000 * DAY);
	begin("ppoll, no end at all");
	says(5, 4000 * DAY, POLLIN);
	IS(pouch_ppoll(p, 2, 0, 0), 1); IS(clock_ms, 4000 * DAY); IS(under, 0);
	begin("ppoll, no end at all under a mask");
	says(5, 4000 * DAY, POLLIN);
	IS(pouch_ppoll(p, 2, 0, &set), 1); IS(clock_ms, 4000 * DAY); IS(under, 1);
	begin("ppoll, the longest that is SYS_POLL's");
	IS(wait_for(p, 1, ts_of(INT_MAX), 0), 0); IS(clock_ms, INT_MAX); IS(under, 0);
	begin("ppoll, and a nanosecond more");
	t = ts_of(INT_MAX); t.tv_nsec++;
	IS(wait_for(p, 1, t, 0), 0); IS(clock_ms, INT_MAX + 1LL); IS(under, MASK);
	begin("ppoll, less than a millisecond");
	IS(wait_for(p, 1, (struct timespec){ 0, 1 }, 0), 0); IS(clock_ms, 1);
	IS(wait_for(p, 1, (struct timespec){ 0, 0 }, 0), 0); IS(clock_ms, 1);
	begin("poll");
	IS(pouch_poll(p, 1, INT_MAX), 0); IS(clock_ms, INT_MAX); IS(under, 0);
	says(5, INT_MAX + DAY, POLLIN);
	IS(pouch_poll(p, 2, -7), 1); IS(clock_ms, INT_MAX + DAY); IS(p[0].revents, POLLIN); IS(p[1].revents, 0);
	IS(pouch_poll(0, 0, 20), 0); IS(clock_ms, INT_MAX + DAY + 20);

	begin("what is no time");
	static const struct timespec none[] = { { -1, 0 }, { 0, -1 }, { 0, 1000000000 }, { LONG_MIN, 0 } };
	for (int i = 0; i < 4; i++) {
		errno = 0; IS(pouch_ppoll(p, 1, &none[i], 0), -1); IS(errno, EINVAL);
		errno = 0; IS(pouch_pselect(1, 0, 0, 0, &none[i], 0), -1); IS(errno, EINVAL);
	}
	static struct timeval nor[] = { { -1, 0 }, { 0, -1 }, { 0, 1000000 }, { 0, INT_MAX } };
	for (int i = 0; i < 4; i++) { errno = 0; IS(pouch_select(1, 0, 0, 0, &nor[i]), -1); IS(errno, EINVAL); }
	IS(rounds, 0);

	puts("ALL OK");
	return 0;
}

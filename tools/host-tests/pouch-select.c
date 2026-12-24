// Pouch's select over a scripted poll and a clock of its own (tools/test-pouch-select.py).
// A descriptor says `bits` from `at` ms on; a signal is caught at `intr`.
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

int pouch_select(int n, fd_set *restrict r, fd_set *restrict w, fd_set *restrict e, struct timeval *restrict tv);

static struct { int fd; int at; short bits; } said[4];
static int nsaid, clock_ms, intr, rounds;
static const char *leg;

static void bad(const char *what, int got, int want)
{
	printf("FAIL %s: %s is %d, not %d\n", leg, what, got, want);
	exit(1);
}
#define IS(got, want) do { int g_ = (got); if (g_ != (want)) bad(#got, g_, (want)); } while (0)

int harness_clock(clockid_t id, struct timespec *ts)
{
	IS(id, CLOCK_MONOTONIC);
	ts->tv_sec = 7 + (clock_ms + 990) / 1000;
	ts->tv_nsec = (clock_ms + 990) % 1000 * 1000000L;
	return 0;
}

int __pouch_poll_wait(struct pollfd *k, nfds_t n, int ms, const sigset_t *mask)
{
	(void)mask;
	if (++rounds > 9) bad("rounds without an end", rounds, 9);
	IS(k == 0, n == 0);
	for (int end = ms < 0 ? 1000000 : clock_ms + ms;; clock_ms++) {
		int hits = 0;
		for (nfds_t i = 0; i < n; i++) {
			k[i].revents = 0;
			for (int s = 0; s < nsaid; s++)
				if (said[s].fd == k[i].fd && said[s].at <= clock_ms)
					k[i].revents = said[s].bits & (k[i].events | POLLERR | POLLHUP | POLLNVAL);
			hits += k[i].revents != 0;
		}
		if (hits) return hits;
		if (intr && clock_ms >= intr) { errno = EINTR; return -1; }
		if (clock_ms >= 1000000) bad("asleep for good", 1, 0);
		if (clock_ms >= end) return 0;
	}
}

static fd_set r, w, e;
static int has(int fd, const fd_set *s) { return FD_ISSET(fd, s) != 0; }
static void begin(const char *name)
{
	leg = name;
	nsaid = clock_ms = intr = rounds = errno = 0;
	FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&e);
}
static void says(int fd, int at, short bits) { said[nsaid].fd = fd; said[nsaid].at = at; said[nsaid++].bits = bits; }
static int call(int ms)
{
	struct timeval tv = { ms / 1000, ms % 1000 * 1000 };
	return pouch_select(40, &r, &w, &e, ms < 0 ? 0 : &tv);
}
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

	puts("ALL OK");
	return 0;
}

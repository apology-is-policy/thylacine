/* What the provers of internet sockets share (pouch-hello-dgram, pouch-hello-stream).
 *
 * A failed check is printed and counted and the run goes on, so one boot tells all of them.
 * The boot reads this output only after the exit, so it must fit in one pipe: a line a leg.
 * WHO is the program's name; it may set SELF, its own path. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SELF
#define SELF      "/bin/" WHO
#endif
#define LOOP      0x7f000001u
#define WAIT_MS   5000
#define STUCK_MS  60000    /* less than the boot gives any prover */
#define FAIL_SHOW 20

static volatile int finished;
static const char *volatile leg = "start";
static int fails;

static int ok(int good, const char *what, int line)
{
	int e = errno;
	if (!good && ++fails <= FAIL_SHOW)
		printf(WHO ": FAIL %s: %s (errno=%d, line %d)\n", leg, what, e, line);
	return good;
}
#define OK(cond, what)          ok((cond) != 0, what, __LINE__)
#define REFUSED(call, e, what)  ok((errno = 0, (long)(call) == -1 && errno == (e)), what, __LINE__)

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* A leg that waits for ever would hold the boot: it ends here, with its name. */
static void *watchdog(void *unused)
{
	(void)unused;
	long long end = now_ms() + STUCK_MS;
	while (!finished && now_ms() < end) usleep(100 * 1000);
	if (finished) return 0;
	printf(WHO ": FAIL %s: still waiting after %d s\n", leg, STUCK_MS / 1000);
	fflush(stdout);
	_exit(1);
}

static struct sockaddr_in at(unsigned ip, unsigned short net_port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = net_port };
	a.sin_addr.s_addr = htonl(ip);
	return a;
}

#define SA(a) ((struct sockaddr *)(a))

static int same(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
	return a->sin_family == b->sin_family && a->sin_port == b->sin_port &&
	       a->sin_addr.s_addr == b->sin_addr.s_addr;
}

static int name_of(int fd, struct sockaddr_in *me)
{
	socklen_t n = sizeof *me;
	memset(me, 0, sizeof *me);
	return getsockname(fd, SA(me), &n) == 0 && n == sizeof *me;
}

static int option(int fd, int name)
{
	int v = -1;
	socklen_t n = sizeof v;
	return getsockopt(fd, SOL_SOCKET, name, &v, &n) == 0 && n == sizeof v ? v : -1000 - errno;
}

struct leg {
	const char *name;
	void (*run)(void);
};

static int run_legs(const struct leg *legs, size_t count)
{
	pthread_t dog;
	int first = open(SELF, O_RDONLY);
	OK(first >= 0 && close(first) == 0, "the first free number");
	OK(pthread_create(&dog, 0, watchdog, 0) == 0, "watchdog");
	for (size_t i = 0; i < count; i++) {
		int before = fails;
		leg = legs[i].name;
		long long t0 = now_ms();
		legs[i].run();
		printf(WHO ": %s %s (%lld ms)\n", leg, fails == before ? "ok" : "FAILED",
		       now_ms() - t0);
		fflush(stdout);
	}
	leg = "end";
	int last = open(SELF, O_RDONLY);
	OK(last == first, "no descriptor was left open");
	close(last);
	finished = 1;
	pthread_join(dog, 0);
	if (fails) {
		printf(WHO ": %d checks FAILED\n", fails);
		return 1;
	}
	printf(WHO ": exit 0\n");
	return 0;
}

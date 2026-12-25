/* /pouch-hello-stream -- the proving binary for TCP sockets (docs/NET-DESIGN.md 3.6, 7).
 *
 * A stream socket is the `data` file of one of netd's conversations and nothing else: what
 * the BSD calls say of it, and that its number is an ordinary descriptor (poll, select on
 * a number past any small table, dup, a child, fcntl). A note caught in accept, connect
 * and recv is /pouch-hello-net's.
 *
 * Everything runs over 127.0.0.1 inside netd: no leg needs a peer or the host's network. */
#define _GNU_SOURCE
#define WHO "pouch-hello-stream"
#include "hello-sock.h"
#include <netinet/tcp.h>
#include <stdlib.h>
#include <sys/uio.h>

#define LONG  (1 << 20)
#define MANY  60           /* connections at once; poll takes 64 descriptors */
#define MOST  32768        /* more than a process may have, a system service too */

static unsigned char pattern(size_t i) { return (unsigned char)(i * 7 + i / 251); }

/* A listener on 127.0.0.1 with a port netd chose. */
static int listener(int flags, struct sockaddr_in *me)
{
	int fd = socket(AF_INET, SOCK_STREAM | flags, 0);
	struct sockaddr_in a = at(LOOP, 0);
	OK(fd >= 0, "socket");
	OK(bind(fd, SA(&a), sizeof a) == 0, "bind 127.0.0.1:0");
	OK(name_of(fd, me) && me->sin_port != 0, "getsockname after bind");
	OK(listen(fd, 16) == 0, "listen");
	return fd;
}

static int dial(const struct sockaddr_in *to)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	OK(connect(fd, (const struct sockaddr *)to, sizeof *to) == 0, "connect");
	return fd;
}

static void pair(int s[2])
{
	struct sockaddr_in me;
	int l = listener(0, &me);
	s[0] = dial(&me);
	s[1] = accept(l, 0, 0);
	OK(s[1] >= 0, "accept");
	OK(close(l) == 0, "close the listener");
}

static int ready(int fd, int events, int ms)
{
	struct pollfd p = { fd, (short)events, 0 };
	return poll(&p, 1, ms) < 0 ? -1 : p.revents;
}

static int hears(int fd, const char *want)
{
	char b[64];
	ssize_t n = (ssize_t)strlen(want);
	return recv(fd, b, (size_t)n, MSG_WAITALL) == n && !memcmp(b, want, (size_t)n);
}

static int ended(int fd)
{
	char c;
	return recv(fd, &c, 1, 0) == 0;
}

static int empty(int fd)
{
	char c;
	errno = 0;
	return recv(fd, &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN;
}

/* A thread that does one thing a little later, while the leg waits. */
struct later {
	int  fd, how;            /* shutdown(fd, how), or with how < 0 */
	const char *say;         /* this is sent, or with none the descriptor dialed to */
	struct sockaddr_in to;
	pthread_t t;
};

static void *do_later(void *p)
{
	struct later *l = p;
	usleep(150 * 1000);
	if (l->how >= 0) (void)shutdown(l->fd, l->how);
	else if (l->say) (void)send(l->fd, l->say, strlen(l->say), 0);
	else (void)connect(l->fd, SA(&l->to), sizeof l->to);
	return 0;
}

static void later(struct later *l)
{
	OK(pthread_create(&l->t, 0, do_later, l) == 0, "thread");
}

/* It waited, and was woken by what came: not at once, and not by a clock. */
static int woke(long long t0)
{
	long long ms = now_ms() - t0;
	return ms >= 100 && ms < 1500;
}

static void test_birth(void)
{
	struct stat st;
	struct sockaddr_in a;
	socklen_t n = sizeof a;
	int v = 1, fd = socket(AF_INET, SOCK_STREAM, 0);
	OK(fd >= 0 && fd < 1024, "the number is an ordinary descriptor's");
	OK(fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode), "fstat says socket");
	OK(option(fd, SO_TYPE) == SOCK_STREAM, "SO_TYPE");
	OK(option(fd, SO_PROTOCOL) == IPPROTO_TCP, "SO_PROTOCOL");
	OK(option(fd, SO_ERROR) == 0, "SO_ERROR of a new socket");
	OK(option(fd, SO_ACCEPTCONN) == 0, "it does not listen");
	OK(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &v, sizeof v) == 0, "TCP_NODELAY");
	OK(fcntl(fd, F_GETFD) == 0, "no close-on-exec unasked");
	OK((fcntl(fd, F_GETFL) & O_NONBLOCK) == 0, "it waits, unasked");
	OK(name_of(fd, &a) && a.sin_port == 0 && a.sin_addr.s_addr == 0, "an unbound name is null");
	REFUSED(getpeername(fd, SA(&a), &n), ENOTCONN, "getpeername of an unconnected one");
	REFUSED(recv(fd, &v, 1, 0), ENOTCONN, "recv of an unconnected one");
	REFUSED(shutdown(fd, SHUT_RDWR), ENOTCONN, "shutdown of an unconnected one");
	REFUSED(accept(fd, 0, 0), EINVAL, "accept on one that does not listen");
	OK(close(fd) == 0, "close");
	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP);
	OK(fcntl(fd, F_GETFD) == FD_CLOEXEC, "SOCK_CLOEXEC");
	OK((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0, "SOCK_NONBLOCK");
	OK(close(fd) == 0, "close");
}

static void test_names(void)
{
	struct sockaddr_in s, c, a;
	socklen_t n = sizeof a;
	int l = listener(0, &s), v = -1;
	OK(option(l, SO_ACCEPTCONN) == 1, "it listens");
	int d = socket(AF_INET, SOCK_STREAM, 0);
	REFUSED(bind(d, SA(&s), sizeof s), EADDRINUSE, "a taken port");
	c = at(LOOP, 0);
	OK(bind(d, SA(&c), sizeof c) == 0 && name_of(d, &c) && c.sin_port != 0, "a client's bind");
	OK(connect(d, SA(&s), sizeof s) == 0, "connect");
	REFUSED(connect(d, SA(&s), sizeof s), EISCONN, "connect again");
	OK(name_of(d, &a) && same(&a, &c), "it dials from the port it is bound to");
	int f = accept4(l, SA(&a), &n, SOCK_CLOEXEC | SOCK_NONBLOCK);
	OK(f >= 0 && n == sizeof a && same(&a, &c), "accept4 names the caller");
	OK(fcntl(f, F_GETFD) == FD_CLOEXEC, "accept4's SOCK_CLOEXEC");
	OK((fcntl(f, F_GETFL) & O_NONBLOCK) != 0, "accept4's SOCK_NONBLOCK");
	n = sizeof a;
	OK(getpeername(f, SA(&a), &n) == 0 && same(&a, &c), "getpeername of what was accepted");
	OK(name_of(f, &a) && same(&a, &s), "and its own name is the listener's");
	OK(empty(f) && ioctl(f, FIONREAD, &v) == 0 && v == 0, "nothing came yet");
	OK(close(f) == 0 && close(d) == 0 && close(l) == 0, "close");
}

static void test_bytes(void)
{
	int s[2], v = -1;
	char b[16] = { 0 }, x[2], y[4];
	struct iovec out[] = { { "ab", 2 }, { 0, 0 }, { "cdef", 4 } };
	struct iovec in[] = { { x, 2 }, { y, 4 } };
	struct msghdr m = { .msg_iov = out, .msg_iovlen = 3 };
	pair(s);
	OK(send(s[0], "question", 8, 0) == 8, "send");
	OK(ready(s[1], POLLIN, WAIT_MS) == POLLIN, "poll");
	OK(ioctl(s[1], FIONREAD, &v) == 0 && v == 8, "FIONREAD");
	OK(recv(s[1], b, 4, MSG_PEEK) == 4 && !memcmp(b, "ques", 4), "MSG_PEEK");
	OK(read(s[1], b, 3) == 3 && !memcmp(b, "que", 3), "a peek took nothing");
	OK(recv(s[1], b, sizeof b, 0) == 5 && !memcmp(b, "stion", 5), "a short read");
	OK(empty(s[1]), "MSG_DONTWAIT");
	OK(sendmsg(s[1], &m, 0) == 6, "sendmsg");
	m = (struct msghdr){ .msg_iov = in, .msg_iovlen = 2 };
	OK(recvmsg(s[0], &m, MSG_WAITALL) == 6 && !memcmp(x, "ab", 2) && !memcmp(y, "cdef", 4),
	   "recvmsg");
	OK(m.msg_flags == 0, "msg_flags");
	OK(writev(s[0], out, 3) == 6 && hears(s[1], "abcdef"), "writev");
	OK(send(s[0], "", 0, 0) == 0 && empty(s[1]), "a send of nothing");
	struct later l = { .fd = s[0], .how = -1, .say = "cd" };
	OK(send(s[0], "ab", 2, 0) == 2, "half of it");
	later(&l);
	OK(hears(s[1], "abcd"), "MSG_WAITALL waits for the rest");
	pthread_join(l.t, 0);
	OK(close(s[0]) == 0 && close(s[1]) == 0, "close");
}

struct flood { int fd; ssize_t sent; };

static void *flood(void *p)
{
	struct flood *f = p;
	unsigned char *b = malloc(LONG);
	if (!b) return 0;
	for (size_t i = 0; i < LONG; i++) b[i] = pattern(i);
	f->sent = send(f->fd, b, LONG, 0);
	shutdown(f->fd, SHUT_WR);
	free(b);
	return 0;
}

static void test_long(void)
{
	static unsigned char b[100000];
	int s[2];
	size_t got = 0, wrong = 0;
	ssize_t n;
	pthread_t t[2];
	pair(s);
	struct flood f[2] = { { s[0], -1 }, { s[1], -1 } };
	OK(pthread_create(&t[0], 0, flood, &f[0]) == 0 && pthread_create(&t[1], 0, flood, &f[1]) == 0,
	   "threads");
	int open_ends = 2;
	size_t at_[2] = { 0, 0 };
	while (open_ends) {
		struct pollfd p[2] = { { at_[0] < ~(size_t)0 ? s[1] : -1, POLLIN, 0 },
		                       { at_[1] < ~(size_t)0 ? s[0] : -1, POLLIN, 0 } };
		if (!OK(poll(p, 2, WAIT_MS) > 0, "poll of both ways")) break;
		for (int k = 0; k < 2; k++) {
			if (!p[k].revents) continue;
			n = recv(p[k].fd, b, sizeof b, 0);
			if (n < 0 && !OK(0, "recv")) open_ends = 0;
			if (n <= 0) {
				got += at_[k];
				at_[k] = ~(size_t)0;
				open_ends -= open_ends > 0;
				continue;
			}
			for (ssize_t i = 0; i < n; i++) wrong += b[i] != pattern(at_[k] + (size_t)i);
			at_[k] += (size_t)n;
		}
	}
	pthread_join(t[0], 0);
	pthread_join(t[1], 0);
	OK(f[0].sent == LONG && f[1].sent == LONG, "a long send goes whole");
	OK(got == 2 * LONG && wrong == 0, "and comes whole, both ways at once");
	OK(close(s[0]) == 0 && close(s[1]) == 0, "close");
}

static void test_no_wait(void)
{
	struct sockaddr_in s, a;
	socklen_t n = sizeof a;
	static char b[65536];
	int off = 0, l = listener(SOCK_NONBLOCK, &s);
	REFUSED(accept(l, 0, 0), EAGAIN, "accept with nobody calling");
	int d = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	int r = connect(d, SA(&s), sizeof s);
	OK(r == 0 || errno == EINPROGRESS, "a connect that does not wait");
	OK(ready(d, POLLOUT, WAIT_MS) == POLLOUT, "it is done when it can be written");
	OK(option(d, SO_ERROR) == 0 && getpeername(d, SA(&a), &n) == 0 && same(&a, &s), "and well");
	OK(ready(l, POLLIN, WAIT_MS) == POLLIN, "a call can be polled for");
	int f = accept(l, 0, 0);
	OK(f >= 0 && (fcntl(f, F_GETFL) & O_NONBLOCK) == 0, "what is accepted waits, unasked");

	/* It fills, says how far, and has room again when the other end has read. */
	size_t full = 0;
	ssize_t k;
	while ((k = send(d, b, sizeof b, 0)) > 0) full += (size_t)k;
	OK(k == -1 && errno == EAGAIN && full >= sizeof b, "send to a full connection");
	OK(ready(d, POLLOUT, 0) == 0, "which is not writable");
	while (full && (k = recv(f, b, full < sizeof b ? full : sizeof b, 0)) > 0) full -= (size_t)k;
	OK(full == 0 && empty(f), "all of it came");
	OK(ready(d, POLLOUT, WAIT_MS) == POLLOUT, "and there is room again");
	OK(ioctl(d, FIONBIO, &off) == 0 && (fcntl(d, F_GETFL) & O_NONBLOCK) == 0, "FIONBIO");
	OK(close(f) == 0 && close(d) == 0 && close(l) == 0, "close");

	/* The port is nobody's now. */
	d = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	r = connect(d, SA(&s), sizeof s);
	int e = r < 0 ? errno : 0;
	if (e == EINPROGRESS) {
		OK(ready(d, POLLOUT, WAIT_MS) == (POLLOUT | POLLERR | POLLHUP), "a refused dial's poll");
		e = option(d, SO_ERROR);
	}
	OK(e == ECONNREFUSED && option(d, SO_ERROR) == 0, "the refusal, told once");
	OK(close(d) == 0, "close");
	d = socket(AF_INET, SOCK_STREAM, 0);
	REFUSED(connect(d, SA(&s), sizeof s), ECONNREFUSED, "a refused dial that waits");
	OK(option(d, SO_ERROR) == 0, "is told by connect alone");
	OK(close(d) == 0, "close");
}

static void test_waiting(void)
{
	struct sockaddr_in s;
	int p[2], high;
	fd_set set;
	pair(p);
	OK(ready(p[0], POLLIN, 50) == 0, "nothing to read yet");
	struct later l = { .fd = p[1], .how = -1, .say = "x" };
	later(&l);
	long long t0 = now_ms();
	OK(ready(p[0], POLLIN, WAIT_MS) == POLLIN && woke(t0), "poll is woken by a byte");
	pthread_join(l.t, 0);
	OK(hears(p[0], "x"), "that byte");
	/* A number past the eight sockets, and past the 64 descriptors, there once were. */
	high = fcntl(p[0], F_DUPFD, 300);
	OK(high >= 300, "F_DUPFD");
	FD_ZERO(&set);
	FD_SET(high, &set);
	later(&l);
	t0 = now_ms();
	OK(select(high + 1, &set, 0, 0, &(struct timeval){ WAIT_MS / 1000, 0 }) == 1 && woke(t0) &&
	   FD_ISSET(high, &set), "select is woken by a byte");
	pthread_join(l.t, 0);
	OK(hears(high, "x") && close(high) == 0, "that one too");
	OK(close(p[0]) == 0 && close(p[1]) == 0, "close");

	int lst = listener(0, &s);
	l = (struct later){ .fd = socket(AF_INET, SOCK_STREAM, 0), .how = -1, .to = s };
	later(&l);
	t0 = now_ms();
	OK(ready(lst, POLLIN, WAIT_MS) == POLLIN && woke(t0), "poll is woken by a call");
	pthread_join(l.t, 0);
	int f = accept(lst, 0, 0);
	OK(f >= 0 && close(f) == 0 && close(l.fd) == 0 && close(lst) == 0, "accept and close");
}

static void test_shutdown(void)
{
	int s[2];
	char c;
	pair(s);
	OK(shutdown(s[0], SHUT_WR) == 0, "SHUT_WR");
	OK(ended(s[1]), "the other end reads the end");
	REFUSED(send(s[0], "x", 1, MSG_NOSIGNAL), EPIPE, "nothing more goes out");
	OK(send(s[1], "answer", 6, 0) == 6 && hears(s[0], "answer"), "and the other way is open");
	OK(empty(s[0]), "where the reader waits as before");
	OK((ready(s[0], POLLIN, 0) & POLLHUP) == 0, "half an end is no hangup");
	OK(close(s[1]) == 0 && ended(s[0]), "until it closes");
	OK(ready(s[0], POLLIN, 0) == (POLLIN | POLLHUP), "now it is one");
	OK(close(s[0]) == 0, "close");

	pair(s);
	struct later l = { .fd = s[0], .how = SHUT_RDWR };
	later(&l);
	long long t0 = now_ms();
	OK(recv(s[0], &c, 1, 0) == 0 && woke(t0), "shutdown lets a reader go");
	pthread_join(l.t, 0);
	OK(ended(s[1]) && close(s[0]) == 0 && close(s[1]) == 0, "and the other end");
}

static void test_numbers(void)
{
	posix_spawn_file_actions_t fa;
	char *argv[] = { SELF, "child", 0 };
	int s[2], status = -1;
	pid_t pid = -1;
	pair(s);
	int twin = dup(s[1]);
	OK(twin >= 0 && close(s[1]) == 0, "dup, and close of the first");
	OK(send(s[0], "still", 5, 0) == 5 && hears(twin, "still"), "the other number keeps it open");
	OK(fcntl(twin, F_SETFD, FD_CLOEXEC) == 0 && fcntl(s[0], F_SETFD, FD_CLOEXEC) == 0, "FD_CLOEXEC");
	OK(posix_spawn_file_actions_init(&fa) == 0 &&
	   posix_spawn_file_actions_adddup2(&fa, twin, 0) == 0, "file actions");
	int e = posix_spawn(&pid, SELF, &fa, 0, argv, 0);
	posix_spawn_file_actions_destroy(&fa);
	OK(close(twin) == 0, "close");
	errno = e;
	if (OK(e == 0, "spawn")) {
		OK(send(s[0], "work", 4, 0) == 4 && hears(s[0], "work done"), "a child serves it");
		OK(ended(s[0]), "which ends with the child");
		OK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
		   "the child reads its standard input as a socket");
	}
	OK(close(s[0]) == 0, "close");
}

/* Standard input is the socket. */
static int child(void)
{
	char b[4];
	if (recv(0, b, 4, MSG_WAITALL) != 4 || memcmp(b, "work", 4)) return 11;
	return write(0, "work done", 9) == 9 ? 0 : 13;
}

/* The other end leaves with bytes unread and bytes on the way. */
static void test_gone(void)
{
	int s[2];
	char c;
	pair(s);
	OK(close(s[1]) == 0, "the other end leaves");
	OK(ended(s[0]), "its end is read");
	ssize_t n = 0;
	for (int i = 0; i < 100 && n >= 0; i++) {
		n = send(s[0], "x", 1, MSG_NOSIGNAL);
		usleep(5000);
	}
	OK(n == -1 && (errno == EPIPE || errno == ECONNRESET), "a write to nobody fails in the end");
	OK((ready(s[0], POLLIN, 0) & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP), "it is hung up");
	n = recv(s[0], &c, 1, 0);
	OK(n == 0 || errno == ECONNRESET, "and reads as ended, or as reset");
	OK(close(s[0]) == 0, "close");
}

static void test_many(void)
{
	static int a[MANY], b[MANY];
	struct pollfd p[MANY];
	struct sockaddr_in s;
	int l = listener(0, &s), good = 0, hit = 0;
	unsigned char c;
	for (int i = 0; i < MANY; i++) {
		a[i] = dial(&s);
		b[i] = accept(l, 0, 0);
		p[i] = (struct pollfd){ b[i], POLLIN, 0 };
		good += a[i] >= 0 && b[i] >= 0;
	}
	OK(good == MANY, "connections at once");
	OK(poll(p, MANY, 0) == 0, "all of them silent");
	for (int i = 0; i < MANY; i++) {
		c = (unsigned char)i;
		OK(send(a[i], &c, 1, 0) == 1, "send");
	}
	long long end = now_ms() + WAIT_MS;
	while ((hit = poll(p, MANY, 100)) != MANY && now_ms() < end) usleep(2000);
	OK(hit == MANY, "poll of all of them");
	good = 0;
	for (int i = 0; i < MANY; i++) good += recv(b[i], &c, 1, 0) == 1 && c == i;
	OK(good == MANY, "each has its own byte");
	for (int i = 0; i < MANY; i++) OK(close(a[i]) == 0 && close(b[i]) == 0, "close");
	OK(close(l) == 0, "close the listener");
}

/* With no number to spare a call stays where it is. */
static void test_full(void)
{
	static int kept[MOST];
	struct sockaddr_in s;
	int n = 0, l = listener(0, &s), d = dial(&s);
	OK(send(d, "here", 4, 0) == 4, "send before it is accepted");
	while (n < MOST && (kept[n] = fcntl(l, F_DUPFD_CLOEXEC, 0)) >= 0) n++;
	if (OK(n > 1 && n < MOST && errno == EMFILE, "as many descriptors as there may be")) {
		REFUSED(accept(l, 0, 0), EMFILE, "accept with no number left");
		REFUSED(socket(AF_INET, SOCK_STREAM, 0), EMFILE, "socket with no number left");
		OK(close(kept[--n]) == 0, "close");
		int one = accept(l, 0, 0);
		OK(one >= 0 || errno == EMFILE, "accept with one number left");
		if (one < 0) {
			OK(close(kept[--n]) == 0, "close");
			one = accept(l, 0, 0);
		}
		OK(one >= 0 && hears(one, "here"), "the call was not lost");
		OK(close(one) == 0, "close");
	}
	while (n) close(kept[--n]);
	OK(close(d) == 0 && close(l) == 0, "close");
}

int main(int argc, char **argv)
{
	static const struct leg legs[] = {
		{ "birth", test_birth },       { "names", test_names },
		{ "bytes", test_bytes },       { "long", test_long },
		{ "no-wait", test_no_wait },   { "waiting", test_waiting },
		{ "shutdown", test_shutdown }, { "numbers", test_numbers },
		{ "gone", test_gone },         { "many", test_many },
		{ "full", test_full },
	};
	if (argc == 2 && !strcmp(argv[1], "child")) return child();
	signal(SIGPIPE, SIG_IGN);
	return run_legs(legs, sizeof legs / sizeof *legs);
}

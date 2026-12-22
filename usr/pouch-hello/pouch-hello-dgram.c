/* /pouch-hello-dgram -- the proving binary for datagram sockets (docs/NET-DESIGN.md 3.5, 7).
 *
 * A datagram socket is the `data` file of one of netd's conversations and nothing else, so
 * most legs come in two halves: what the BSD calls say, and that the number is an ordinary
 * descriptor (poll, select, dup, a child, fcntl).
 *
 * Everything runs over 127.0.0.1 inside netd: no leg needs a peer or the host's network.
 * A failed check is printed and counted and the run goes on, so one boot tells all of them.
 * The boot reads this output only after the exit, so it must fit in one pipe: a line a leg. */
#define _GNU_SOURCE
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

#define SELF      "/bin/pouch-hello-dgram"
#define LOOP      0x7f000001u
#define LONGEST   32512
#define WAIT_MS   5000
#define STUCK_MS  60000    /* less than the boot gives any prover */
#define FAIL_SHOW 20

static volatile int finished;
static const char *volatile leg = "start";
static int fails;

static unsigned char tx[LONGEST + 64], rx[2 * 65536];

static int ok(int good, const char *what, int line)
{
	int e = errno;
	if (!good && ++fails <= FAIL_SHOW)
		printf("pouch-hello-dgram: FAIL %s: %s (errno=%d, line %d)\n", leg, what, e, line);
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
	printf("pouch-hello-dgram: FAIL %s: still waiting after %d s\n", leg, STUCK_MS / 1000);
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

/* A socket on 127.0.0.1 with a port netd chose. */
static int bound(struct sockaddr_in *me)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = at(LOOP, 0);
	OK(fd >= 0, "socket");
	OK(bind(fd, SA(&a), sizeof a) == 0, "bind 127.0.0.1:0");
	OK(name_of(fd, me) && me->sin_port != 0, "getsockname after bind");
	return fd;
}

static ssize_t say(int fd, const void *b, size_t n, const struct sockaddr_in *to)
{
	return sendto(fd, b, n, 0, (const struct sockaddr *)to, sizeof *to);
}

/* The next datagram, by reads that do not wait: what a leg proves about poll or about a
 * read that waits, it proves by itself. */
static ssize_t hear(int fd, void *b, size_t n, struct sockaddr_in *from)
{
	long long end = now_ms() + WAIT_MS;
	for (;;) {
		socklen_t len = sizeof *from;
		ssize_t r = recvfrom(fd, b, n, MSG_DONTWAIT, SA(from), from ? &len : 0);
		if (r >= 0 || errno != EAGAIN || now_ms() > end) return r;
		usleep(2000);
	}
}

static int hears(int fd, const char *want, struct sockaddr_in *from)
{
	char b[64];
	ssize_t n = (ssize_t)strlen(want);
	return hear(fd, b, sizeof b, from) == n && !memcmp(b, want, (size_t)n);
}

static int option(int fd, int name)
{
	int v = -1;
	socklen_t n = sizeof v;
	return getsockopt(fd, SOL_SOCKET, name, &v, &n) == 0 && n == sizeof v ? v : -1000 - errno;
}

static int empty(int fd)
{
	char c;
	errno = 0;
	return recv(fd, &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN;
}

static void test_birth(void)
{
	struct stat st;
	struct sockaddr_in a;
	socklen_t n = sizeof a;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	OK(fd >= 0 && fd < 1024, "the number is an ordinary descriptor's");
	OK(fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode), "fstat says socket");
	OK(option(fd, SO_TYPE) == SOCK_DGRAM, "SO_TYPE");
	OK(option(fd, SO_DOMAIN) == AF_INET, "SO_DOMAIN");
	OK(option(fd, SO_PROTOCOL) == IPPROTO_UDP, "SO_PROTOCOL");
	OK(option(fd, SO_ERROR) == 0, "SO_ERROR of a new socket");
	OK(fcntl(fd, F_GETFD) == 0, "no close-on-exec unasked");
	OK((fcntl(fd, F_GETFL) & O_NONBLOCK) == 0, "it waits, unasked");
	OK(name_of(fd, &a) && a.sin_port == 0 && a.sin_addr.s_addr == 0, "an unbound name is null");
	REFUSED(getpeername(fd, SA(&a), &n), ENOTCONN, "getpeername of an unconnected one");
	REFUSED(shutdown(fd, SHUT_RDWR), ENOTCONN, "shutdown of an unconnected one");
	REFUSED(send(fd, "x", 1, 0), EDESTADDRREQ, "send without a peer");
	REFUSED(listen(fd, 1), EOPNOTSUPP, "listen");
	REFUSED(accept(fd, 0, 0), EOPNOTSUPP, "accept");
	OK(close(fd) == 0, "close");

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_UDP);
	OK(fd >= 0, "socket with both flags");
	OK(fcntl(fd, F_GETFD) == FD_CLOEXEC, "SOCK_CLOEXEC");
	OK((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0, "SOCK_NONBLOCK");
	OK(close(fd) == 0, "close");
	REFUSED(socket(AF_INET, SOCK_DGRAM, IPPROTO_TCP), EPROTONOSUPPORT, "a protocol of another type");
}

static void test_bind(void)
{
	struct sockaddr_in a, b;
	int one = bound(&a), two = socket(AF_INET, SOCK_DGRAM, 0);
	OK(a.sin_addr.s_addr == htonl(LOOP), "the bound address reads back");
	b = at(LOOP, 0);
	REFUSED(bind(one, SA(&b), sizeof b), EINVAL, "a second bind");
	REFUSED(bind(two, SA(&a), sizeof a), EADDRINUSE, "a port that is taken");
	b = at(INADDR_ANY, a.sin_port);
	REFUSED(bind(two, SA(&b), sizeof b), EADDRINUSE, "a taken port, on every address");
	b = at(0xc0000201u, 0);   /* 192.0.2.1 */
	REFUSED(bind(two, SA(&b), sizeof b), EADDRNOTAVAIL, "an address of nobody here");
	REFUSED(bind(two, SA(&a), 4), EINVAL, "a short address");
	b = at(LOOP, 0);
	b.sin_family = AF_INET6;
	REFUSED(bind(two, SA(&b), sizeof b), EAFNOSUPPORT, "another family");
	b = at(INADDR_ANY, 0);
	OK(bind(two, SA(&b), sizeof b) == 0, "bind after the refusals");
	OK(name_of(two, &b) && b.sin_port != 0 && b.sin_port != a.sin_port, "a port of its own");
	OK(close(one) == 0, "close");
	one = socket(AF_INET, SOCK_DGRAM, 0);
	OK(bind(one, SA(&a), sizeof a) == 0, "a closed socket's port is free at once");
	OK(close(one) == 0 && close(two) == 0, "close both");

	/* A port that can be guessed is half of a forged answer. */
	unsigned short last = 0;
	int near = 0;
	for (int i = 0; i < 6; i++) {
		one = bound(&a);
		int step = ntohs(a.sin_port) - ntohs(last);
		near += step >= -1 && step <= 1;
		last = a.sin_port;
		close(one);
	}
	OK(near < 5, "the next port is not the last one's neighbour");
}

/* One socket, two peers, neither connected: what a resolver with two name servers does. */
static void test_peers(void)
{
	struct sockaddr_in s, a, b, from;
	int srv = bound(&s), pa = bound(&a), pb = bound(&b);
	OK(say(pa, "from a", 6, &s) == 6 && say(pb, "from b", 6, &s) == 6, "sendto");
	OK(hears(srv, "from a", &from) && same(&from, &a), "the first, and who sent it");
	OK(hears(srv, "from b", &from) && same(&from, &b), "the second, and who sent it");
	OK(say(srv, "to b", 4, &b) == 4 && say(srv, "to a", 4, &a) == 4, "answers to both");
	OK(hears(pa, "to a", &from) && same(&from, &s), "a's answer, from the server");
	OK(hears(pb, "to b", &from) && same(&from, &s), "b's answer, from the server");
	OK(empty(srv) && empty(pa) && empty(pb), "nothing is left over");
	from = at(INADDR_ANY, s.sin_port);
	OK(say(pa, "null", 4, &from) == 4 && hears(srv, "null", 0), "0.0.0.0 is this machine");
	from.sin_port = 0;
	REFUSED(say(pa, "x", 1, &from), EINVAL, "port 0 as a destination");
	OK(close(srv) == 0 && close(pa) == 0 && close(pb) == 0, "close");
}

static void test_connect(void)
{
	struct sockaddr_in s, c, x, from;
	socklen_t n = sizeof from;
	char b[8];
	int srv = bound(&s), cli = socket(AF_INET, SOCK_DGRAM, 0), other = bound(&x);
	OK(connect(cli, SA(&s), sizeof s) == 0, "connect");
	OK(name_of(cli, &c) && c.sin_port != 0 && c.sin_addr.s_addr == htonl(LOOP),
	   "connect gives a name");
	OK(getpeername(cli, SA(&from), &n) == 0 && same(&from, &s), "getpeername");
	OK(write(cli, "hi", 2) == 2 && hears(srv, "hi", &from) && same(&from, &c), "write");
	OK(say(other, "forged", 6, &c) == 6 && say(srv, "real", 4, &c) == 4, "two senders");
	OK(read(cli, b, sizeof b) == 4 && !memcmp(b, "real", 4), "it hears only its peer");
	OK(empty(cli), "and the stranger never");
	REFUSED(say(cli, "x", 1, &x), EISCONN, "sendto somebody else");
	OK(say(cli, "again", 5, &s) == 5 && hears(srv, "again", 0), "sendto its own peer");
	OK(connect(cli, SA(&x), sizeof x) == 0 && send(cli, "moved", 5, 0) == 5 &&
	   hears(other, "moved", 0), "connect to another peer");
	struct sockaddr none = { .sa_family = AF_UNSPEC };
	OK(connect(cli, &none, sizeof none) == 0, "connect to nobody");
	n = sizeof from;
	REFUSED(getpeername(cli, SA(&from), &n), ENOTCONN, "and it has no peer");
	OK(name_of(cli, &from) && from.sin_port == c.sin_port, "and keeps its port");
	OK(say(srv, "both", 4, &c) == 4 && hears(cli, "both", 0), "and hears everybody again");
	OK(close(srv) == 0 && close(cli) == 0 && close(other) == 0, "close");
}

static void test_reading(void)
{
	struct sockaddr_in s, c, from;
	char b[16];
	int waiting = -1, srv = bound(&s), cli = bound(&c);
	OK(ioctl(srv, FIONREAD, &waiting) == 0 && waiting == 0, "FIONREAD of nothing");
	OK(say(cli, "0123456789", 10, &s) == 10 && say(cli, "next", 4, &s) == 4, "two datagrams");
	OK(ioctl(srv, FIONREAD, &waiting) == 0 && waiting == 10, "FIONREAD is the first one's size");
	OK(recv(srv, b, 4, MSG_PEEK) == 4 && !memcmp(b, "0123", 4), "a peek");
	OK(recv(srv, b, 4, MSG_PEEK | MSG_TRUNC) == 10, "a peek that asks the true size");
	socklen_t n = sizeof from;
	OK(recvfrom(srv, b, 4, MSG_PEEK, SA(&from), &n) == 4 && same(&from, &c), "a peek with a name");
	OK(recv(srv, b, 4, 0) == 4 && !memcmp(b, "0123", 4), "a short read gives the first bytes");
	OK(recv(srv, b, sizeof b, 0) == 4 && !memcmp(b, "next", 4), "and the next one is whole");
	OK(say(cli, "0123456789", 10, &s) == 10 && recv(srv, b, 4, MSG_TRUNC) == 10 &&
	   !memcmp(b, "0123", 4), "MSG_TRUNC says how long it was");
	OK(empty(srv), "nothing is left over");

	OK(say(cli, 0, 0, &s) == 0, "an empty datagram goes out");
	struct pollfd p = { srv, POLLIN, 0 };
	OK(poll(&p, 1, WAIT_MS) == 1 && p.revents & POLLIN, "and poll sees it");
	OK(hear(srv, b, sizeof b, &from) == 0 && same(&from, &c), "and it comes in, with its name");
	OK(connect(cli, SA(&s), sizeof s) == 0 && send(cli, "", 0, 0) == 0 &&
	   hear(srv, b, sizeof b, &from) == 0 && same(&from, &c), "and from a connected socket");
	OK(empty(srv), "nothing is left over");
	OK(close(srv) == 0 && close(cli) == 0, "close");
}

static void test_no_wait(void)
{
	struct sockaddr_in s;
	char c;
	int on = 1, off = 0, fd = bound(&s);
	REFUSED(recv(fd, &c, 1, MSG_DONTWAIT), EAGAIN, "MSG_DONTWAIT");
	REFUSED(recvfrom(fd, &c, 1, MSG_DONTWAIT, 0, 0), EAGAIN, "MSG_DONTWAIT, recvfrom");
	int fl = fcntl(fd, F_GETFL);
	OK(fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0, "F_SETFL O_NONBLOCK");
	REFUSED(read(fd, &c, 1), EAGAIN, "read under O_NONBLOCK");
	REFUSED(recvfrom(fd, &c, 1, 0, 0, 0), EAGAIN, "recvfrom under O_NONBLOCK");
	OK(ioctl(fd, FIONBIO, &off) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) == 0, "FIONBIO off");
	OK(ioctl(fd, FIONBIO, &on) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) != 0, "FIONBIO on");
	REFUSED(recv(fd, &c, 1, 0), EAGAIN, "recv under FIONBIO");
	OK(say(fd, "me", 2, &s) == 2 && recv(fd, &c, 1, 0) == 1 && c == 'm', "a datagram to itself");
	OK(close(fd) == 0, "close");

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	REFUSED(recv(fd, &c, 1, 0), EAGAIN, "recv under SOCK_NONBLOCK, before a bind");
	OK(close(fd) == 0, "close");
}

struct later {
	int fd;
	struct sockaddr_in to;
};

static void *send_later(void *p)
{
	struct later *l = p;
	usleep(150 * 1000);
	say(l->fd, "L", 1, &l->to);
	return 0;
}

/* The three ways to wait: each has to be woken by the datagram and not by its own end. */
static void test_waiting(void)
{
	struct sockaddr_in s, c;
	struct later l;
	pthread_t t;
	char b[4];
	int srv = bound(&s), cli = bound(&c);
	struct pollfd p = { srv, POLLIN, 0 };
	l.fd = cli;
	l.to = s;
	long long t0 = now_ms();
	OK(poll(&p, 1, 200) == 0 && now_ms() - t0 >= 190, "poll waits for an empty socket");
	p.events = POLLIN | POLLOUT;
	OK(poll(&p, 1, WAIT_MS) == 1 && p.revents == POLLOUT, "which can be written to");

	OK(pthread_create(&t, 0, send_later, &l) == 0, "a sender");
	p.events = POLLIN;
	t0 = now_ms();
	OK(poll(&p, 1, WAIT_MS) == 1 && p.revents == POLLIN, "poll");
	OK(now_ms() - t0 < WAIT_MS / 2, "poll is woken by the datagram");
	pthread_join(t, 0);
	OK(poll(&p, 1, 0) == 1 && recv(srv, b, sizeof b, 0) == 1, "it is still there to read");
	OK(poll(&p, 1, 0) == 0, "and then it is not");

	fd_set in, out;
	struct timeval tv = { 0, 100 * 1000 };
	FD_ZERO(&in);
	FD_SET(srv, &in);
	OK(select(srv + 1, &in, 0, 0, &tv) == 0 && !FD_ISSET(srv, &in), "select waits, too");
	OK(pthread_create(&t, 0, send_later, &l) == 0, "a sender");
	FD_ZERO(&in);
	FD_SET(srv, &in);
	tv = (struct timeval){ WAIT_MS / 1000, 0 };
	t0 = now_ms();
	OK(select(srv + 1, &in, 0, 0, &tv) == 1 && FD_ISSET(srv, &in), "select");
	OK(now_ms() - t0 < WAIT_MS / 2, "select is woken by the datagram");
	pthread_join(t, 0);
	FD_ZERO(&out);
	FD_SET(srv, &out);
	OK(select(srv + 1, &in, &out, 0, 0) == 2 && FD_ISSET(srv, &out), "readable and writable");
	OK(recv(srv, b, sizeof b, 0) == 1, "read it");

	OK(pthread_create(&t, 0, send_later, &l) == 0, "a sender");
	OK(recv(srv, b, sizeof b, 0) == 1 && b[0] == 'L', "a read that waits");
	pthread_join(t, 0);
	OK(close(srv) == 0 && close(cli) == 0, "close");
}

static void test_numbers(void)
{
	struct sockaddr_in s, c, from;
	posix_spawn_file_actions_t fa;
	char *argv[] = { SELF, "child", 0 };
	int status = -1, srv = bound(&s), cli = bound(&c);
	pid_t pid = -1;
	int twin = dup(srv);
	OK(twin >= 0 && say(cli, "twin", 4, &s) == 4 && hears(twin, "twin", 0), "dup");
	OK(close(srv) == 0 && say(cli, "alive", 5, &s) == 5 && hears(twin, "alive", 0),
	   "the other number keeps it alive");
	int probe = socket(AF_INET, SOCK_DGRAM, 0);
	REFUSED(bind(probe, SA(&s), sizeof s), EADDRINUSE, "and its port taken");
	OK(dup2(twin, probe) == probe && name_of(probe, &from) && same(&from, &s), "dup2 over a socket");
	OK(close(twin) == 0, "close");

	OK(say(cli, "work", 4, &s) == 4, "a datagram for the child");
	OK(posix_spawn_file_actions_init(&fa) == 0 &&
	   posix_spawn_file_actions_adddup2(&fa, probe, 0) == 0, "file actions");
	int e = posix_spawn(&pid, SELF, &fa, 0, argv, 0);
	posix_spawn_file_actions_destroy(&fa);
	errno = e;
	if (OK(e == 0, "spawn"))
		OK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
		   "the child reads its standard input as a socket");
	OK(hears(cli, "work done", &from) && same(&from, &s), "and answers from the same name");
	OK(close(probe) == 0 && close(cli) == 0, "close");
	REFUSED(getsockname(probe, SA(&from), &(socklen_t){ sizeof from }), EBADF, "a closed number");
}

/* Standard input is the socket. */
static int child(void)
{
	struct sockaddr_in me, from;
	char b[16];
	ssize_t n = hear(0, b, 4, &from);
	if (n != 4 || memcmp(b, "work", 4)) return 11;
	if (!name_of(0, &me) || me.sin_port == 0) return 12;
	return say(0, "work done", 9, &from) == 9 ? 0 : 13;
}

static void test_messages(void)
{
	struct sockaddr_in s, c, from;
	union {
		struct cmsghdr align;
		char room[CMSG_SPACE(sizeof(struct in_pktinfo))];
	} ctl;
	char h[4] = "", t[8] = "";
	struct in_pktinfo pi;
	int srv = socket(AF_INET, SOCK_DGRAM, 0), cli = bound(&c);
	s = at(INADDR_ANY, 0);
	OK(bind(srv, SA(&s), sizeof s) == 0 && name_of(srv, &s), "bind to every address");
	s.sin_addr.s_addr = htonl(LOOP);

	struct iovec out[2] = { { "head", 4 }, { "tail", 4 } };
	struct iovec in[2] = { { h, 3 }, { t, sizeof t } };
	struct msghdr m = { .msg_name = &s, .msg_namelen = sizeof s, .msg_iov = out, .msg_iovlen = 2 };
	OK(sendmsg(cli, &m, 0) == 8, "sendmsg of two pieces");
	m = (struct msghdr){ .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = in,
		.msg_iovlen = 2, .msg_control = &ctl, .msg_controllen = sizeof ctl };
	OK(recvmsg(srv, &m, 0) == 8 && !memcmp(h, "hea", 3) && !memcmp(t, "dtail", 5),
	   "recvmsg into two others");
	OK(m.msg_namelen == sizeof from && same(&from, &c) && m.msg_flags == 0, "its name");
	struct cmsghdr *g = CMSG_FIRSTHDR(&m);
	int got = g && g->cmsg_level == IPPROTO_IP && g->cmsg_type == IP_PKTINFO;
	if (OK(got, "it has IP_PKTINFO")) {
		memcpy(&pi, CMSG_DATA(g), sizeof pi);
		OK(pi.ipi_addr.s_addr == htonl(LOOP), "the address it was sent to");
	}

	/* The same control data sends from an address of choice. */
	memset(&ctl, 0, sizeof ctl);
	memset(&pi, 0, sizeof pi);
	pi.ipi_spec_dst.s_addr = htonl(LOOP + 1);
	m = (struct msghdr){ .msg_name = &c, .msg_namelen = sizeof c, .msg_iov = out,
		.msg_iovlen = 1, .msg_control = &ctl, .msg_controllen = sizeof ctl };
	g = CMSG_FIRSTHDR(&m);
	g->cmsg_level = IPPROTO_IP;
	g->cmsg_type = IP_PKTINFO;
	g->cmsg_len = CMSG_LEN(sizeof pi);
	memcpy(CMSG_DATA(g), &pi, sizeof pi);
	OK(sendmsg(srv, &m, 0) == 4 && hears(cli, "head", &from) &&
	   from.sin_addr.s_addr == htonl(LOOP + 1) && from.sin_port == s.sin_port,
	   "IP_PKTINFO names the source");

	m = (struct msghdr){ .msg_iov = in, .msg_iovlen = 1 };
	OK(say(cli, "longer", 6, &s) == 6 && recvmsg(srv, &m, 0) == 3 && m.msg_flags == MSG_TRUNC,
	   "recvmsg says that it cut");

	struct mmsghdr mm[5];
	struct iovec v[5];
	char b[5][4];
	memset(mm, 0, sizeof mm);
	for (int i = 0; i < 5; i++) {
		b[i][0] = (char)('a' + i);
		v[i] = (struct iovec){ b[i], 1 };
		mm[i].msg_hdr = (struct msghdr){ .msg_iov = &v[i], .msg_iovlen = 1,
			.msg_name = &s, .msg_namelen = sizeof s };
	}
	OK(sendmmsg(cli, mm, 3, 0) == 3 && mm[2].msg_len == 1, "sendmmsg");
	memset(b, 0, sizeof b);
	for (int i = 0; i < 5; i++) {
		v[i].iov_len = sizeof b[i];
		mm[i].msg_hdr.msg_name = 0;
		mm[i].msg_hdr.msg_namelen = 0;
	}
	OK(recvmmsg(srv, mm, 5, MSG_WAITFORONE, 0) == 3, "recvmmsg takes what there is");
	OK(b[0][0] == 'a' && b[1][0] == 'b' && b[2][0] == 'c' && mm[2].msg_len == 1, "in order");
	OK(close(srv) == 0 && close(cli) == 0, "close");
}

static void test_errors(void)
{
	struct sockaddr_in gone;
	char c;
	struct sockaddr_in me;
	int p[2], was = bound(&gone), cli = bound(&me);
	OK(close(was) == 0, "a port nobody has");
	OK(connect(cli, SA(&gone), sizeof gone) == 0 && send(cli, "x", 1, 0) == 1, "send to it");
	struct pollfd pf = { cli, 0, 0 };
	OK(poll(&pf, 1, WAIT_MS) == 1 && pf.revents & POLLERR, "poll says POLLERR");
	OK(option(cli, SO_ERROR) == ECONNREFUSED, "SO_ERROR says why");
	OK(option(cli, SO_ERROR) == 0, "once");
	OK(send(cli, "x", 1, 0) == 1, "send again");
	REFUSED(recv(cli, &c, 1, 0), ECONNREFUSED, "a read says it");
	OK(send(cli, "x", 1, 0) == 1, "and again");
	REFUSED(send(cli, "x", 1, 0), ECONNREFUSED, "a write says it");
	OK(option(cli, SO_ERROR) == 0, "and it is over");

	OK(shutdown(cli, SHUT_RDWR) == 0, "shutdown");
	OK(recv(cli, &c, 1, 0) == 0, "then a read is the end");
	REFUSED(send(cli, "x", 1, MSG_NOSIGNAL), EPIPE, "and a write is a broken pipe");
	OK(close(cli) == 0, "close");

	OK(pipe(p) == 0, "pipe");
	REFUSED(send(p[1], "x", 1, 0), ENOTSOCK, "send on a pipe");
	REFUSED(say(p[1], "x", 1, &gone), ENOTSOCK, "sendto on a pipe");
	REFUSED(recv(p[0], &c, 1, 0), ENOTSOCK, "recv on a pipe");
	REFUSED(recvfrom(p[0], &c, 1, 0, SA(&gone), &(socklen_t){ sizeof gone }), ENOTSOCK,
	        "recvfrom on a pipe");
	REFUSED(bind(p[0], SA(&gone), sizeof gone), ENOTSOCK, "bind on a pipe");
	OK(write(p[1], "x", 1) == 1 && read(p[0], &c, 1) == 1, "which still works");
	OK(close(p[0]) == 0 && close(p[1]) == 0, "close");
	int f = open(SELF, O_RDONLY);
	REFUSED(recv(f, &c, 1, 0), ENOTSOCK, "recv on a file");
	OK(close(f) == 0, "close");
	REFUSED(send(f, "x", 1, 0), EBADF, "send on a closed number");
}

static int whole(size_t n)
{
	return !memcmp(rx, tx, n);
}

/* Around each stage of the C library: its stack buffer, a mapping, the reader's own buffer,
 * and no stage at all. */
static void test_sizes(void)
{
	static const size_t size[] = { 1, 1472, 4095, 4096, 4097, 9000, LONGEST };
	struct sockaddr_in s, c, from;
	int srv = bound(&s), cli = bound(&c), peer = socket(AF_INET, SOCK_DGRAM, 0);
	OK(connect(peer, SA(&s), sizeof s) == 0, "connect");
	for (size_t i = 0; i < sizeof tx; i++) tx[i] = (unsigned char)(i * 7 + (i >> 8));
	for (size_t i = 0; i < sizeof size / sizeof *size; i++) {
		size_t n = size[i];
		for (int k = 0; k < 2; k++) {
			memset(rx, 0, n);
			OK(say(cli, tx, n, &s) == (ssize_t)n, "sendto");
			OK(hear(srv, rx, k ? sizeof rx : n, &from) == (ssize_t)n && whole(n) &&
			   same(&from, &c), k ? "into a large buffer" : "into one that fits");
			memset(rx, 0, n);
			OK(send(peer, tx, n, 0) == (ssize_t)n, "send");
			OK(recv(srv, rx, k ? sizeof rx : n, 0) == (ssize_t)n && whole(n), "recv");
		}
	}
	REFUSED(say(cli, tx, LONGEST + 1, &s), EMSGSIZE, "one byte too many");
	REFUSED(send(peer, tx, LONGEST + 1, 0), EMSGSIZE, "one byte too many, connected");
	REFUSED(write(peer, tx, LONGEST + 1), EMSGSIZE, "one byte too many, by write");
	OK(empty(srv), "and nothing of it arrives");
	from = at(0x0a000202u, htons(9));   /* the gateway, over a link that carries 1472 */
	REFUSED(say(cli, tx, 1, &from), EINVAL, "a loopback name reaches no network");
	OK(close(cli) == 0, "close");
	cli = socket(AF_INET, SOCK_DGRAM, 0);
	REFUSED(say(cli, tx, 1473, &from), EMSGSIZE, "more than the network carries in one piece");
	OK(say(cli, tx, 1472, &from) == 1472, "as much as it carries");
	OK(close(srv) == 0 && close(cli) == 0 && close(peer) == 0, "close");
}

static volatile sig_atomic_t caught;

static void on_usr1(int s)
{
	(void)s;
	caught++;
}

struct waiter {
	int fd;
	volatile int back, leave;
	ssize_t r;
	int e;
	char b[4];
};

static void *wait_in_recvfrom(void *p)
{
	struct waiter *w = p;
	struct sockaddr_in from;
	socklen_t n = sizeof from;
	w->r = recvfrom(w->fd, w->b, sizeof w->b, 0, SA(&from), &n);
	w->e = errno;
	w->back = 1;
	while (!w->leave) usleep(1000);
	return 0;
}

static void test_signal(int restart)
{
	struct sockaddr_in s;
	struct sigaction a = { .sa_handler = on_usr1, .sa_flags = restart ? SA_RESTART : 0 }, old;
	struct waiter w = { .fd = bound(&s) };
	pthread_t t;
	caught = 0;
	OK(sigaction(SIGUSR1, &a, &old) == 0, "sigaction");
	OK(pthread_create(&t, 0, wait_in_recvfrom, &w) == 0, "a reader");
	/* A note posted before the read waits only runs the handler: post until one hits. */
	long long end = now_ms() + WAIT_MS;
	while (!w.back && caught < (restart ? 5 : 1000) && now_ms() < end) {
		pthread_kill(t, SIGUSR1);
		usleep(30 * 1000);
	}
	OK(caught > 0, "the handler ran while it waited");
	if (restart) OK(!w.back, "it goes on waiting");
	else OK(w.back && w.r == -1 && w.e == EINTR, "EINTR");
	OK(say(w.fd, "D", 1, &s) == 1, "a datagram");
	end = now_ms() + WAIT_MS;
	while (!w.back && now_ms() < end) usleep(1000);
	if (restart) OK(w.back && w.r == 1 && w.b[0] == 'D', "and takes the datagram");
	else OK(hears(w.fd, "D", 0), "which the interrupted read did not lose");
	w.leave = 1;
	if (w.back) pthread_join(t, 0);
	OK(sigaction(SIGUSR1, &old, 0) == 0, "sigaction back");
	OK(close(w.fd) == 0, "close");
}

/* More than the eight the C library once had room for, and then all there are. */
static void test_many(void)
{
	enum { RING = 10, MOST = 64 };
	struct sockaddr_in name[RING], from;
	int fd[MOST], n = 0;
	char b[4];
	for (; n < RING; n++) fd[n] = bound(&name[n]);
	for (int i = 0; i < RING; i++) {
		b[0] = (char)i;
		OK(say(fd[i], b, 1, &name[(i + 1) % RING]) == 1, "each to the next");
	}
	for (int i = 0; i < RING; i++)
		OK(hear(fd[(i + 1) % RING], b, sizeof b, &from) == 1 && b[0] == i &&
		   same(&from, &name[i]), "each from the last");
	errno = 0;
	while (n < MOST && (fd[n] = socket(AF_INET, SOCK_DGRAM, 0)) >= 0) n++;
	int e = errno;
	printf("pouch-hello-dgram: %d sockets at once, then errno %d\n", n, n < MOST ? e : 0);
	OK(n == MOST || e == ENFILE || e == EMFILE || e == ENOBUFS || e == ENOMEM,
	   "too many is refused as too many");
	while (n > 0) OK(close(fd[--n]) == 0, "close");
	OK(close(bound(&from)) == 0, "and there is room again");
}

static void test_eintr(void)   { test_signal(0); }
static void test_restart(void) { test_signal(1); }

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} legs[] = {
		{ "birth", test_birth },       { "bind", test_bind },
		{ "peers", test_peers },       { "connect", test_connect },
		{ "reading", test_reading },   { "no-wait", test_no_wait },
		{ "waiting", test_waiting },   { "numbers", test_numbers },
		{ "messages", test_messages }, { "errors", test_errors },
		{ "sizes", test_sizes },       { "eintr", test_eintr },
		{ "restart", test_restart },   { "many", test_many },
	};
	pthread_t dog;
	if (argc == 2 && !strcmp(argv[1], "child")) return child();
	signal(SIGPIPE, SIG_IGN);

	int first = open(SELF, O_RDONLY);
	OK(first >= 0 && close(first) == 0, "the first free number");
	OK(pthread_create(&dog, 0, watchdog, 0) == 0, "watchdog");
	for (size_t i = 0; i < sizeof legs / sizeof *legs; i++) {
		int before = fails;
		leg = legs[i].name;
		long long t0 = now_ms();
		legs[i].run();
		printf("pouch-hello-dgram: %s %s (%lld ms)\n", leg, fails == before ? "ok" : "FAILED",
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
		printf("pouch-hello-dgram: %d checks FAILED\n", fails);
		return 1;
	}
	printf("pouch-hello-dgram: exit 0\n");
	return 0;
}

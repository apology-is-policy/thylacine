/* The two ends of a Pouch socketpair, over a small model of a hypha: messages in a bounded
 * queue for each direction, a short read that leaves the rest, "do not wait" for each
 * descriptor, and the pipe note. Beside them an accepted AF_UNIX connection: bytes with no
 * messages, one descriptor that no call doubles, and a flag that is the file's. The libc files are the series' own (tools/test-pouch-pair.py). */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include "syscall.h"
#include "_pouch_fd.h"
#include "_pouch_net.h"
#include "_pouch_pair.h"
#include "pouch-vector.h"

enum { NONE, END, PIPE, CONN };
#define FDS 16
static struct { int kind, side, nowait, cloexec; } fds[FDS];
#define QMAX 64
static struct dir { unsigned char *b[QMAX]; size_t len[QMAX], off[QMAX]; int n; size_t used; } in[2];
static size_t cap;
static int ends[2];              /* descriptors of each */
static int notes, stuck, polls;
static int fail_nonblock_at;     /* this SYS_set_nonblock answers fail_with */
static long fail_with;
static int fail_dup, fail_read_after = -1;
static unsigned char came[64]; static size_t ncame;   /* on the connection */
/* What the other side does while a call waits. */
static int drains; static unsigned char sink[1 << 18]; static size_t sunk;
static int feeds; static size_t fed;

struct sigaction __pouch_sigtab[NSIG];

static size_t largest(void) { return cap / 2 < 32768 ? cap / 2 : 32768; }
static size_t head_left(int side) { return in[side].n ? in[side].len[0] - in[side].off[0] : 0; }
static void put(int to, const void *p, size_t n) {
 struct dir *d = &in[to];
 d->b[d->n] = malloc(n); memcpy(d->b[d->n], p, n); d->len[d->n] = n; d->off[d->n] = 0; d->n++; d->used += n + 4;
}
static size_t take(int side, void *p, size_t n) {
 struct dir *d = &in[side]; size_t left = head_left(side); if (n > left) n = left;
 memcpy(p, d->b[0] + d->off[0], n); d->off[0] += n; d->used -= n;
 if (d->off[0] == d->len[0]) {
  free(d->b[0]); d->used -= 4; d->n--;
  memmove(d->b, d->b + 1, sizeof d->b[0] * (size_t)d->n); memmove(d->len, d->len + 1, sizeof d->len[0] * (size_t)d->n);
  memmove(d->off, d->off + 1, sizeof d->off[0] * (size_t)d->n);
 }
 return n;
}
static int live(int fd) { return fd >= 0 && fd < FDS && fds[fd].kind != NONE; }
static int fresh(int like) {
 for (int i = 3; i < FDS; i++) if (fds[i].kind == NONE) {
  fds[i] = fds[like]; if (fds[i].kind == END) ends[fds[i].side]++;
  return i;
 }
 return -1;
}
static long k_close(int fd) {
 if (!live(fd)) return -EBADF;
 if (fds[fd].kind == END) {
  int s = fds[fd].side;
  if (--ends[s] == 0) while (in[s].n) { unsigned char c[64]; take(s, c, sizeof c); }
 }
 fds[fd].kind = NONE; return 0;
}
static long k_write(int fd, const void *p, size_t n) {
 if (!live(fd)) return -EBADF;
 if (fds[fd].kind == PIPE) return (long)n;
 if (fds[fd].kind == CONN) { sunk += n; return (long)n; }
 int to = !fds[fd].side;
 if (n == 0) return 0;
 if (n > largest()) return -EMSGSIZE;
 for (;;) {
  if (!ends[to]) { notes++; return -EPIPE; }
  if (in[to].used + n + 4 <= cap && in[to].n < QMAX) { put(to, p, n); return (long)n; }
  if (fds[fd].nowait) return -EAGAIN;
  if (!drains) { stuck++; return -EINTR; }
  sunk += take(to, sink + sunk, sizeof sink - sunk);
 }
}
/* Whether a cancellation would end the caller: of each read, and behind the call. */
static char ends_here[16]; static int nends;
static int cancellable(void) {
 int was; pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &was); pthread_setcancelstate(was, 0);
 return was == PTHREAD_CANCEL_ENABLE;
}
int __pouch_cancel_later(void) { int was; pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &was); return was; }
static int waited(const char *want) {
 int ok = !strcmp(ends_here, want) && cancellable();
 memset(ends_here, 0, sizeof ends_here); nends = 0; pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, 0);
 return ok;
}
static long k_read(int fd, void *p, size_t n) {
 if (nends < 15) ends_here[nends++] = cancellable() ? 'y' : 'n';
 if (!live(fd)) return -EBADF;
 int s = fds[fd].side;
 if (n == 0) return 0;
 if (fail_read_after == 0) { fail_read_after = -1; return -EINTR; }
 if (fail_read_after > 0) fail_read_after--;
 if (fds[fd].kind == CONN) {
  if (!ncame) { if (fds[fd].nowait) return -EAGAIN; stuck++; return -EINTR; }
  if (n > ncame) n = ncame;
  memcpy(p, came, n); ncame -= n; memmove(came, came + n, ncame); return (long)n;
 }
 if (!in[s].n) {
  if (feeds) { unsigned char c[10]; for (int i = 0; i < 10; i++) c[i] = (unsigned char)('0' + (fed + (size_t)i) % 10); put(s, c, 10); fed += 10; feeds--; }
  else if (!ends[!s]) return 0;
  else if (fds[fd].nowait) return -EAGAIN;
  else { stuck++; return -EINTR; }
 }
 return (long)take(s, p, n);
}
static long v_read(int fd, void *p, size_t n, long off, int at) { (void)off; (void)at; return k_read(fd, p, n); }
static long v_write(int fd, const void *p, size_t n, long off, int at) { (void)off; (void)at; return k_write(fd, p, n); }
long mock_syscall(long nr, ...) {
 va_list ap; va_start(ap, nr); long a = va_arg(ap, long), b = va_arg(ap, long), c = va_arg(ap, long), d = va_arg(ap, long), e = va_arg(ap, long); va_end(ap);
 long r;
 switch (nr) {
 case SYS_thyla_vector_io: return e & KVEC_AT ? -1 : kvec((int)a, (void *)b, (unsigned long)c, d, e, v_read, v_write);
 case SYS_write: return k_write((int)a, (const void *)b, (size_t)c);
 case SYS_read:  return k_read((int)a, (void *)b, (size_t)c);
 case SYS_close: return k_close((int)a);
 case SYS_thyla_handle_flags_get: return live((int)a) ? (fds[a].cloexec | (fds[a].nowait ? 0x400 : 0)) : -EBADF;
 case SYS_thyla_set_nonblock:
  if (fail_nonblock_at && --fail_nonblock_at == 0) return fail_with;
  if (!live((int)a)) return -EBADF;
  fds[a].nowait = b != 0; return 0;
 case SYS_thyla_fd_devclass: return !live((int)a) ? -EBADF : fds[a].kind == END ? 'y' : fds[a].kind == CONN ? 's' : '|';
 case SYS_poll: { int was = polls; r = mock_poll((struct pollfd *)a, (nfds_t)b, (int)c); polls = was; return r; }
 case SYS_srv_peer:
  if (!live((int)a) || fds[a].kind != CONN) return -EINVAL;
  ((unsigned long *)b)[0] = 77; ((unsigned *)b)[6] = 1000; ((unsigned *)b)[7] = 1001; return 0;
 }
 stuck++; return -ENOSYS;
}
long __pouch_at(int fd, long r) { (void)fd; return r; }
long mock_ret(long r) { if (r < 0) { errno = (int)-r; return -1; } return r; }
void mock_hypha(long *x0, long *x1) {
 long flags = *x0; cap = (size_t)*x1;
 fds[0].kind = NONE; int e[2];
 for (int s = 0; s < 2; s++) {
  int i = 3; while (i < FDS && fds[i].kind != NONE) i++;
  if (i == FDS) { if (s) k_close(e[0]); *x0 = -EMFILE; return; }
  fds[i].kind = END; fds[i].side = s; fds[i].nowait = 0; fds[i].cloexec = flags & 1; ends[s] = 1; e[s] = i;
 }
 *x0 = e[0]; *x1 = e[1];
}
int mock_fstat(int fd, struct stat *st) {
 if (!live(fd)) { errno = EBADF; return -1; }
 memset(st, 0, sizeof *st);
 st->st_mode = fds[fd].kind == END ? S_IFSOCK | 0600 : fds[fd].kind == CONN ? S_IFSOCK | 0666 : S_IFIFO | 0600;
 st->st_size = fds[fd].kind == END ? (off_t)head_left(fds[fd].side) : 0;
 st->st_blksize = (blksize_t)(fds[fd].kind == END ? largest() : 4096);
 return 0;
}
int mock_fcntl(int fd, int cmd, ...) {
 if (cmd != F_DUPFD_CLOEXEC) { stuck++; return -1; }
 if (fds[fd].kind == CONN) { errno = EACCES; return -1; }
 int n = fail_dup ? -1 : fresh(fd);
 if (n < 0) { errno = EMFILE; return -1; }
 fds[n].cloexec = 1; return n;
}
int mock_poll(struct pollfd *p, nfds_t n, int ms) {
 (void)ms; polls++;
 p->revents = 0;
 if (n == 1 && live(p->fd) && fds[p->fd].kind == END && !ends[!fds[p->fd].side]) p->revents = POLLHUP;
 return p->revents != 0;
}

/* No conversation of netd's is here: _pouch_net.h's answers for the other sockets. The
 * calls themselves, tools/test-pouch-net.py tests. */
int __pouch_sock_kind(int fd, struct pouch_conv *v) {
 struct stat st; (void)v;
 if (mock_fstat(fd, &st) < 0) return -1;
 if (S_ISSOCK(st.st_mode)) return 1;
 errno = ENOTSOCK; return -1;
}
static ssize_t no_conv(int fd) { struct pouch_conv v; if (__pouch_sock_kind(fd, &v) > 0) errno = ENOTSOCK; return -1; }
ssize_t __pouch_conv_send(int fd, const struct iovec *iov, int cnt, int flags, const struct sockaddr_in *to, const struct in_addr *from) {
 (void)iov; (void)cnt; (void)flags; (void)to; (void)from; return no_conv(fd);
}
ssize_t __pouch_conv_recv(int fd, const struct iovec *iov, int cnt, int flags, struct pouch_dgram_info *info) {
 (void)iov; (void)cnt; (void)flags; (void)info; return no_conv(fd);
}
int __pouch_conv_refuse(int fd, int e) { struct pouch_conv v; if (__pouch_sock_kind(fd, &v) >= 0) errno = e; return -1; }
int __pouch_conv_error(int fd) { (void)fd; stuck++; return 0; }
int __pouch_conv_listens(int fd, const struct pouch_conv *v) { (void)fd; (void)v; stuck++; return 0; }
int __pouch_name_in(const struct sockaddr *a, socklen_t n, struct sockaddr_in *sin) {
 if (n < sizeof *sin || a->sa_family != AF_INET) { errno = EAFNOSUPPORT; return -1; }
 memcpy(sin, a, sizeof *sin); return 0;
}
void __pouch_name_out(struct sockaddr *a, socklen_t *n, const struct sockaddr_in *sin) { (void)a; (void)n; (void)sin; stuck++; }

static int failures, checks;
#define CASE(name, expr) do { ++checks; int ok = (expr); printf("%s %s\n", ok ? "PASS" : "FAIL", name); failures += !ok; } while (0)
static int count_fds(void) { int n = 0; for (int i = 0; i < FDS; i++) n += fds[i].kind != NONE; return n; }
static void reset(void) {
 for (int s = 0; s < 2; s++) while (in[s].n) { unsigned char c[64]; take(s, c, sizeof c); }
 memset(fds, 0, sizeof fds); ends[0] = ends[1] = 0; notes = stuck = polls = drains = feeds = 0; sunk = fed = ncame = 0;
 fail_nonblock_at = fail_dup = 0; fail_read_after = -1; memset(__pouch_sigtab, 0, sizeof __pouch_sigtab); errno = EDOM;
}
static int p[2];
static int pair(int type) { reset(); return t_socketpair(AF_UNIX, type, 0, p) == 0; }
static int is(ssize_t r, int e) { return r == -1 && errno == e; }
static void on_pipe(int s) { (void)s; }
static int option(int fd, int name) { int v = -9; socklen_t n = sizeof v; return t_getsockopt(fd, SOL_SOCKET, name, &v, &n) == 0 && n == sizeof v ? v : -1; }
static unsigned char big[100000], got[100000];

int main(void) {
 for (size_t i = 0; i < sizeof big; i++) big[i] = (unsigned char)(i * 31 + (i >> 8));

 CASE("create-both-flags", pair(SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK) && fds[p[0]].nowait && fds[p[1]].nowait && fds[p[0]].cloexec && fds[p[1]].cloexec);
 CASE("create-no-flag", pair(SOCK_SEQPACKET) && !fds[p[0]].nowait && !fds[p[1]].nowait && !fds[p[0]].cloexec);
 struct pouch_pair t;
 CASE("type-of-a-packet", __pouch_pair_of(p[1], &t) == 0 && t.type == SOCK_SEQPACKET && t.largest == 32768);
 CASE("type-of-a-stream", pair(SOCK_STREAM) && __pouch_pair_of(p[1], &t) == 0 && t.type == SOCK_STREAM && t.largest == 16384);
 reset();
 CASE("create-dgram", is(t_socketpair(AF_UNIX, SOCK_DGRAM, 0, p), ESOCKTNOSUPPORT) && count_fds() == 0);
 CASE("create-inet", is(t_socketpair(AF_INET, SOCK_STREAM, 0, p), EOPNOTSUPP));
 CASE("create-other-family", is(t_socketpair(77, SOCK_STREAM, 0, p), EAFNOSUPPORT));
 CASE("create-protocol", is(t_socketpair(AF_UNIX, SOCK_STREAM, 6, p), EPROTONOSUPPORT));
 for (int at = 1; at <= 2; at++) {
  reset(); fail_nonblock_at = at; fail_with = -ENOMEM; p[0] = p[1] = -7;
  CASE("create-flag-fails-closes-both", is(t_socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, p), ENOMEM) && count_fds() == 0 && p[0] == -7);
 }
 reset(); for (int i = 3; i < FDS - 1; i++) fds[i].kind = PIPE;
 CASE("create-no-room", is(t_socketpair(AF_UNIX, SOCK_STREAM, 0, p), EMFILE) && count_fds() == FDS - 4);

 pair(SOCK_STREAM); drains = 1;
 CASE("stream-long-write", t_write(p[0], big, sizeof big) == (ssize_t)sizeof big);
 while (in[1].n) sunk += take(1, sink + sunk, sizeof sink - sunk);
 CASE("stream-long-write-bytes", sunk == sizeof big && !memcmp(sink, big, sizeof big) && !stuck);
 pair(SOCK_STREAM); drains = 1; struct iovec parts[3] = { { big, 5000 }, { 0, 0 }, { big + 5000, sizeof big - 5000 } };
 CASE("stream-long-vector", t_writev(p[0], parts, 3) == (ssize_t)sizeof big);
 while (in[1].n) sunk += take(1, sink + sunk, sizeof sink - sunk);
 CASE("stream-long-vector-bytes", sunk == sizeof big && !memcmp(sink, big, sizeof big) && !stuck);
 pair(SOCK_STREAM); fds[p[0]].nowait = 1;
 CASE("stream-long-write-short-when-full", t_write(p[0], big, sizeof big) == 16384 && is(t_write(p[0], big, sizeof big), EAGAIN));
 pair(SOCK_STREAM); k_close(p[1]);
 CASE("stream-long-write-closed", is(t_write(p[0], big, sizeof big), EPIPE) || is(t_write(p[0], big, 1), EPIPE));
 pair(SOCK_SEQPACKET);
 CASE("packet-long-write", is(t_write(p[0], big, sizeof big), EMSGSIZE) && in[1].n == 0);
 CASE("packet-long-send", is(__pouch_pair_send(p[0], &(struct iovec){ big, 40000 }, 1, 0), EMSGSIZE) && in[1].n == 0);

 pair(SOCK_SEQPACKET); put(0, "one", 3); put(0, "second", 6);
 struct iovec v = { got, 2 };
 struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_flags = -1 };
 char name[8]; m.msg_name = name; m.msg_namelen = sizeof name;
 CASE("packet-cut", t_recvmsg(p[0], &m, 0) == 2 && !memcmp(got, "on", 2) && m.msg_flags == MSG_TRUNC && m.msg_namelen == 0 && m.msg_controllen == 0);
 v.iov_len = 6;
 CASE("packet-exact", t_recvmsg(p[0], &m, 0) == 6 && !memcmp(got, "second", 6) && m.msg_flags == 0);
 put(0, "whole", 5); v.iov_len = 1; int cut;
 CASE("packet-real-length", __pouch_pair_recv(p[0], &v, 1, MSG_TRUNC, &cut) == 5 && cut && !in[0].n);
 put(0, big, 32768);
 CASE("packet-longest-cut", __pouch_pair_recv(p[0], &v, 1, MSG_TRUNC, &cut) == 32768 && cut && got[0] == big[0] && !in[0].n);
 put(0, "whole", 5);
 CASE("packet-no-room", __pouch_pair_recv(p[0], 0, 0, 0, &cut) == 0 && cut && !in[0].n);
 put(0, "abcdefg", 7); struct iovec two[2] = { { got, 3 }, { got + 100, 2 } };
 CASE("packet-cut-scattered", __pouch_pair_recv(p[0], two, 2, 0, &cut) == 5 && cut && !memcmp(got, "abc", 3) && !memcmp(got + 100, "de", 2) && !in[0].n);
 put(0, big, 32768); v.iov_base = got; v.iov_len = sizeof got;
 CASE("packet-largest", __pouch_pair_recv(p[0], &v, 1, 0, &cut) == 32768 && !cut && !memcmp(got, big, 32768));

 pair(SOCK_STREAM); put(0, "0123456789", 10); v.iov_len = 4;
 CASE("stream-short-keeps-rest", __pouch_pair_recv(p[0], &v, 1, 0, &cut) == 4 && !cut && head_left(0) == 6);
 CASE("stream-no-real-length", is(__pouch_pair_recv(p[0], &v, 1, MSG_TRUNC, &cut), EOPNOTSUPP));
 pair(SOCK_STREAM); feeds = 10; v.iov_len = 95;
 CASE("waitall", __pouch_pair_recv(p[0], &v, 1, MSG_WAITALL, &cut) == 95 && got[94] == '4' && !stuck);
 pair(SOCK_STREAM); feeds = 2; k_close(p[1]);
 CASE("waitall-end", __pouch_pair_recv(p[0], &v, 1, MSG_WAITALL, &cut) == 20);
 pair(SOCK_STREAM); feeds = 5; fail_read_after = 2;
 CASE("waitall-error-after-some", __pouch_pair_recv(p[0], &v, 1, MSG_WAITALL, &cut) == 20);
 pair(SOCK_STREAM); feeds = 3; v.iov_len = 25; (void)waited("");
 CASE("waitall-cancelled-before-the-first-byte-alone", __pouch_pair_recv(p[0], &v, 1, MSG_WAITALL, &cut) == 25 && waited("ynn"));
 pair(SOCK_STREAM); feeds = 3; fail_read_after = 0;
 CASE("waitall-first-read-fails", is(__pouch_pair_recv(p[0], &v, 1, MSG_WAITALL, &cut), EINTR) && waited("y"));
 pair(SOCK_STREAM); feeds = 3; two[0].iov_len = 7; two[1].iov_len = 8;
 CASE("waitall-scattered", __pouch_pair_recv(p[0], two, 2, MSG_WAITALL, &cut) == 15 && !memcmp(got, "0123456", 7) && !memcmp(got + 100, "78901234", 8));

 pair(SOCK_STREAM); int before = count_fds();
 CASE("dontwait-empty", is(__pouch_pair_recv(p[0], &v, 1, MSG_DONTWAIT, &cut), EAGAIN) && !stuck);
 CASE("dontwait-leaves-the-flag", !fds[p[0]].nowait && count_fds() == before);
 while (__pouch_pair_send(p[0], &(struct iovec){ big, 8000 }, 1, MSG_DONTWAIT) == 8000) ;
 CASE("dontwait-full", errno == EAGAIN && !stuck && !fds[p[0]].nowait && count_fds() == before);
 fail_dup = 1;
 CASE("dontwait-no-number-send", is(__pouch_pair_send(p[0], &(struct iovec){ big, 1 }, 1, MSG_DONTWAIT), ENOBUFS));
 CASE("dontwait-no-number-recv", is(__pouch_pair_recv(p[0], &v, 1, MSG_DONTWAIT, &cut), ENOMEM));
 fds[p[0]].nowait = 1;
 CASE("dontwait-already", is(__pouch_pair_recv(p[0], &v, 1, MSG_DONTWAIT, &cut), EAGAIN) && fds[p[0]].nowait);
 fail_dup = 0; fds[p[0]].nowait = 0; fail_nonblock_at = 1; fail_with = -EBADF;
 CASE("dontwait-flag-fails", is(__pouch_pair_recv(p[0], &v, 1, MSG_DONTWAIT, &cut), EBADF) && count_fds() == before);

 pair(SOCK_STREAM); k_close(p[1]); struct iovec one = { big, 1 };
 CASE("epipe-unheard-by-default", is(__pouch_pair_send(p[0], &one, 1, MSG_NOSIGNAL), EPIPE) && polls == 0);
 __pouch_sigtab[SIGPIPE].sa_handler = on_pipe; notes = 0;
 CASE("nosignal", is(__pouch_pair_send(p[0], &one, 1, MSG_NOSIGNAL), EPIPE) && notes == 0);
 CASE("signal", is(__pouch_pair_send(p[0], &one, 1, 0), EPIPE) && notes == 1);
 pair(SOCK_STREAM); __pouch_sigtab[SIGPIPE].sa_handler = on_pipe;
 CASE("nosignal-open", __pouch_pair_send(p[0], &one, 1, MSG_NOSIGNAL) == 1);

 pair(SOCK_STREAM); struct msghdr s = { .msg_iov = &one, .msg_iovlen = 1 }; char room[64] = { 0 };
 s.msg_control = room; s.msg_controllen = sizeof room;
 CASE("rights-refused", is(t_sendmsg(p[0], &s, 0), EOPNOTSUPP) && !in[1].n);
 s.msg_control = 0; s.msg_controllen = 0; s.msg_name = name; s.msg_namelen = sizeof name;
 CASE("destination-refused", is(t_sendmsg(p[0], &s, 0), EISCONN) && !in[1].n);
 s.msg_name = 0; s.msg_namelen = 0;
 CASE("sendmsg", t_sendmsg(p[0], &s, 0) == 1 && in[1].n == 1);
 CASE("null-message", is(t_sendmsg(p[0], 0, 0), EFAULT) && is(t_recvmsg(p[0], 0, 0), EFAULT));
 CASE("peek-refused", is(__pouch_pair_recv(p[1], &v, 1, MSG_PEEK, &cut), EOPNOTSUPP) && in[1].n == 1);
 CASE("oob-refused", is(__pouch_pair_send(p[0], &one, 1, MSG_OOB), EOPNOTSUPP));
 int q = 9; fds[q].kind = PIPE;
 CASE("not-a-socket", is(__pouch_pair_send(q, &one, 1, 0), ENOTSOCK) && is(__pouch_pair_recv(q, &v, 1, 0, &cut), ENOTSOCK));
 CASE("no-descriptor", is(__pouch_pair_send(14, &one, 1, 0), EBADF) && is(t_write(14, big, 1), EBADF));
 reset(); fds[5].kind = CONN; memcpy(came, "0123456789abcdefghijklmnopq", ncame = 27); v.iov_len = 4;
 CASE("accepted-kind", __pouch_pair_of(5, &t) == 0 && t.kind == POUCH_UNIX_CONN && t.type == SOCK_STREAM);
 CASE("accepted-short-keeps-rest", __pouch_pair_recv(5, &v, 1, 0, &cut) == 4 && !cut && !memcmp(got, "0123", 4) && ncame == 23);
 CASE("accepted-dontwait", is(__pouch_pair_recv(5, &v, 1, MSG_DONTWAIT, &cut), EOPNOTSUPP) && ncame == 23 && !fds[5].nowait);
 CASE("accepted-dontwait-send", is(__pouch_pair_send(5, &one, 1, MSG_DONTWAIT), EOPNOTSUPP) && !sunk);
 CASE("accepted-no-real-length", is(__pouch_pair_recv(5, &v, 1, MSG_TRUNC, &cut), EOPNOTSUPP) && ncame == 23);
 v.iov_len = 23;
 CASE("accepted-waitall", __pouch_pair_recv(5, &v, 1, MSG_WAITALL, &cut) == 23 && !memcmp(got, "456789abcdefghijklmnopq", 23) && !stuck);
 fds[5].nowait = 1;
 CASE("accepted-dontwait-already", is(__pouch_pair_recv(5, &v, 1, MSG_DONTWAIT, &cut), EAGAIN) && !stuck);
 CASE("accepted-send", __pouch_pair_send(5, &(struct iovec){ big, sizeof big }, 1, 0) == (ssize_t)sizeof big);
 CASE("accepted-options", option(5, SO_TYPE) == SOCK_STREAM && option(5, SO_ERROR) == 0 && option(5, SO_SNDBUF) == -1 && errno == ENOPROTOOPT);
 struct { int pid; unsigned uid, gid; } who = { 0 }; socklen_t wl = sizeof who;
 CASE("accepted-peer", t_getsockopt(5, SOL_SOCKET, SO_PEERCRED, &who, &wl) == 0 && who.pid == 77 && who.uid == 1000 && who.gid == 1001);

 pair(SOCK_SEQPACKET);
 CASE("pair-options", option(p[0], SO_TYPE) == SOCK_SEQPACKET && option(p[0], SO_SNDBUF) == 65536 && option(p[0], SO_DOMAIN) == AF_UNIX);
 pair(SOCK_STREAM); wl = sizeof who;
 CASE("pair-peer", option(p[0], SO_RCVBUF) == 32768 && is(t_getsockopt(p[0], SOL_SOCKET, SO_PEERCRED, &who, &wl), ENOPROTOOPT));
 fds[q].kind = PIPE;
 CASE("options-no-socket", option(q, SO_TYPE) == -1 && errno == ENOTSOCK && is(t_getsockopt(q, SOL_SOCKET, SO_PEERCRED, &who, &wl), ENOTSOCK));
 reset();
 printf("tests=%d failures=%d\n", checks, failures); return !!failures;
}

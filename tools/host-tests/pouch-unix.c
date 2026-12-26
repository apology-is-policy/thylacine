/* Pouch's AF_UNIX sockets by name over a small model of the kernel: hyphae, the posts and
 * connections of /srv, a descriptor's flags and rights, and the move of one number onto
 * another. The libc files are the series' own (tools/test-pouch-unix.py). At every kernel
 * call that a bind(2) or connect(2) makes, the socket's own number has to be somebody's; and
 * at every one another thread may take it. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "syscall.h"
#include "_pouch_fd.h"
#include "_pouch_net.h"
#include "_pouch_pair.h"
#include "_pouch_unix.h"
#include "_pouch_fs.h"

enum { NONE, END, POST, CLIENT, ACCEPTED, DIR, ROOT, FILE9, PIPE };
#define FDS 32
#define RW 3
static struct fd { int kind, hypha, side, post, bulk, rights, nowait, cloexec; long ino; } fds[FDS], loot;
static struct { int ends[2], waiting; long cap; } hy[FDS * 4];
static struct { char name[80]; int bulk, bytes, calls; } posts[8];
static int nhy, nposts, watch, unowned, stuck, numbers = FDS;
static long fail_nonblock, fail_open, fail_file, fail_create, fail_accept, fail_dup, objects;
/* The next call is a cancellation point; a cancellation comes at the cancel_at-th, or
 * behind the number of the late-th open, too late to end it, or a
 * signal whose handler leaves by a jump at the jump_at-th; opens that wait for a server and
 * were no point, or did not let a signal in. When the kernel then answers EINTR is not
 * modelled: before the open is asked for, or when the service has answered. */
int mock_cp, mock_records; static int cancel_at, jump_at, late, unmarked, pending, state;
static jmp_buf away;
int mock_state(int now, int *old) { if (old) *old = state; state = now; return 0; }
void mock_testcancel(void) { if (pending && state == PTHREAD_CANCEL_ENABLE) pthread_exit(0); }
struct sigaction __pouch_sigtab[NSIG];

static long device(int kind) { return kind == END ? 7 : kind <= ACCEPTED ? 8 : 9; }   /* the hyphae's, /srv's, any other */
static int live(long fd) { return fd >= 0 && fd < FDS && fds[fd].kind != NONE; }
static long lowest(void) { for (int i = 3; i < numbers; i++) if (fds[i].kind == NONE) return i; return -EMFILE; }
static long make(int kind) {
 long i = lowest(); if (i < 0) return i;
 memset(&fds[i], 0, sizeof fds[i]); fds[i].kind = kind; fds[i].rights = RW | 8;
 fds[i].ino = kind == CLIENT || kind == ACCEPTED ? 0 : ++objects;   /* they all have one */
 return i;
}
static long k_close(long fd) {
 if (!live(fd)) return -EBADF;
 if (fds[fd].kind == END) hy[fds[fd].hypha].ends[fds[fd].side]--;
 fds[fd].kind = NONE; return 0;
}
/* Before the steal_at-th step of the call that is watched, another thread closes the
 * socket; and opens a file, or makes a socket, on that number; or it binds or connects it.
 * An object of /srv may have the number that a hypha has on its own device. */
enum { GONE, A_FILE, ANOTHER, BOUND, JOINED, THIEVES };
static int steal_at, thief, stolen, say_at, since;
static void steal(void) {
 since++;   /* or it says both flags of the descriptor, before the say_at-th */
 if (say_at && live(watch) && !--say_at) fds[watch].cloexec = fds[watch].nowait = 1, since = 0;
 if (!steal_at || !live(watch) || --steal_at) return;
 struct fd n = { .rights = RW | 8, .ino = ++objects };
 if (thief == A_FILE) n.kind = PIPE;
 if (thief == ANOTHER) { n.kind = END; n.rights = 8; n.hypha = nhy; hy[nhy].ends[0] = 1; hy[nhy++].cap = 4096; }
 if (thief >= BOUND) { n.kind = thief == BOUND ? POST : CLIENT; n.ino = fds[watch].ino; }
 k_close(watch); fds[watch] = loot = n; stolen = 1;
}
static int named(const char *s, size_t n) {
 for (int i = 0; i < nposts; i++) if (strlen(posts[i].name) == n && !memcmp(posts[i].name, s, n)) return i;
 return -1;
}
static long k_open(long dir, const char *path, size_t n, long mode, int cp) {
 if (dir >= 0 || n > 5) unmarked += !cp || !(mode & 0x2000);
 mode &= ~0x2000L;
 if (fail_open) return fail_open;
 if (dir >= 0) {
  if (fail_file) return fail_file;
  if (!live(dir) || fds[dir].kind != ROOT) return -EBADF;
  return n == 3 && !memcmp(path, "ctl", 3) && mode == 2 ? make(FILE9) : -ENOENT;
 }
 if (n == 4 && !memcmp(path, "/srv", 4)) return make(DIR);
 if (n < 6 || memcmp(path, "/srv/", 5)) return -ENOENT;
 int p = named(path + 5, n - 5);
 if (p < 0) return -ENOENT;
 long fd = make(mode == 2 ? CLIENT : ROOT);
 if (fd >= 0 && mode == 2) { fds[fd].post = p; posts[p].calls++; }
 return fd;
}
static long k_create(long dir, const char *name, size_t n, long perm) {
 if (!live(dir) || fds[dir].kind != DIR || n > 64) return -EINVAL;
 if (fail_create) return fail_create;
 if (named(name, n) >= 0) return -1;
 long fd = make(POST); if (fd < 0) return fd;
 memcpy(posts[nposts].name, name, n); posts[nposts].name[n] = 0; posts[nposts].calls = 0;
 posts[nposts].bytes = (perm & 0x02000000) != 0; posts[nposts].bulk = (perm & 0x01000000) != 0;
 fds[fd].post = nposts++; return fd;
}
static long k_accept(long fd) {
 if (!live(fd) || fds[fd].kind != POST) return -1;
 if (fail_accept) return fail_accept;
 if (!posts[fds[fd].post].calls) { if (fds[fd].nowait) return -EAGAIN; stuck++; return -EINTR; }
 long s = make(ACCEPTED); if (s >= 0) { posts[fds[fd].post].calls--; fds[s].post = fds[fd].post; }
 return s;
}
/* Bytes: a descriptor's rights first, as the kernel looks; a post is no file at all. */
static long k_bytes(long fd, int right, int at) {
 if (!live(fd) || fds[fd].kind == POST || !(fds[fd].rights & right)) return -EBADF;
 if (at && fds[fd].kind != FILE9) return -1;
 return 7;
}
static long k_vector(const long *a) {
 if ((a[4] & 2) && a[3] < 0) return -EINVAL;
 if ((a[4] & 2) && a[3] >= 1L << 58) { long r = k_bytes(a[0], a[4] & 1 ? 2 : 1, 0); return r < 0 ? r : -ENOTSOCK; }
 return k_bytes(a[0], a[4] & 1 ? 2 : 1, (a[4] & 2) != 0);
}
static long k_seek(long fd) { return !live(fd) || fds[fd].kind == POST ? -EBADF : fds[fd].kind == FILE9 ? 5 : -1; }
static long k_sync(long fd) {
 if (!live(fd) || fds[fd].kind == POST || !(fds[fd].rights & RW)) return -EBADF;
 return fds[fd].kind == FILE9 ? 0 : -EOPNOTSUPP;
}
static int hung(long fd) { return fds[fd].kind == END && !hy[fds[fd].hypha].ends[!fds[fd].side]; }

long mock_syscall(long nr, ...) {
 long a[5]; va_list ap; va_start(ap, nr); for (int i = 0; i < 5; i++) a[i] = va_arg(ap, long); va_end(ap);
 int cp = mock_cp; mock_cp = 0;
 if (cp && jump_at && !--jump_at) longjmp(away, 1);
 if (cp && cancel_at && !--cancel_at) pending = 1;
 if (cp) mock_testcancel();
 if (cp && pending && state == PTHREAD_CANCEL_MASKED) { state = PTHREAD_CANCEL_DISABLE; return -ECANCELED; }
 steal();
 if (watch && !live(watch)) unowned++;
 switch (nr) {
 case SYS_close: return k_close(a[0]);
 case SYS_open: { long n = k_open(a[0], (const char *)a[1], (size_t)a[2], a[3], cp); if (n >= 0 && late && !--late) pending = 1; return n; }
 case SYS_walk_create: return a[3] == 0 ? k_create(a[0], (const char *)a[1], (size_t)a[2], a[4]) : -EINVAL;
 case SYS_srv_accept: return k_accept(a[0]);
 case SYS_thyla_handle_flags_get: return live(a[0]) ? fds[a[0]].cloexec | (fds[a[0]].nowait ? 0x400 : 0) : -EBADF;
 case SYS_thyla_handle_flags_set: if (!live(a[0])) return -EBADF; fds[a[0]].cloexec = a[1] & 1; return 0;
 case SYS_thyla_set_nonblock:
  if (fail_nonblock) return fail_nonblock;
  if (!live(a[0])) return -EBADF;
  fds[a[0]].nowait = a[1] != 0; return 0;
 case SYS_thyla_dup: {
  long n = fail_dup ? fail_dup : live(a[0]) && a[1] ? make(NONE + 1) : -1;
  if (n < 0) return -1;
  fds[n] = fds[a[0]]; fds[n].rights &= (int)a[1]; fds[n].cloexec = fds[n].nowait = 0;
  if (fds[n].kind == END) hy[fds[n].hypha].ends[fds[n].side]++;
  return n;
 }
 case SYS_thyla_handle_dup_to:
  if (!live(a[0]) || a[1] < 0 || a[1] >= FDS || a[0] == a[1] || !(a[2] & 4)) return -EINVAL;
  if ((a[2] & 8) && (!live(a[1]) || device(fds[a[1]].kind) != a[3] || fds[a[1]].ino != a[4])) return -ESTALE;
  if (live(a[1])) k_close(a[1]);
  fds[a[1]] = fds[a[0]]; fds[a[1]].cloexec = a[2] & 1; fds[a[0]].kind = NONE; return a[1];
 case SYS_poll: { struct pollfd *p = (void *)a[0]; p->revents = live(p->fd) && hung(p->fd) ? POLLHUP : 0; return p->revents != 0; }
 case SYS_thyla_fd_devclass: return !live(a[0]) || fds[a[0]].kind == POST ? -EBADF : fds[a[0]].kind == END ? 'y' : fds[a[0]].kind <= ACCEPTED ? 's' : 'M';
 case SYS_read: return k_bytes(a[0], 1, 0);
 case SYS_write: return k_bytes(a[0], 2, 0);
 case SYS_pread: return k_bytes(a[0], 1, 1);
 case SYS_pwrite: return k_bytes(a[0], 2, 1);
 case SYS_thyla_vector_io: return k_vector(a);
 case SYS_lseek: return k_seek(a[0]);
 case SYS_thyla_fsync: return k_sync(a[0]);
 case SYS_srv_peer:
  if (!live(a[0]) || fds[a[0]].kind != ACCEPTED) return -1;
  ((unsigned long *)a[1])[0] = 77; ((unsigned *)a[1])[6] = 1000; ((unsigned *)a[1])[7] = 1001; return 0;
 }
 stuck++; return -ENOSYS;
}
long mock_ret(long r) { if (r < 0) { errno = (int)-r; return -1; } return r; }
long __pouch_hypha(long flags, long queue, int fd[2]) {
 steal();
 if (watch && !live(watch)) unowned++;
 long a = make(END), b;
 if (a < 0) return a;
 if ((b = make(END)) < 0) { fds[a].kind = NONE; return b; }
 fds[a].hypha = fds[b].hypha = nhy; fds[b].side = 1; fds[a].cloexec = fds[b].cloexec = (int)(flags & 1);
 hy[nhy].ends[0] = hy[nhy].ends[1] = 1; hy[nhy].cap = queue; hy[nhy++].waiting = 0;
 fd[0] = (int)a; fd[1] = (int)b; return 0;
}
int mock_fstat(int fd, struct stat *st) {
 steal();
 if (!live(fd)) { errno = EBADF; return -1; }
 memset(st, 0, sizeof *st); int k = fds[fd].kind;
 st->st_mode = (mode_t)(k == PIPE ? S_IFIFO | 0600 : k >= DIR ? S_IFREG | 0666 : S_IFSOCK | 0666);
 st->st_blksize = (blksize_t)(k == END ? hy[fds[fd].hypha].cap / 2 : 4096);
 st->st_dev = (dev_t)device(k); st->st_ino = (ino_t)fds[fd].ino;
 st->st_size = k == END ? hy[fds[fd].hypha].waiting : 0; return 0;
}
int mock_stat(const char *path, struct stat *st) { (void)path; (void)st; stuck++; errno = ENOENT; return -1; }
int mock_fcntl(int fd, int cmd, ...) {
 long n = cmd != F_DUPFD_CLOEXEC || !live(fd) ? -EINVAL : fds[fd].kind != END ? -EACCES : make(END);
 if (n >= 0) { long ino = fds[n].ino; fds[n] = fds[fd]; fds[n].ino = ino; fds[n].cloexec = 1; hy[fds[n].hypha].ends[fds[n].side]++; }
 return (int)mock_ret(n);
}
int mock_poll(struct pollfd *p, nfds_t n, int ms) { (void)n; (void)ms; p->revents = live(p->fd) && hung(p->fd) ? POLLHUP : 0; return p->revents != 0; }
void __pouch_name_none(struct sockaddr *a, socklen_t *n) { if (n) { a->sa_family = AF_UNIX; *n = 2; } }

static int failures, checks;
#define CASE(name, expr) do { ++checks; int ok = (expr); printf("%s %s\n", ok ? "PASS" : "FAIL", name); failures += !ok; } while (0)
static int open_now(void) { int n = 0; for (int i = 0; i < FDS; i++) n += fds[i].kind != NONE; return n; }
static void reset(void) {
 memset(fds, 0, sizeof fds); memset(hy, 0, sizeof hy); memset(posts, 0, sizeof posts);
 nhy = nposts = watch = unowned = stuck = 0; numbers = FDS; errno = EDOM; objects = 0;
 fail_nonblock = fail_open = fail_file = fail_create = fail_accept = fail_dup = 0;
 mock_cp = mock_records = cancel_at = jump_at = late = pending = unmarked = steal_at = stolen = say_at = 0;
 state = PTHREAD_CANCEL_ENABLE;
}
static int is(int r, int e) { return r == -1 && errno == e; }
static int kind(int fd) { struct pouch_pair p; return __pouch_pair_of(fd, &p) < 0 ? -1 : (int)p.kind; }
static struct sockaddr_un un;
static socklen_t name(const char *s) { memset(&un, 0x5a, sizeof un); un.sun_family = AF_UNIX; memcpy(un.sun_path, s, strlen(s) + 1); return sizeof un; }
static int named_call(int (*f)(int, const struct sockaddr *, socklen_t), int fd, const char *s) {
 socklen_t n = name(s); watch = fd; int r = f(fd, (void *)&un, n); watch = 0; return r;
}
static int binds(int fd, const char *s) { return named_call(t_bind, fd, s); }
static int connects(int fd, const char *s) { return named_call(t_connect, fd, s); }
static int sock(int flags) { return t_socket(AF_UNIX, SOCK_STREAM | flags, 0); }
static int buffer(int fd, int name_, int size) { return t_setsockopt(fd, SOL_SOCKET, name_, &size, sizeof size); }
static int option(int fd, int name_) { int v = -9; socklen_t n = sizeof v; return t_getsockopt(fd, SOL_SOCKET, name_, &v, &n) == 0 && n == sizeof v ? v : -1; }
/* The call that `thief` meets at each of its steps, the MOVE too: it fails, what the thief
 * has there stays, and nothing of the call's own does. */
enum { BIND, CONNECT, TO_A_FILE, LARGE };
static int step(int call, int fd) {
 watch = fd;
 int r = call == BIND ? binds(fd, "new") : call == CONNECT ? connects(fd, "svc") : call == TO_A_FILE ? connects(fd, "svc/ctl") : buffer(fd, SO_SNDBUF, 1 << 20);
 watch = 0; return r;
}
static int robbed(int call, int how) {
 int bound = EINVAL, joined = call == CONNECT || call == TO_A_FILE ? EISCONN : EINVAL;
 for (int n = 3; ; n++) {   /* the second step is the first that sees which socket it is */
  reset(); binds(sock(0), "svc"); int fd = sock(SOCK_NONBLOCK), before = open_now();
  steal_at = n; thief = how; int r = step(call, fd), e = errno; steal_at = 0;
  if (!stolen) return r == 0 && n > 7 && open_now() == before;
  if (how == GONE ? live(fd) || open_now() != before - 1 : memcmp(&fds[fd], &loot, sizeof loot) || open_now() != before) return 0;
  if (n < 5) { if (r != -1 && call != LARGE) return 0; }
  else if (r != -1 || e != (how == JOINED ? joined : how == BOUND ? bound : EBADF)) return 0;   /* also where the call's own object had the free number */
 }
}
/* What another thread says of the descriptor while the call goes on is not lost, but in the
 * one step, the MOVE itself. */
static int told(int call) {
 for (int n = 1; ; n++) {
  reset(); binds(sock(0), "svc"); int fd = sock(0), before = open_now();
  say_at = n; if (step(call, fd) != 0 || open_now() != before) return 0;
  if (say_at) return n > 7;
  if (since && !(fds[fd].cloexec && fds[fd].nowait)) return 0;
 }
}
struct to { int fd; const char *name; };
static int said, why;
static void *connecting(void *p) { struct to *t = p; said = connects(t->fd, t->name); why = errno; return &t->fd; }
static int cancelled(int fd, const char *s) {
 struct to to = { fd, s }; pthread_t t; void *r = &to;
 return pthread_create(&t, 0, connecting, &to) == 0 && pthread_join(t, &r) == 0 && !r;
}

int main(void) {
 reset(); int s = sock(SOCK_CLOEXEC | SOCK_NONBLOCK);
 CASE("socket-is-one-number", s == 3 && open_now() == 1 && kind(s) == POUCH_UNIX_FRESH);
 CASE("socket-flags", fds[s].cloexec && fds[s].nowait);
 CASE("socket-may-not-read-nor-write", !(fds[s].rights & RW));
 int t = sock(0);
 CASE("socket-no-flags", !fds[t].cloexec && !fds[t].nowait);
 for (int i = 0; i < 20; i++) t = sock(0);
 CASE("more-than-eight", t >= 0 && open_now() == 22 && kind(t) == POUCH_UNIX_FRESH);
 CASE("socket-other-kinds", is(t_socket(AF_UNIX, SOCK_DGRAM, 0), EPROTONOSUPPORT) && is(t_socket(AF_UNIX, SOCK_STREAM, 1), EPROTONOSUPPORT) && is(t_socket(77, SOCK_STREAM, 0), EAFNOSUPPORT));
 for (int room = 0; room < 3; room++) {
  reset(); numbers = 3 + room; int r = sock(0);
  CASE("socket-no-number", room < 2 ? is(r, EMFILE) && open_now() == 0 : r == 3 && open_now() == 1);
 }
 reset(); fail_dup = -1; CASE("socket-no-second-number", is(sock(0), EMFILE) && open_now() == 0);
 reset(); fail_nonblock = -ENOMEM; CASE("socket-flag-fails", is(sock(SOCK_NONBLOCK), ENOMEM) && open_now() == 0);

 reset(); s = sock(SOCK_CLOEXEC | SOCK_NONBLOCK); t = sock(0);
 CASE("bind", binds(s, "/srv/one") == 0 && kind(s) == POUCH_UNIX_LISTENER && named("one", 3) == fds[s].post && posts[0].bytes && !posts[0].bulk);
 CASE("bind-keeps-the-flags", fds[s].cloexec && fds[s].nowait && open_now() == 2 && !unowned);
 CASE("bind-bare-name", binds(t, "two") == 0 && named("two", 3) == 1 && !fds[t].cloexec && !fds[t].nowait && open_now() == 2);
 CASE("bind-again", is(binds(s, "three"), EINVAL) && nposts == 2);
 t = sock(0);
 CASE("bind-taken", is(binds(t, "one"), EACCES) && kind(t) == POUCH_UNIX_FRESH && open_now() == 3);
 fail_create = -EMFILE; CASE("bind-no-number", is(binds(t, "four"), EMFILE) && open_now() == 3);
 fail_create = -ENOMEM; CASE("bind-no-memory", is(binds(t, "four"), ENOMEM) && kind(t) == POUCH_UNIX_FRESH);
 fail_create = 0; fail_open = -ENOMEM; CASE("bind-no-memory-for-srv", is(binds(t, "four"), ENOMEM));
 fail_open = -ENOENT; CASE("bind-no-srv", is(binds(t, "four"), EACCES)); fail_open = 0;
 char long_[80]; memset(long_, 'n', sizeof long_); long_[64] = 0;
 CASE("bind-longest-name", binds(t, long_) == 0 && named(long_, 64) == 2);
 t = sock(0); long_[64] = 'n'; long_[65] = 0;
 const char *bad[] = { "", "/srv/", "/tmp/x", "a/b", "a b", "a\n", "caf\xc3\xa9", long_ };
 for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CASE("bind-no-such-name", is(binds(t, bad[i]), EINVAL) && kind(t) == POUCH_UNIX_FRESH && nposts == 3);
 socklen_t n = name("fivesix"); n = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 4);
 CASE("bind-name-ends-with-the-length", t_bind(t, (void *)&un, n) == 0 && named("five", 4) == 3);
 t = sock(0); name("x"); un.sun_family = AF_INET;
 CASE("bind-other-family", is(t_bind(t, (void *)&un, sizeof un), EAFNOSUPPORT) && is(t_bind(t, 0, sizeof un), EFAULT) && is(t_bind(t, (void *)&un, 1), EINVAL));
 for (int room = 0; room < 3; room++) {
  reset(); s = sock(0); numbers = 4 + room; int r = binds(s, "one");
  CASE("bind-no-number-left", room < 2 ? is(r, EMFILE) && open_now() == 1 && !nposts : r == 0 && open_now() == 1);
 }
 reset(); fds[20].kind = PIPE; CASE("bind-no-socket", is(binds(20, "x"), ENOTSOCK) && is(binds(30, "x"), EBADF));

 reset(); s = sock(SOCK_CLOEXEC | SOCK_NONBLOCK); watch = s;
 CASE("large-buffer", buffer(s, SO_SNDBUF, 128 << 10) == 0 && kind(s) == POUCH_UNIX_FRESH && fds[s].cloexec && fds[s].nowait && open_now() == 1 && !unowned);
 CASE("large-buffer-twice", buffer(s, SO_RCVBUF, 1 << 20) == 0 && open_now() == 1);
 CASE("large-buffer-serves", binds(s, "big") == 0 && posts[0].bulk && posts[0].bytes);
 CASE("large-buffer-too-late", buffer(s, SO_SNDBUF, 1 << 20) == 0 && kind(s) == POUCH_UNIX_LISTENER);
 t = sock(0); CASE("small-buffer", buffer(t, SO_SNDBUF, (128 << 10) - 1) == 0 && binds(t, "small") == 0 && !posts[1].bulk);
 CASE("other-options", is(buffer(t, SO_RCVTIMEO, 1), ENOPROTOOPT) && is(buffer(t, SO_REUSEADDR, 1), ENOPROTOOPT));

 reset(); s = sock(0); t = sock(0);
 CASE("listen-unbound", is(t_listen(s, 5), EINVAL)); binds(s, "svc");
 CASE("listen", t_listen(s, 5) == 0 && t_listen(s, 0) == 0);
 CASE("accept-unbound", is(t_accept(t, 0, 0), EINVAL));
 CASE("connect", connects(t, "/srv/svc") == 0 && kind(t) == POUCH_UNIX_CONN && !fds[t].cloexec && !fds[t].nowait && open_now() == 2 && !unowned);
 CASE("connect-again", is(connects(t, "svc"), EISCONN) && is(connects(s, "svc"), EINVAL) && is(binds(t, "other"), EINVAL) && is(t_listen(t, 1), EINVAL));
 struct sockaddr_un who; n = sizeof who;
 CASE("accept-address-without-a-length", is(t_accept(s, (void *)&who, 0), EFAULT) && posts[0].calls == 1);
 fds[s].cloexec = fds[s].nowait = 1; memset(&who, 0, sizeof who); int c = t_accept(s, (void *)&who, &n);
 CASE("accept", c >= 0 && kind(c) == POUCH_UNIX_CONN && !fds[c].cloexec && !fds[c].nowait && n == 2 && who.sun_family == AF_UNIX);
 CASE("accept-nobody", is(t_accept(s, 0, 0), EAGAIN) && !stuck);
 posts[0].calls = 3; int d = t_accept4(s, 0, 0, SOCK_CLOEXEC | SOCK_NONBLOCK);
 CASE("accept-flags", d >= 0 && fds[d].cloexec && fds[d].nowait && is(t_accept4(s, 0, 0, 1), EINVAL) && posts[0].calls == 2);
 int now = open_now(); fail_nonblock = -EBADF;
 CASE("accept-flag-fails", is(t_accept4(s, 0, 0, SOCK_NONBLOCK), EBADF) && open_now() == now); fail_nonblock = 0;
 fail_accept = -1; CASE("accept-gone", is(t_accept(s, 0, 0), ECONNABORTED));
 fail_accept = -EINTR; CASE("accept-interrupted", is(t_accept(s, 0, 0), EINTR)); fail_accept = 0;
 CASE("accept-of-a-connection", is(t_accept(c, 0, 0), EINVAL) && is(t_accept(t, 0, 0), EINVAL));

 int f = sock(SOCK_CLOEXEC | SOCK_NONBLOCK); now = open_now();
 CASE("connect-nobody", is(connects(f, "/srv/nobody"), ECONNREFUSED) && kind(f) == POUCH_UNIX_FRESH && open_now() == now);
 fail_open = -EACCES; CASE("connect-may-not", is(connects(f, "svc"), EACCES));
 fail_open = -EMFILE; CASE("connect-no-number", is(connects(f, "svc"), EMFILE));
 fail_open = -EINTR; CASE("connect-told-eintr", is(connects(f, "svc"), EINTR) && is(connects(f, "svc/ctl"), EINTR)); fail_open = 0;
 fail_file = -EINTR; CASE("connect-to-a-file-told-eintr", is(connects(f, "svc/ctl"), EINTR) && open_now() == now && kind(f) == POUCH_UNIX_FRESH); fail_file = 0;
 for (int at = 1; at < 4; at++) {
  cancel_at = at; int r = cancelled(f, at == 3 ? "svc" : "svc/ctl"); if (at == 3) r = !r, cancel_at = 0;
  watch = pending = 0; CASE("connect-cancelled", r && open_now() == now && state == PTHREAD_CANCEL_ENABLE && (at == 3 ? kind(f) == POUCH_UNIX_CONN : kind(f) == POUCH_UNIX_FRESH));
 }
 CASE("every-open-of-a-service-is-a-point", !unmarked); k_close(f); f = sock(0);
 state = PTHREAD_CANCEL_DISABLE; cancel_at = 1;
 CASE("connect-with-cancellation-off", connects(f, "svc/ctl") == 0 && pending && state == PTHREAD_CANCEL_DISABLE && open_now() == now);
 pending = 0; state = PTHREAD_CANCEL_ENABLE; k_close(f); f = sock(SOCK_CLOEXEC | SOCK_NONBLOCK);
 for (int at = 0; at < 3; at++) {   /* nobody cancels, at the first open, at the second */
  state = PTHREAD_CANCEL_MASKED; cancel_at = at; int ended = cancelled(f, "svc/ctl");
  CASE("connect-with-cancellation-masked", !ended && open_now() == now && (at ? said == -1 && why == ECANCELED && state == PTHREAD_CANCEL_DISABLE && kind(f) == POUCH_UNIX_FRESH : !said && state == PTHREAD_CANCEL_MASKED));
  watch = pending = 0; state = PTHREAD_CANCEL_ENABLE; if (!at) { k_close(f); f = sock(0); }
 }
 for (int at = 1; at < 4; at++) {   /* behind the root's number, the file's, the connection's */
  late = at == 3 ? 1 : at; int r = cancelled(f, at == 3 ? "svc" : "svc/ctl");
  CASE("connect-cancelled-too-late", !late && pending && state == PTHREAD_CANCEL_ENABLE && open_now() == now && r == (at == 1) && (r ? kind(f) == POUCH_UNIX_FRESH : fds[f].kind == (at == 2 ? FILE9 : CLIENT)));
  watch = pending = 0; k_close(f); f = sock(SOCK_CLOEXEC | SOCK_NONBLOCK);
 }
 jump_at = 2; if (!setjmp(away)) connects(f, "svc/ctl");
 watch = 0; CASE("connect-left-by-a-jump", !jump_at && !mock_records && kind(f) == POUCH_UNIX_FRESH);
 for (int i = 0; i < FDS; i++) if (fds[i].kind == ROOT) k_close(i);   /* a jump leaves the root */
 state = PTHREAD_CANCEL_ENABLE;
 CASE("connect-no-such-file", is(connects(f, "/srv/svc/other"), ECONNREFUSED) && open_now() == now && kind(f) == POUCH_UNIX_FRESH);
 CASE("connect-bad-file", is(connects(f, "svc/a/b"), EINVAL) && is(connects(f, "svc/"), EINVAL) && is(connects(f, "/x"), EINVAL));
 fail_nonblock = -ENOMEM; CASE("connect-flag-fails", is(connects(f, "svc"), ENOMEM) && open_now() == now && kind(f) == POUCH_UNIX_FRESH); fail_nonblock = 0;
 CASE("connect-to-a-file", connects(f, "/srv/svc/ctl") == 0 && fds[f].kind == FILE9 && fds[f].cloexec && fds[f].nowait && open_now() == now && !unowned);

 int u = sock(0); struct { int pid; unsigned uid, gid; } id = { 0 }; socklen_t il = sizeof id;
 CASE("kinds", option(s, SO_ACCEPTCONN) == 1 && option(c, SO_ACCEPTCONN) == 0 && option(u, SO_ACCEPTCONN) == 0 && option(u, SO_TYPE) == SOCK_STREAM && option(t, SO_DOMAIN) == AF_UNIX && option(u, SO_ERROR) == 0);
 CASE("no-buffer-size", option(u, SO_SNDBUF) == -1 && errno == ENOPROTOOPT && option(s, SO_RCVBUF) == -1 && option(c, SO_RCVBUF) == -1);
 CASE("peer-of-the-accepted", t_getsockopt(c, SOL_SOCKET, SO_PEERCRED, &id, &il) == 0 && id.pid == 77 && id.uid == 1000 && id.gid == 1001);
 CASE("peer-of-the-client", is(t_getsockopt(t, SOL_SOCKET, SO_PEERCRED, &id, &il), ENOPROTOOPT));
 CASE("peer-of-nobody", is(t_getsockopt(u, SOL_SOCKET, SO_PEERCRED, &id, &il), ENOTCONN) && is(t_getsockopt(s, SOL_SOCKET, SO_PEERCRED, &id, &il), ENOTCONN) && is(t_getsockopt(30, SOL_SOCKET, SO_PEERCRED, &id, &il), EBADF));
 n = sizeof who; CASE("own-name", t_getsockname(u, (void *)&who, &n) == 0 && n == 2 && t_getsockname(c, (void *)&who, &n) == 0 && is(t_getsockname(s, (void *)&who, &n), EOPNOTSUPP));
 n = sizeof who; CASE("other-name", t_getpeername(t, (void *)&who, &n) == 0 && n == 2 && is(t_getpeername(u, (void *)&who, &n), ENOTCONN) && is(t_getpeername(s, (void *)&who, &n), ENOTCONN));

 int p[2]; reset(); __pouch_hypha(0, 4096, p);
 CASE("a-small-hypha-is-a-pair", kind(p[0]) == POUCH_UNIX_PAIR); hy[0].waiting = 1; k_close(p[1]);
 CASE("so-is-one-with-something-to-read", kind(p[0]) == POUCH_UNIX_PAIR); hy[0].waiting = 0;
 CASE("and-an-empty-one-is-nobodys", kind(p[0]) == POUCH_UNIX_FRESH);
 reset(); __pouch_hypha(0, 32768, p); k_close(p[1]);
 CASE("a-closed-pair-is-a-pair", kind(p[0]) == POUCH_UNIX_PAIR && is(binds(p[0], "x"), EINVAL) && is(connects(p[0], "x"), EISCONN));
 CASE("nothing-odd", !stuck);
 for (int call = BIND; call <= LARGE; call++) for (int how = GONE; how < THIEVES; how++) {
  static const char *const calls[] = { "bind", "connect", "connect-to-a-file", "large-buffer" }, *const what[] = { "gone", "a-file", "another", "bound", "connected" };
  char m[64]; snprintf(m, sizeof m, "%s-finds-it-%s", calls[call], what[how]); CASE(m, robbed(call, how));
 }
 CASE("large-buffer-hears-what-is-said", told(LARGE)); CASE("bind-hears-what-is-said", told(BIND));
 CASE("connect-hears-what-is-said", told(CONNECT)); CASE("connect-to-a-file-hears-what-is-said", told(TO_A_FILE));
 /* What a file's calls say of a socket. */
 reset(); s = sock(0); t = sock(0); binds(t, "file"); int c1 = sock(0); connects(c1, "file");
 int a1 = t_accept(t, 0, 0), end[2]; char b = 0; __pouch_hypha(0, 32 << 10, end);
 fds[20].kind = PIPE; fds[20].rights = RW; fds[21].kind = FILE9; fds[21].rights = 2;
 CASE("bytes", t_read(c1, &b, 1) == 7 && t_write(c1, &b, 1) == 7 && t_read(a1, &b, 1) == 7 && t_write(end[0], &b, 1) == 7);
 struct iovec v1 = { &b, 1 };
 CASE("a-vector", t_readv(c1, &v1, 1) == 7 && t_writev(a1, &v1, 1) == 7 && t_preadv(21, &v1, 1, 0) < 0 && t_pwritev(21, &v1, 1, 0) == 7);
 CASE("a-vector-of-nobody", is((int)t_readv(s, &v1, 1), ENOTCONN) && is((int)t_writev(t, &v1, 1), ENOTCONN));
 CASE("a-vector-has-no-offset", is((int)t_preadv(c1, &v1, 1, 0), ESPIPE) && is((int)t_pwritev(s, &v1, 1, 0), ESPIPE) && is((int)t_preadv(s, &v1, 1, -1), EINVAL));
 CASE("a-vector-of-too-many", is((int)t_readv(c1, &v1, 1025), EINVAL) && is((int)t_writev(c1, &v1, -1), EINVAL));
 CASE("bytes-of-nobody", is((int)t_read(s, &b, 1), ENOTCONN) && is((int)t_write(s, &b, 1), ENOTCONN));
 CASE("bytes-of-a-listener", is((int)t_read(t, &b, 1), ENOTCONN) && is((int)t_write(t, &b, 1), ENOTCONN));
 fds[end[1]].rights = 8;
 CASE("bytes-of-an-end-without-rights", is((int)t_read(end[1], &b, 1), EBADF) && is((int)t_write(end[1], &b, 1), EBADF));
 CASE("a-vector-of-an-end-without-rights", is((int)t_readv(end[1], &v1, 1), EBADF) && is((int)t_writev(30, &v1, 1), EBADF));
 CASE("bytes-of-a-closed-number", is((int)t_read(30, &b, 1), EBADF) && is((int)t_write(30, &b, 1), EBADF) && is((int)t_read(21, &b, 1), EBADF));
 int each[] = { s, t, c1, a1, end[0], 20 };
 for (size_t i = 0; i < sizeof each / sizeof *each; i++) {
  CASE("no-offset", is((int)t_lseek(each[i], 0, SEEK_SET), ESPIPE) && is((int)t_pread(each[i], &b, 1, 0), ESPIPE) && is((int)t_pwrite(each[i], &b, 1, 0), ESPIPE));
  CASE("not-synced", is(t_fsync(each[i]), EINVAL) && is(t_fdatasync(each[i]), EINVAL));
 }
 CASE("a-file-has-one", t_lseek(21, 0, SEEK_CUR) == 5 && t_pwrite(21, &b, 1, 0) == 7 && t_fsync(21) == 0 && t_fdatasync(21) == 0);
 CASE("a-file-without-the-right", is((int)t_pread(21, &b, 1, 0), EBADF));
 CASE("a-closed-number", is((int)t_lseek(30, 0, SEEK_SET), EBADF) && is((int)t_pread(30, &b, 1, 0), EBADF) && is(t_fsync(30), EBADF) && is(t_fdatasync(30), EBADF));
 CASE("a-negative-offset", is((int)t_pread(s, &b, 1, -1), EINVAL) && is((int)t_pwrite(s, &b, 1, -1), EINVAL) && is(t_fsync(-1), EBADF));
 /* accept(2)'s wait, on a number that became somebody else's. */
 CASE("a-wait-on-no-listener-of-the-net", is(t_conv_wait(s, POLLIN), EBADF) && is(t_conv_wait(t, POLLIN), EBADF) && is(t_conv_wait(30, POLLIN), EBADF));
 /* And a socket's. */
 struct msghdr m = { .msg_iov = &v1, .msg_iovlen = 1 }; char by[16]; struct iovec v2 = { by, sizeof by }; struct msghdr m2 = { .msg_iov = &v2, .msg_iovlen = 1 };
 int joined[] = { c1, a1, end[0] };
 for (size_t i = 0; i < sizeof joined / sizeof *joined; i++) {
  n = sizeof who;
  CASE("sends", t_send(joined[i], &b, 1, 0) == 7 && t_sendmsg(joined[i], &m, MSG_NOSIGNAL) == 7 && t_sendto(joined[i], &b, 1, 0, 0, 0) == 7);
  CASE("receives", t_recv(joined[i], by, sizeof by, 0) == 7 && t_recvmsg(joined[i], &m2, 0) == 7 && t_recvfrom(joined[i], by, sizeof by, 0, (void *)&who, &n) == 7 && n == 0);
 }
 struct { int fd, says; } others[] = { { s, ENOTCONN }, { t, ENOTCONN }, { end[1], EBADF }, { 30, EBADF }, { 20, ENOTSOCK }, { 21, ENOTSOCK }, { 22, ENOTSOCK } };
 fds[22].kind = PIPE; fds[22].rights = 8;
 for (size_t i = 0; i < sizeof others / sizeof *others; i++) {
  int o = others[i].fd, e = others[i].says; socklen_t l = name("svc"); n = sizeof who;
  CASE("sends-not", is((int)t_send(o, &b, 1, 0), e) && is((int)t_send(o, &b, 0, 0), e) && is((int)t_sendmsg(o, &m, 0), e) && is((int)t_send(o, &b, 1, MSG_DONTWAIT), e));
  CASE("sends-not-to-an-address", o == end[1] ? is((int)t_sendto(o, &b, 1, 0, (void *)&un, l), EISCONN) : is((int)t_sendto(o, &b, 1, 0, (void *)&un, l), e));
  CASE("receives-not", is((int)t_recv(o, by, sizeof by, 0), e) && is((int)t_recvmsg(o, &m2, 0), e) && is((int)t_recvfrom(o, by, sizeof by, 0, (void *)&who, &n), e) && is((int)t_recv(o, by, sizeof by, MSG_WAITALL), e));
 }
 printf("tests=%d failures=%d\n", checks, failures); return !!failures;
}

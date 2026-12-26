/* tools/test-pouch-net.py: what the C library's socket calls need of the rest of it, and the
 * way to src/proc.rs. Compiled by tools/host-tests/netd/build.rs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include "syscall.h"
#include "lookup.h"
#include "stdio_impl.h"
#include "_pouch_fs.h"
#include "_pouch_pair.h"
#include "_pouch_signal.h"

extern long k_open(const char *path, size_t len, unsigned omode);
extern long k_close(int fd);
extern long k_read(int fd, void *b, size_t n, long at, int positioned);
extern long k_write(int fd, const void *b, size_t n, long at, int positioned);
extern long k_stat(int fd, const char *path, size_t len, void *st);
extern long k_poll(struct pollfd *p, size_t n, int ms);
extern long k_nonblock(int fd, int on);
extern long k_dup(int fd, long to, long flags);
extern long k_flags(int fd, long set);
extern long k_devclass(int fd);
extern long k_peer(int fd, void *info);
extern long k_unknown(long n);
extern long long k_now(void);
extern void k_mapped(int by);
extern int k_cancelled(void);
/* The host's own, whose jmp_buf is not musl's; 512 bytes hold any. */
extern int _setjmp(void *) __attribute__((__returns_twice__));
extern void _longjmp(void *, int) __attribute__((__noreturn__));

#include "_pouch_fd.h"
#include "pouch-vector.h"

long host_call(long n, long a, long b, long c, long d, long e)
{
	switch (n) {
	case SYS_open:
		if (a != -1) break;
		return k_open((void *)b, (size_t)c, (unsigned)d);
	case SYS_close:  return k_close((int)a);
	case SYS_read:   return k_read((int)a, (void *)b, (size_t)c, 0, 0);
	case SYS_write:  return k_write((int)a, (void *)b, (size_t)c, 0, 0);
	case SYS_pread:  return k_read((int)a, (void *)b, (size_t)c, d, 1);
	case SYS_pwrite: return k_write((int)a, (void *)b, (size_t)c, d, 1);
	case SYS_thyla_vector_io:
		return kvec((int)a, (void *)b, (unsigned long)c, d, e, k_read, k_write);
	case SYS_fstat:  return k_stat((int)a, 0, 0, (void *)b);
	case SYS_thyla_stat: return k_stat(-1, (void *)a, (size_t)b, (void *)c);
	case SYS_poll:   return k_poll((void *)a, (size_t)b, (int)c);
	case SYS_thyla_set_nonblock:     return k_nonblock((int)a, (int)b);
	case SYS_thyla_handle_dup_to:    return k_dup((int)a, b, c);
	case SYS_thyla_handle_flags_get: return k_flags((int)a, -1);
	case SYS_thyla_handle_flags_set: return k_flags((int)a, b);
	case SYS_thyla_fd_devclass:      return k_devclass((int)a);
	case SYS_srv_peer:               return k_peer((int)a, (void *)b);
	}
	return k_unknown(n);
}

/* ---- cancellation, as src/thread/pthread_cancel.c has it. Whether somebody asked for it
 * is k_cancelled's to say; a thread that ends so does it out of ty_try. */

static _Thread_local struct {
	int state;
	struct __ptcb *cleanup;
	long out[64] __attribute__((__aligned__(16)));
} self;

static long cancel(void)
{
	if (self.state != PTHREAD_CANCEL_ENABLE) {
		self.state = PTHREAD_CANCEL_DISABLE;
		return -ECANCELED;
	}
	/* As pthread_exit has it: what the handlers call is cancelled no more. */
	self.state = PTHREAD_CANCEL_DISABLE;
	while (self.cleanup) {
		struct __ptcb *cb = self.cleanup;
		self.cleanup = cb->__next;
		cb->__f(cb->__x);
	}
	_longjmp(self.out, 1);
}

long (__syscall_cp)(long n, long a, long b, long c, long d, long e, long f)
{
	if (self.state == PTHREAD_CANCEL_DISABLE || (self.state && n == SYS_close))
		return host_call(n, a, b, c, d, e);
	if (k_cancelled()) return cancel();
	long r = host_call(n, a, b, c, d, e);
	return r == -EINTR && k_cancelled() ? cancel() : r;
}

void __pthread_testcancel(void)
{
	if (self.state == PTHREAD_CANCEL_ENABLE && k_cancelled()) cancel();
}

void pthread_testcancel(void) { __pthread_testcancel(); }

int __pthread_setcancelstate(int new, int *old)
{
	if (old) *old = self.state;
	self.state = new;
	return 0;
}

int pthread_setcancelstate(int new, int *old) { return __pthread_setcancelstate(new, old); }

/* *r = f(a[0], ...), or 1 if the thread was cancelled in it. */
int ty_try(long (*f)(long, long, long, long, long, long), const long *a, long *r)
{
	self.cleanup = 0;
	if (_setjmp(self.out)) {
		self.state = PTHREAD_CANCEL_ENABLE;
		return 1;
	}
	*r = f(a[0], a[1], a[2], a[3], a[4], a[5]);
	return 0;
}

static _Thread_local int err;
int *___errno_location(void) { return &err; }
int *__errno_location(void)  { return &err; }

int ty_errno(void) { return err; }

int close(int fd)
{
	long r = __syscall_cp(SYS_close, fd);
	return (int)__syscall_ret(r == -EINTR ? 0 : r);
}

/* The one way /net/dns is opened. */
int open(const char *path, int flags, ...)
{
	if (flags != (O_RDWR|O_CLOEXEC)) return (int)k_unknown(SYS_open);
	return (int)__syscall_ret(k_open(path, strlen(path), 2));
}

/* No /etc/hosts and no /etc/services, as on the device. */
FILE *__fopen_rb_ca(const char *path, FILE *f, unsigned char *b, size_t n)
{
	errno = ENOENT;
	return 0;
}

int __fclose_ca(FILE *f) { return (int)k_unknown(-3); }

void *__mmap(void *at, size_t n, int prot, int flags, int fd, off_t off)
{
	void *p = malloc(n);
	k_mapped(1);
	return p ? p : MAP_FAILED;
}

int __munmap(void *p, size_t n)
{
	k_mapped(-1);
	free(p);
	return 0;
}

void _pthread_cleanup_push(struct __ptcb *cb, void (*f)(void *), void *x)
{
	cb->__f = f;
	cb->__x = x;
	cb->__next = self.cleanup;
	self.cleanup = cb;
}

void _pthread_cleanup_pop(struct __ptcb *cb, int run)
{
	self.cleanup = cb->__next;
	if (run) cb->__f(cb->__x);
}

struct sigaction __pouch_sigtab[_NSIG];

int clock_gettime(clockid_t which, struct timespec *t)
{
	long long now = k_now();
	t->tv_sec = now / 1000000000;
	t->tv_nsec = now % 1000000000;
	return 0;
}

void __lock(volatile int *l)   { while (__sync_lock_test_and_set(l, 1)); }
void __unlock(volatile int *l) { __sync_lock_release(l); }

unsigned long __pouch_sigset_to_note(const sigset_t *s) { return (unsigned long)k_unknown(-1); }
unsigned long __pouch_note_mask_hold(void) { return (unsigned long)k_unknown(-4); }  /* a wait past 24.8 days */

int __get_resolv_conf(struct resolvconf *c, char *s, size_t n) { return (int)k_unknown(-2); }

/* The resolver's sender with one question, to `servers` addresses at once. */
int ty_ask(const unsigned char (*ip)[4], int servers, const unsigned char *q, int ql,
           unsigned char *a, int room)
{
	struct resolvconf c = { .nns = servers, .attempts = 2, .ndots = 1, .timeout = 3 };
	int n = 0;
	for (int i = 0; i < servers; i++) {
		c.ns[i].family = AF_INET;
		memcpy(c.ns[i].addr, ip[i], 4);
	}
	if (__res_msend_rc(1, &q, &ql, &a, &n, room, &c) < 0) return -1;
	return n;
}

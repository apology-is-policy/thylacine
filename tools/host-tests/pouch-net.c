/* tools/test-pouch-net.py: what the C library's socket calls need of the rest of it, and the
 * way to src/proc.rs. Compiled by tools/host-tests/netd/build.rs. */
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include "syscall.h"
#include "lookup.h"
#include "_pouch_fs.h"
#include "_pouch_socket.h"

extern long k_open(const char *path, size_t len, unsigned omode);
extern long k_close(int fd);
extern long k_read(int fd, void *b, size_t n, long at, int positioned);
extern long k_write(int fd, const void *b, size_t n, long at, int positioned);
extern long k_stat(int fd, const char *path, size_t len, void *st);
extern long k_poll(struct pollfd *p, size_t n, int ms);
extern long k_nonblock(int fd, int on);
extern long k_dup(int fd, long to, long flags);
extern long k_flags(int fd, long set);
extern long k_unknown(long n);
extern long long k_now(void);
extern void k_mapped(int by);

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
	case SYS_fstat:  return k_stat((int)a, 0, 0, (void *)b);
	case SYS_thyla_stat: return k_stat(-1, (void *)a, (size_t)b, (void *)c);
	case SYS_poll:   return k_poll((void *)a, (size_t)b, (int)c);
	case SYS_thyla_set_nonblock:     return k_nonblock((int)a, (int)b);
	case SYS_thyla_handle_dup_to:    return k_dup((int)a, b, c);
	case SYS_thyla_handle_flags_get: return k_flags((int)a, -1);
	case SYS_thyla_handle_flags_set: return k_flags((int)a, b);
	}
	return k_unknown(n);
}

long (__syscall_cp)(long n, long a, long b, long c, long d, long e, long f)
{
	return host_call(n, a, b, c, d, e);
}

static _Thread_local int err;
int *___errno_location(void) { return &err; }
int *__errno_location(void)  { return &err; }

int ty_errno(void) { return err; }

int close(int fd)
{
	if (fd >= 0 && fd & POUCH_SOCK_TAG) return pouch_sock_close(fd);
	return (int)__syscall_ret(__syscall(SYS_close, fd));
}

int open(const char *path, int flags, ...)
{
	return (int)__syscall_ret(k_unknown(SYS_open));
}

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
}

void _pthread_cleanup_pop(struct __ptcb *cb, int run)
{
	if (run) cb->__f(cb->__x);
}

int pthread_setcancelstate(int new, int *old)
{
	if (old) *old = 0;
	return 0;
}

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

int __get_resolv_conf(struct resolvconf *c, char *s, size_t n) { return (int)k_unknown(-2); }

/* The resolver's sender with one server and one question. */
int ty_ask(unsigned char ip[4], const unsigned char *q, int ql, unsigned char *a, int room)
{
	struct resolvconf c = { .nns = 1, .attempts = 2, .ndots = 1, .timeout = 3 };
	int n = 0;
	c.ns[0].family = AF_INET;
	memcpy(c.ns[0].addr, ip, 4);
	if (__res_msend_rc(1, &q, &ql, &a, &n, room, &c) < 0) return -1;
	return n;
}

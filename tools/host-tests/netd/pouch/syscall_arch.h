/* The seam under test: a system call goes to ../pouch-net.c, which hands it to src/proc.rs. */
#include <errno.h>

#define POUCH_SYSCALL_UNIMPL 0xFFFF
#define __SYSCALL_LL_E(x) (x)
#define __SYSCALL_LL_O(x) (x)

long host_call(long n, long a, long b, long c, long d, long e);

static inline long __syscall0(long n) { return host_call(n, 0, 0, 0, 0, 0); }
static inline long __syscall1(long n, long a) { return host_call(n, a, 0, 0, 0, 0); }
static inline long __syscall2(long n, long a, long b) { return host_call(n, a, b, 0, 0, 0); }
static inline long __syscall3(long n, long a, long b, long c)
{
	return host_call(n, a, b, c, 0, 0);
}
static inline long __syscall4(long n, long a, long b, long c, long d)
{
	return host_call(n, a, b, c, d, 0);
}
static inline long __syscall5(long n, long a, long b, long c, long d, long e)
{
	return host_call(n, a, b, c, d, e);
}
static inline long __syscall6(long n, long a, long b, long c, long d, long e, long f)
{
	return host_call(f ? -6 : n, a, b, c, d, e);
}
static inline long __syscall7(long n, long a, long b, long c, long d, long e, long f, long g)
{
	return host_call(f || g ? -7 : n, a, b, c, d, e);
}

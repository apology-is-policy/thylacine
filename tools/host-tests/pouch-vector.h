/* SYS_VECTOR_IO for the C library's host tests: the model of the kernel's one-buffer calls,
 * over a vector. As sys_vector_io (kernel/syscall.c): judged whole before a byte moves, and
 * one transfer. ASan sees each entry touched, so a wrong one is a report and no EFAULT. */
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#define KVEC_MAX   1040
#define KVEC_WRITE 1
#define KVEC_AT    2

static long kvec(int fd, const struct iovec *v, unsigned long cnt, long off, long flags,
                 long (*rd)(int, void *, size_t, long, int),
                 long (*wr)(int, const void *, size_t, long, int))
{
	int at = (flags & KVEC_AT) != 0;
	size_t total = 0, done = 0;
	if ((flags & ~(long)(KVEC_WRITE | KVEC_AT)) || (at ? off < 0 : off != 0)) return -EINVAL;
	if (cnt > KVEC_MAX) return -EINVAL;
	for (unsigned long i = 0; i < cnt; i++) {
		if (v[i].iov_len > (size_t)LONG_MAX - total) return -EINVAL;
		total += v[i].iov_len;
	}
	/* What is said to be free and is not would be asked for here: a test has no such room. */
	char *m = malloc(total ? total : 1);
	if (!m) return -EFAULT;
	if (flags & KVEC_WRITE)
		for (unsigned long i = 0; i < cnt; done += v[i++].iov_len)
			if (v[i].iov_len) memcpy(m + done, v[i].iov_base, v[i].iov_len);
	long r = flags & KVEC_WRITE ? wr(fd, m, total, off, at) : rd(fd, m, total, off, at);
	if (!(flags & KVEC_WRITE) && r > 0)
		for (unsigned long i = 0; done < (size_t)r; i++) {
			size_t n = v[i].iov_len < (size_t)r - done ? v[i].iov_len : (size_t)r - done;
			if (n) memcpy(v[i].iov_base, m + done, n);
			done += n;
		}
	free(m);
	return r;
}

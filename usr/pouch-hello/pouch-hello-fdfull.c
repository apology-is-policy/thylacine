/* Guest witness for the 9P fid table (ARCH 21.12); tools/interactive/
 * ls-fid-table.exp runs it as uid 1000. It judges nothing: each line starts
 * "FDFULL:" and the scenario reads the counts and the errno.
 *   <file> census           open <file> until an open is refused, say how many
 *                           and the errno; close 8 and open once at once (their
 *                           replies are still owed, nothing else ran between),
 *                           say the errno; close them all, exit.
 *   <file> hold <n> <stop>  open <file> n times, say so, wait until <stop>
 *                           exists, close them all, exit. A second process
 *                           filling the table then meets the session's limit
 *                           before its own descriptor table's. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAXFD 4096

static int fds[MAXFD];
static int nfd;

static int fill(const char *src, int limit)
{
	int e = 0;
	while (nfd < limit) {
		int fd = open(src, O_RDONLY);
		if (fd < 0) {
			e = errno;
			break;
		}
		fds[nfd++] = fd;
	}
	return e;
}

static void release(void)
{
	while (nfd > 0)
		close(fds[--nfd]);
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[2], "census") == 0) {
		int e = fill(argv[1], MAXFD);
		printf("FDFULL: filled %d descriptors, then errno %d (%s)\n", nfd, e, strerror(e));
		if (nfd >= 8) {
			for (int i = 0; i < 8; i++)
				close(fds[--nfd]);
			int fd = open(argv[1], O_RDONLY);
			int re = fd < 0 ? errno : 0;
			if (fd >= 0)
				fds[nfd++] = fd;
			printf("FDFULL: reopen after 8 closes: errno %d\n", re);
		}
		fflush(stdout);
		release();
		printf("FDFULL: census done\n");
		return 0;
	}
	if (argc == 5 && strcmp(argv[2], "hold") == 0) {
		int want = atoi(argv[3]);
		if (want < 1 || want > MAXFD)
			want = 1;
		int e = fill(argv[1], want);
		printf("FDFULL: holding %d descriptors (errno %d)\n", nfd, e);
		fflush(stdout);
		struct stat st;
		while (stat(argv[4], &st) != 0)
			sleep(1);
		release();
		printf("FDFULL: hold done\n");
		return 0;
	}
	fprintf(stderr, "usage: pouch-hello-fdfull <file> census | <file> hold <n> <stopfile>\n");
	return 2;
}

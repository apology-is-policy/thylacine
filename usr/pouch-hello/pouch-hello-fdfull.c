/* Guest witness for the 9P fid table (ARCH 21.12); tools/interactive/
 * ls-fid-table.exp runs it as uid 1000. It judges nothing: each line starts
 * "FDFULL:" and the scenario reads the counts and the errno.
 *   <file> census   open <file> until an open is refused, say how many and the
 *                   errno; close 8 and open once at once (their replies are
 *                   still owed, nothing else ran between), say the errno;
 *                   close them all, exit.
 *   <file> duo <n>  open <file> n times close-on-exec and say so, then run
 *                   "<self> <file> census" as a child, which so meets the
 *                   session's limit before its own descriptor table's; wait
 *                   for it, close them all, say how it went. The holder waits
 *                   in waitpid, which sends nothing on the 9P session, so only
 *                   the census itself can read the replies its reopen is owed. */
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAXFD 4096

extern char **environ;

static int fds[MAXFD];
static int nfd;

static int fill(const char *src, int limit, int flags)
{
	int e = 0;
	while (nfd < limit) {
		int fd = open(src, flags);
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
		int e = fill(argv[1], MAXFD, O_RDONLY);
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
	if (argc == 4 && strcmp(argv[2], "duo") == 0) {
		int want = atoi(argv[3]);
		if (want < 1 || want > MAXFD)
			want = 1;
		int e = fill(argv[1], want, O_RDONLY | O_CLOEXEC);
		printf("FDFULL: holding %d descriptors (errno %d)\n", nfd, e);
		fflush(stdout);
		char *cargv[] = { argv[0], argv[1], (char *)"census", NULL };
		pid_t pid = -1;
		int status = 0;
		int we = 0;
		int se = posix_spawn(&pid, argv[0], NULL, NULL, cargv, environ);
		if (se == 0 && waitpid(pid, &status, 0) != pid)
			we = errno;
		release();
		int cx = se == 0 && we == 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		printf("FDFULL: holder done: spawn %d, wait %d, census exit %d\n", se, we, cx);
		return 0;
	}
	fprintf(stderr, "usage: pouch-hello-fdfull <file> census | <file> duo <n>\n");
	return 2;
}

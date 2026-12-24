/* Guest witness for the 9P fid table (ARCH 21.12); tools/interactive/
 * ls-fid-table.exp runs it as uid 1000. It judges nothing: each line starts
 * "FDFULL:" and the scenario reads the counts and the errno. An open that must
 * take a fid of its own is O_RDWR: a small file's O_RDONLY open can be served
 * from the client's cache with none.
 *   <file> census   open <file> until an open is refused, say how many and the
 *                   errno; close 8 and open once at once (their replies are
 *                   still owed, nothing else ran between), say the errno;
 *                   close them all, exit.
 *   <file> hold <n> <ranks>
 *                   open <file> n times close-on-exec and say so, then run
 *                   "hold <n> <ranks - 1>" as a child, or "census" at rank 1;
 *                   wait for it, close them all, say how it went. The holders
 *                   together bring the session near its limit, so the census
 *                   meets that before its own share or descriptor table. Each
 *                   waits in waitpid, which sends nothing on the 9P session, so
 *                   only the census can read the replies its reopen is owed.
 *   <file> share <n>
 *                   read <file>, so that its opens are served from the cache,
 *                   open it O_RDONLY n times, then take one read lock. Before
 *                   the lock is asked for, each of the Proc's cached opens of
 *                   the file binds a second fid, so 2n are wanted and the
 *                   Proc's share runs out well before its descriptor table.
 *                   (A lock per open would not do: a granted lock drops the
 *                   file from the cache, and the next open holds one fid.) Then
 *                   open it O_RDWR until an open is refused: the refused lock gave
 *                   the fid of its owner back, so there is room for one. Say how
 *                   many were opened, the lock's errno, how many O_RDWR opens
 *                   fitted and what refused the next; close 8 and reopen as
 *                   census. */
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

/* With the last 8 closed and their replies unread, one open. */
static void reopen_after_closes(const char *src)
{
	if (nfd < 8)
		return;
	for (int i = 0; i < 8; i++)
		close(fds[--nfd]);
	int fd = open(src, O_RDWR);
	int re = fd < 0 ? errno : 0;
	if (fd >= 0)
		fds[nfd++] = fd;
	printf("FDFULL: reopen after 8 closes: errno %d\n", re);
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[2], "census") == 0) {
		int e = fill(argv[1], MAXFD, O_RDWR);
		printf("FDFULL: filled %d descriptors, then errno %d (%s)\n", nfd, e, strerror(e));
		reopen_after_closes(argv[1]);
		fflush(stdout);
		release();
		printf("FDFULL: census done\n");
		return 0;
	}
	if (argc == 4 && strcmp(argv[2], "share") == 0) {
		char buf[256];
		int pfd = open(argv[1], O_RDONLY);
		if (pfd < 0 || read(pfd, buf, sizeof(buf)) <= 0) {
			fprintf(stderr, "pouch-hello-fdfull: cannot read %s\n", argv[1]);
			return 1;
		}
		close(pfd);
		int want = atoi(argv[3]);
		if (want < 1 || want > MAXFD) {
			fprintf(stderr, "pouch-hello-fdfull: share takes 1..%d descriptors\n", MAXFD);
			return 2;
		}
		int e = fill(argv[1], want, O_RDONLY);
		struct flock fl = { .l_type = F_RDLCK, .l_whence = SEEK_SET };
		int le = nfd > 0 && fcntl(fds[nfd - 1], F_SETLK, &fl) != 0 ? errno : 0;
		int cached = nfd;
		int we = fill(argv[1], MAXFD, O_RDWR);
		printf("FDFULL: share: %d opened (errno %d), one lock errno %d, then %d to write (errno %d)\n",
		       cached, e, le, nfd - cached, we);
		reopen_after_closes(argv[1]);
		fflush(stdout);
		release();
		printf("FDFULL: share done\n");
		return 0;
	}
	if (argc == 5 && strcmp(argv[2], "hold") == 0) {
		int want = atoi(argv[3]);
		int rank = atoi(argv[4]);
		if (want < 1 || want > MAXFD || rank < 1 || rank > 9) {
			fprintf(stderr, "pouch-hello-fdfull: hold takes 1..%d descriptors and 1..9 ranks\n", MAXFD);
			return 2;
		}
		int e = fill(argv[1], want, O_RDWR | O_CLOEXEC);
		printf("FDFULL: holder %d holds %d descriptors (errno %d)\n", rank, nfd, e);
		fflush(stdout);
		char next[2] = { (char)('0' + rank - 1), 0 };
		char *cargv[] = { argv[0], argv[1], (char *)"census", NULL };
		char *hargv[] = { argv[0], argv[1], argv[2], argv[3], next, NULL };
		pid_t pid = -1;
		int status = 0;
		int we = 0;
		int se = posix_spawn(&pid, argv[0], NULL, NULL, rank > 1 ? hargv : cargv, environ);
		if (se == 0 && waitpid(pid, &status, 0) != pid)
			we = errno;
		release();
		int cx = se == 0 && we == 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		printf("FDFULL: holder %d done: spawn %d, wait %d, child exit %d\n", rank, se, we, cx);
		return 0;
	}
	fprintf(stderr, "usage: pouch-hello-fdfull <file> census | share <n> | hold <n> <ranks>\n");
	return 2;
}

// /pouch-hello-spawn -- the CL-1b core process-lifecycle prover (Clade arc,
// docs/LLVM-DESIGN.md). Exercises the full toolchain spawn/reap path end to
// end through the POSIX API (patch 0026): pipe2 -> posix_spawn with a stdout
// redirect file_action -> the child runs and writes -> the parent captures its
// output over the pipe -> waitpid decodes WIFEXITED/WEXITSTATUS. This is the
// exact shape the clang driver uses to run cc1/lld (posix_spawn one child,
// wait4 it), so a regression in the static file_actions resolver, the spawn
// fd_list mapping, or the wait status translation surfaces as a labelled FAIL.
//
// The binary is BOTH the parent and the child (self-respawn via argv[0]):
//   no args        -> PARENT: runs the test battery.
//   argv[1]=="ok"  -> CHILD:  writes "SPAWNCHILD-OK\n" to fd 1, exit 0.
//   argv[1]=="fail"-> CHILD:  exit 3 (#91: the child's real exit byte survives
//                             to the parent -> WEXITSTATUS == 3, no collapse).
//   argv[1]=="envchk"   -> CHILD:  exit with one bit per variable it holds.
//   argv[1]=="envcount" -> CHILD:  exit with its environment's entry count.
//   argv[1]=="cwd"      -> CHILD:  exit 0 when getcwd is argv[2], and fd 0 reads
//                                  argv[3] when there is one.
//   argv[1]=="hold"     -> CHILD:  read fd 0 to its end, then exit 0.
//   argv[1]=="leader"   -> CHILD:  exit 0 when it leads its group, may not start a
//                                  session, and may not join a group nobody is in.
//   argv[1]=="bare"     -> CHILD:  exit 0 when it can name nothing: no path is there.
//   argv[1]=="inside"   -> CHILD:  exit 0 when "/" is what /bin is for the parent.
//   argv[1]=="counted"  -> CHILD:  exit 0 when its memory is counted in the account
//                                  argv[2], and a mapping made whole beyond that one's
//                                  limit is refused while a small one is not. With
//                                  argv[3]=="past": write twice the limit into memory
//                                  that malloc gave (it reserves, and a page is counted
//                                  when it is touched), and be ended on the way.
// The child reading its own argv[1] also proves argv pass-through end to end.
//
// On success: "pouch-hello-spawn: ... ALL SPAWN TESTS PASS" + exit 0. Any
// failure prints a labelled FAIL + non-zero exit so joey's reap sees it.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thyla/account.h>

#include "pouch-census.h"

extern char **environ;

// The memory-account call (SYS_ACCOUNT; docs/SHARED-MEMORY-ACCOUNTING.md section 13).
#define PHS_SYS_ACCOUNT 140
#define PHS_BUDGET (16ull << 20)
// A mapping whose pages are there at once (SYS_BURROW_ATTACH): the kernel can refuse it with a number.
// CAP_CSPRNG_READ (kernel/include/thylacine/caps.h), which joey gives this program: without it getrandom() is refused.
#define PHS_CAP_RANDOM (1ull << 2)
#define PHS_SYS_BURROW_ATTACH 37
static struct t_account_rec_hdr account_head(size_t size, unsigned long long incarnation) {
	return (struct t_account_rec_hdr){ .version = T_ACCOUNT_VERSION, .size = (unsigned)size, .incarnation = incarnation };
}

static int fail(const char *why, int extra) {
	printf("pouch-hello-spawn: %s FAIL (errno=%d, x=%d)\n", why, errno, extra);
	return 1;
}

// envchk's bits: what the child's environment holds.
#define ENV_MARK   1    // PHS_MARK=rich
#define ENV_DUP    2    // PHS_DUP=last (a later record replaces an earlier one)
#define ENV_PARENT 4    // PHS_PARENT, in the parent's /env but not its environ
#define ENV_SET    8    // PHS_SET, which the parent only setenv'd

// One env leg's verdict: a wrong leg prints its FAIL and the run goes on, so
// every leg a regression breaks shows in one boot.
static int env_leg(int ok, const char *what, int got, int rc) {
	if (ok) return 0;
	errno = rc;
	fail(what, got);
	return 1;
}

// Spawn self in `mode` with `envp`; the child's exit byte, or -1 with *rc set
// when posix_spawn refused, or -2 when the reap went wrong. `any` reaps through
// waitpid(-1), so the closing ECHILD check has a twin that matched a child.
static int env_child(const char *self, const char *mode, char *const envp[],
                     int *rc, int any) {
	char *av[] = { (char *)self, (char *)mode, NULL };
	pid_t pid = -1;
	*rc = posix_spawn(&pid, self, NULL, NULL, av, envp);
	if (*rc != 0) return -1;
	int st = 0;
	if (waitpid(any ? -1 : pid, &st, 0) != pid || !WIFEXITED(st)) return -2;
	return WEXITSTATUS(st);
}

// Spawn self as `prog` in the directory the actions name, to compare it with `cwd`
// and what fd 0 reads with `text`. -1 with *rc set when the spawn was refused, -2
// when the reap went wrong, else the child's exit byte. The actions are consumed.
static int dir_child(int search, const char *prog, posix_spawn_file_actions_t *fa,
                     const char *cwd, const char *text, int *rc) {
	char *av[] = { (char *)prog, (char *)"cwd", (char *)cwd, (char *)text, NULL };
	pid_t pid = -1;
	*rc = (search ? posix_spawnp : posix_spawn)(&pid, prog, fa, NULL, av, environ);
	posix_spawn_file_actions_destroy(fa);
	if (*rc != 0) return -1;
	int st = 0;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -2;
	return WEXITSTATUS(st);
}

// Spawn `prog` in `mode` with the attribute flags and the group; its stdin is `in` when
// that is not -1, and its directory `dir` when there is one. The pid, or -1 with *rc set.
static pid_t group_child(const char *prog, const char *mode, short flags, pid_t group,
                         int in, const char *dir, int *rc) {
	char *av[] = { (char *)prog, (char *)mode, (char *)dir, NULL };
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	pid_t pid = -1;
	posix_spawn_file_actions_init(&fa);
	posix_spawnattr_init(&at);
	if (in >= 0) posix_spawn_file_actions_adddup2(&fa, in, 0);
	if (dir) posix_spawn_file_actions_addchdir_np(&fa, dir);
	posix_spawnattr_setpgroup(&at, group);
	*rc = posix_spawnattr_setflags(&at, flags);
	if (*rc == 0) *rc = posix_spawn(&pid, prog, &fa, &at, av, environ);
	posix_spawnattr_destroy(&at);
	posix_spawn_file_actions_destroy(&fa);
	return *rc == 0 ? pid : -1;
}

// Spawn `prog` in `mode` with the root `root` (posix_spawnattr_setroot_np's), or that and
// confined with ROOT_CONFINED in `how`, and in a group of its own with ROOT_LEAD; the actions,
// if any, are consumed. The pid, or -1 with *rc set.
enum { ROOT_LEAD = 1, ROOT_CONFINED = 2 };
static pid_t root_child(const char *prog, const char *mode, int root, int how,
                        posix_spawn_file_actions_t *fa, int *rc) {
	char *av[] = { (char *)prog, (char *)mode, NULL };
	posix_spawnattr_t at;
	pid_t pid = -1;
	posix_spawnattr_init(&at);
	if (how & ROOT_LEAD) posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
	*rc = (how & ROOT_CONFINED ? posix_spawnattr_setconfinedroot_np : posix_spawnattr_setroot_np)(&at, root);
	if (*rc == 0) *rc = posix_spawn(&pid, prog, fa, &at, av, environ);
	posix_spawnattr_destroy(&at);
	if (fa) posix_spawn_file_actions_destroy(fa);
	return *rc == 0 ? pid : -1;
}

// Spawn `prog` in `mode` with the environment `envp`, in the order in which a browser asks: its
// capabilities cut to *caps unless that is NULL, then the root `root` unless that is -3.
static pid_t cut_child(const char *prog, const char *mode, const unsigned long long *caps, int root, char **envp, int *rc) {
	char *av[] = { (char *)prog, (char *)mode, NULL };
	posix_spawnattr_t at;
	pid_t pid = -1;
	posix_spawnattr_init(&at);
	*rc = caps ? posix_spawnattr_setcaps_np(&at, *caps) : 0;
	if (*rc == 0 && root != -3) *rc = posix_spawnattr_setroot_np(&at, root);
	if (*rc == 0) *rc = posix_spawn(&pid, prog, NULL, &at, av, envp);
	posix_spawnattr_destroy(&at);
	return *rc == 0 ? pid : -1;
}

// Spawn this program as "counted" under the account `handle`, with no root when `alone`,
// and beyond the account's limit when `past`.
static pid_t counted_child(const char *prog, int handle, unsigned long long incarnation, int alone, int past, int *rc) {
	char text[24];
	snprintf(text, sizeof text, "%llu", incarnation);
	char *av[] = { (char *)prog, "counted", text, past ? "past" : NULL, NULL };
	posix_spawnattr_t at;
	pid_t pid = -1;
	posix_spawnattr_init(&at);
	*rc = posix_spawnattr_setaccount_np(&at, handle, incarnation);
	if (*rc == 0 && alone) *rc = posix_spawnattr_setroot_np(&at, -1);
	if (*rc == 0) *rc = posix_spawn(&pid, prog, NULL, &at, av, environ);
	posix_spawnattr_destroy(&at);
	return *rc == 0 ? pid : -1;
}

// The exit byte of `want` (a pid, or -N for a member of group N), -2 for anything else.
static int reap(pid_t want, pid_t pid) {
	int st = 0;
	return waitpid(want, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -2;
}

int main(int argc, char **argv) {
	// --- CHILD paths (self-respawn) ---
	if (argc >= 2) {
		if (!strcmp(argv[1], "ok")) {
			static const char msg[] = "SPAWNCHILD-OK\n";
			(void)write(1, msg, sizeof msg - 1);
			return 0;
		}
		if (!strcmp(argv[1], "fail"))
			return 3;   // -> WEXITSTATUS 3 (#91: the real exit byte survives)
		if (!strcmp(argv[1], "envchk")) {
			const char *m = getenv("PHS_MARK"), *d = getenv("PHS_DUP");
			int bits = 0;
			if (m && !strcmp(m, "rich")) bits |= ENV_MARK;
			if (d && !strcmp(d, "last")) bits |= ENV_DUP;
			if (getenv("PHS_PARENT"))    bits |= ENV_PARENT;
			if (getenv("PHS_SET"))       bits |= ENV_SET;
			return bits;
		}
		if (!strcmp(argv[1], "envcount")) {
			int n = 0;
			while (environ[n] && n < 200) n++;
			return n;
		}
		if (!strcmp(argv[1], "cwd") && argc >= 3) {
			char at[256], in[16] = { 0 };
			if (!getcwd(at, sizeof at) || strcmp(at, argv[2]) != 0) return 11;
			if (argc < 4) return 0;
			return read(0, in, sizeof in - 1) > 0 && !strcmp(in, argv[3]) ? 0 : 12;
		}
		if (!strcmp(argv[1], "counted") && argc >= 3) {
			struct t_account_query q = { .h = account_head(sizeof q, 0) };
			if (syscall(PHS_SYS_ACCOUNT, (long)T_ACCOUNT_SELF, (long)T_ACCOUNT_QUERY, &q, sizeof q) != 0) return 41;
			if (q.h.incarnation != strtoull(argv[2], NULL, 10)) return 42;
			if (q.c[T_CLASS_ALLOC].limit != PHS_BUDGET) return 43;
			char *some = malloc(1u << 20);
			if (!some) return 44;
			memset(some, 1, 1u << 20);
			if (argc < 4) {
				if (syscall(PHS_SYS_BURROW_ATTACH, (long)(1u << 20)) <= 0) return 45;
				errno = 0;
				return syscall(PHS_SYS_BURROW_ATTACH, (long)(2 * PHS_BUDGET)) == -1 && errno == ENOMEM ? 0 : 46;
			}
			volatile char *more = malloc(2 * PHS_BUDGET);
			if (!more) return 47;
			for (size_t at = 0; at < 2 * PHS_BUDGET; at += 4096) more[at] = 1;
			return 48;
		}
		if (!strcmp(argv[1], "hold")) {
			char c;
			while (read(0, &c, 1) > 0) {}
			return 0;
		}
		if (!strcmp(argv[1], "leader")) {
			if (getpgrp() != getpid()) return 21;
			if (setsid() != -1 || errno != EPERM) return 22;
			if (setpgid(0, 0x7fffffff) != -1 || errno != EPERM) return 23;
			return 0;
		}
		if (!strcmp(argv[1], "random")) {
			unsigned char drawn[16];
			return getrandom(drawn, sizeof drawn, 0) == (ssize_t)sizeof drawn ? 0 : 61;
		}
		if (!strcmp(argv[1], "bare")) {
			if (open("/", O_RDONLY) != -1 || errno != ENOENT) return 31;
			if (open("/bin/version", O_RDONLY) != -1 || errno != ENOENT) return 32;
			if (open("version", O_RDONLY) != -1 || errno != ENOENT) return 33;
			return 0;
		}
		if (!strcmp(argv[1], "inside") || !strcmp(argv[1], "kept")) {
			char at[256];
			if (open("/version", O_RDONLY) < 0) return 41;
			if (open("/bin/version", O_RDONLY) != -1 || errno != ENOENT) return 42;
			if (open("/../bin/version", O_RDONLY) != -1 || errno != ENOENT) return 43;
			if (!getcwd(at, sizeof at) || strcmp(at, "/") != 0) return 44;
			// Its own program is there. Whether it may have a child is what the two differ in.
			char *again[] = { (char *)"again", (char *)"fail", NULL };
			pid_t kid = -1;
			int rc = posix_spawn(&kid, "/pouch-hello-spawn", NULL, NULL, again, environ), st = 0;
			if (!strcmp(argv[1], "kept")) return rc == EACCES && kid == -1 ? 0 : 45;
			return rc == 0 && waitpid(kid, &st, 0) == kid && WIFEXITED(st) && WEXITSTATUS(st) == 3 ? 0 : 46;
		}
		return 99;
	}

	// joey spawns the PARENT via SYS_SPAWN_WITH_FDS (the legacy surface),
	// which delivers no argv, so argv[0] is NULL here -- hardcode the self
	// name for the re-spawn. The CHILD, spawned below via our posix_spawn
	// (SYS_SPAWN_FULL_ARGV), DOES receive a real argv -- reading argv[1] is
	// exactly what proves argv pass-through end to end.
	const char *self = "pouch-hello-spawn";

	// === dup2 micro-test: old==new returns new after validating old (0054); a
	//     negative fd is EBADF; onto a target is native DUP_TO (0055): a closed
	//     source is EBADF and a live one lands on the exact target. ===
	if (dup2(1, 1) != 1) return fail("dup2(1,1)!=1", 0);
	errno = 0;
	if (dup2(-1, -1) != -1 || errno != EBADF) return fail("dup2(-1,-1) not EBADF", 0);
	errno = 0;
	if (dup2(200, 200) != -1 || errno != EBADF) return fail("dup2 of a closed fd onto itself not EBADF", 0);
	errno = 0;
	if (dup2(200, 201) != -1 || errno != EBADF) return fail("dup2 of a closed source not EBADF", 0);
	if (dup2(1, 201) != 201) return fail("dup2 onto a free target", 0);
	close(201);

	// === test 0: a real miss reads ENOENT, through both spawn calls.
	pid_t miss_pid = 0;
	char *const missargv[] = { "miss", NULL };
	int miss_rc = posix_spawn(&miss_pid, "/no-such-walk-errno", NULL, NULL, missargv, environ);
	if (miss_rc != ENOENT) return fail("posix_spawn(miss)", miss_rc);
	miss_rc = posix_spawnp(&miss_pid, "no-such-walk-errno", NULL, NULL, missargv, environ);
	if (miss_rc != ENOENT) return fail("posix_spawnp(miss)", miss_rc);

	// === test 1: pipe2(O_CLOEXEC) + posix_spawn("ok") redirecting the child's
	//     stdout into the pipe; capture + reap; expect WEXITSTATUS 0 ===
	int p[2];
	if (pipe2(p, O_CLOEXEC) != 0) return fail("pipe2", 0);

	posix_spawn_file_actions_t fa;
	if (posix_spawn_file_actions_init(&fa) != 0) return fail("fa_init", 0);
	// child fd 1 <- the pipe write end; the child holds neither raw pipe fd.
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawn_file_actions_addclose(&fa, p[1]);
	posix_spawn_file_actions_addclose(&fa, p[0]);

	char *okargv[] = { (char *)self, (char *)"ok", NULL };
	pid_t pid = -1;
	int rc = posix_spawn(&pid, self, &fa, NULL, okargv, environ);
	posix_spawn_file_actions_destroy(&fa);
	(void)close(p[1]);   // parent drops the write end -> EOF when the child exits
	if (rc != 0) return fail("posix_spawn(ok)", rc);
	if (pid <= 0) return fail("posix_spawn(ok) pid", (int)pid);

	// read the child's stdout to EOF
	char buf[64];
	ssize_t n = 0, t;
	while (n < (ssize_t)sizeof buf - 1 &&
	       (t = read(p[0], buf + n, sizeof buf - 1 - n)) > 0)
		n += t;
	(void)close(p[0]);
	buf[n] = 0;
	if (strcmp(buf, "SPAWNCHILD-OK\n") != 0) return fail("child stdout mismatch", (int)n);

	int st = -1;
	if (waitpid(pid, &st, 0) != pid) return fail("waitpid(ok)", 0);
	if (!WIFEXITED(st)) return fail("ok child not WIFEXITED", st);
	if (WEXITSTATUS(st) != 0) return fail("WEXITSTATUS(ok)!=0", WEXITSTATUS(st));

	// === test 2: posix_spawn("fail") inheriting std streams; reap via a
	//     WNOHANG poll; expect WIFEXITED + WEXITSTATUS 3 (#91: the child's real
	//     exit byte survives to the parent, no longer collapsed to 1) ===
	char *failargv[] = { (char *)self, (char *)"fail", NULL };
	pid_t pid2 = -1;
	int rc2 = posix_spawn(&pid2, self, NULL, NULL, failargv, environ);
	if (rc2 != 0) return fail("posix_spawn(fail)", rc2);

	int st2 = 0;
	pid_t r2 = 0;
	for (long spin = 0; spin < 100000000L; spin++) {
		r2 = waitpid(pid2, &st2, WNOHANG);
		if (r2 == pid2) break;                 // reaped
		if (r2 < 0) return fail("waitpid(WNOHANG) err", 0);
		// r2 == 0: child not done yet -- keep polling (proves WNOHANG != -1)
	}
	if (r2 != pid2) return fail("fail child never reaped", 0);
	if (!WIFEXITED(st2)) return fail("fail child not WIFEXITED", st2);
	if (WEXITSTATUS(st2) != 3) return fail("WEXITSTATUS(fail)!=3", WEXITSTATUS(st2));

	// === test 3: envp is the child's whole environment (the SPAWN_EXT_ENV
	//     tail). PHS_PARENT goes into this Proc's /env after the crt read it
	//     into environ, so a child that inherited /env would hold it and a
	//     child given an envp never does. ===
	int pcount = 0;
	while (environ[pcount]) pcount++;
	if (getenv("PHS_MARK") || getenv("PHS_DUP") || getenv("PHS_SET") || getenv("PHS_SET2") ||
	    getenv("PHS_PARENT"))
		return fail("env premise: PHS_* already set", pcount);
	int pfd = open("/env/PHS_PARENT", O_WRONLY | O_CREAT, 0644);
	if (pfd < 0) return fail("env premise: create /env/PHS_PARENT", 0);
	ssize_t pw = write(pfd, "here", 4);
	(void)close(pfd);
	char pbuf[8] = { 0 };
	pfd = open("/env/PHS_PARENT", O_RDONLY);
	ssize_t pr = pfd >= 0 ? read(pfd, pbuf, sizeof pbuf - 1) : -1;
	if (pfd >= 0) (void)close(pfd);
	if (pw != 4 || pr != 4 || strcmp(pbuf, "here") != 0)
		return fail("env premise: /env/PHS_PARENT reads back", (int)pr);

	int erc = 0, bad = 0;
	char *blk[] = { (char *)"PHS_MARK=rich", (char *)"PHS_DUP=first",
	                (char *)"PHS_DUP=last", NULL };
	int got = env_child(self, "envchk", blk, &erc, 1);
	bad |= env_leg(got == (ENV_MARK | ENV_DUP), "env block (want 3)", got, erc);

	// Two setenvs: a child that inherited /env instead would hold pcount + 1
	// (PHS_PARENT), so only the sent environ counts pcount + 2.
	if (setenv("PHS_SET", "yes", 1) != 0 || setenv("PHS_SET2", "yes", 1) != 0)
		return fail("setenv", 0);
	got = env_child(self, "envchk", environ, &erc, 0);
	bad |= env_leg(got == ENV_SET, "env environ (want 8)", got, erc);
	got = env_child(self, "envcount", environ, &erc, 0);
	bad |= env_leg(got == pcount + 2, "env environ count", got, erc);

	got = env_child(self, "envcount", NULL, &erc, 0);
	bad |= env_leg(got == 0, "env NULL envp not empty", got, erc);

	// Refusals: each makes no child and names its errno. The kernel refuses
	// the first three; the nine 4010-byte records (past 32 KiB) never leave
	// this process.
	static char big[sizeof "PHS_BIG=" + 4097];
	memcpy(big, "PHS_BIG=", 8);
	memset(big + 8, 'x', 4097);
	static char huge[sizeof "PHS_HUGE=" + 4000];
	memcpy(huge, "PHS_HUGE=", 9);
	memset(huge + 9, 'y', 4000);
	char *noeq[] = { (char *)"PHS_NOEQUALS", NULL };
	char *slash[] = { (char *)"PHS/SLASH=1", NULL };
	char *bigv[] = { big, NULL };
	char *hugev[] = { huge, huge, huge, huge, huge, huge, huge, huge, huge, NULL };
	struct { const char *what; char **envp; int want; } refuse[] = {
		{ "env no '='", noeq, EINVAL }, { "env '/' in a name", slash, EINVAL },
		{ "env value past 4096", bigv, E2BIG }, { "env block past 32 KiB", hugev, E2BIG },
	};
	for (unsigned i = 0; i < sizeof refuse / sizeof refuse[0]; i++) {
		got = env_child(self, "envcount", refuse[i].envp, &erc, 0);
		bad |= env_leg(got == -1 && erc == refuse[i].want, refuse[i].what, got, erc);
	}
	int stz = 0;
	errno = 0;
	pid_t left = waitpid(-1, &stz, WNOHANG);
	bad |= env_leg(left == -1 && errno == ECHILD, "env refusal made a child", (int)left, errno);

	// === test 4: the CHDIR action (the SPAWN_EXT_CWD tail). This program's own name is
	//     bare, so it is found from the child's directory: /bin holds it, /env does not.
	//     The parent goes to / first: it was born in /bin, where a dropped action
	//     would pass. ===
	char here[256];
	if (chdir("/") != 0 || !getcwd(here, sizeof here) || strcmp(here, "/") != 0) return fail("cwd premise: /", 0);
	const char *own = "/bin/pouch-hello-spawn";
	if (access(own, X_OK) != 0) return fail("cwd premise: this program", 0);
	posix_spawn_file_actions_t da;
#define ACTIONS(...) do { posix_spawn_file_actions_init(&da); __VA_ARGS__; } while (0)
#define CHDIR(p) posix_spawn_file_actions_addchdir_np(&da, (p))
	ACTIONS();
	got = dir_child(0, own, &da, here, NULL, &erc);
	bad |= env_leg(got == 0, "cwd none: the parent's own", got, erc);
	ACTIONS();
	got = dir_child(0, self, &da, here, NULL, &erc);
	bad |= env_leg(got == -1 && erc == ENOENT, "cwd none: the bare name is not in /", got, erc);
	ACTIONS(CHDIR("/env"));
	got = dir_child(0, own, &da, "/env", NULL, &erc);
	bad |= env_leg(got == 0, "cwd absolute", got, erc);
	ACTIONS(CHDIR("/env"), CHDIR("../bin/."));
	got = dir_child(0, own, &da, "/bin", NULL, &erc);
	bad |= env_leg(got == 0, "cwd relative after absolute", got, erc);
	ACTIONS(CHDIR("/env"), posix_spawn_file_actions_addopen(&da, 0, "PHS_PARENT", O_RDONLY, 0));
	got = dir_child(0, own, &da, "/env", "here", &erc);
	bad |= env_leg(got == 0, "cwd a relative open", got, erc);
	ACTIONS(CHDIR("/bin"));
	got = dir_child(0, self, &da, "/bin", NULL, &erc);
	bad |= env_leg(got == 0, "cwd a relative program", got, erc);
	ACTIONS(CHDIR("/env"));
	got = dir_child(0, self, &da, "/env", NULL, &erc);
	bad |= env_leg(got == -1 && erc == ENOENT, "cwd a program that is not there", got, erc);

	// posix_spawnp: an empty PATH element is the child's directory.
	const char *was = getenv("PATH");
	char *old = was ? strdup(was) : NULL;
	if ((was && !old) || setenv("PATH", "/env:", 1) != 0) return fail("cwd PATH", 0);
	ACTIONS(CHDIR("/bin"));
	got = dir_child(1, self, &da, "/bin", NULL, &erc);
	bad |= env_leg(got == 0, "cwd searched", got, erc);
	ACTIONS(CHDIR("/env"));
	got = dir_child(1, self, &da, "/env", NULL, &erc);
	bad |= env_leg(got == -1 && erc == ENOENT, "cwd searched and not there", got, erc);
	if (old ? setenv("PATH", old, 1) : unsetenv("PATH")) return fail("cwd PATH back", 0);
	free(old);

	// A bad directory fails the spawn where it stands: a good one after it does not
	// mend it, and the open between them makes no file.
	struct { const char *what, *dir; int want; } badd[] = {
		{ "cwd missing", "/no-such-directory", ENOENT }, { "cwd a file", own, ENOTDIR },
		{ "cwd empty", "", ENOENT },
	};
	for (unsigned i = 0; i < sizeof badd / sizeof badd[0]; i++) {
		ACTIONS(CHDIR(badd[i].dir),
		        posix_spawn_file_actions_addopen(&da, 1, "/env/PHS_NEVER", O_WRONLY | O_CREAT, 0644),
		        CHDIR("/env"));
		got = dir_child(0, own, &da, "/env", NULL, &erc);
		bad |= env_leg(got == -1 && erc == badd[i].want, badd[i].what, got, erc);
		bad |= env_leg(access("/env/PHS_NEVER", F_OK) != 0, "cwd refused, yet the later open ran", (int)i, 0);
	}
	ACTIONS(posix_spawn_file_actions_addopen(&da, 1, "/env/PHS_NEVER", O_WRONLY | O_CREAT, 0644));
	got = dir_child(0, own, &da, here, NULL, &erc);
	bad |= env_leg(got == 0 && access("/env/PHS_NEVER", F_OK) == 0, "cwd control: that open makes the file", got, erc);
	unlink("/env/PHS_NEVER");
	ACTIONS(posix_spawn_file_actions_addfchdir_np(&da, 0));
	got = dir_child(0, own, &da, here, NULL, &erc);
	bad |= env_leg(got == -1 && erc == ENOSYS, "cwd by descriptor", got, erc);
	errno = 0;
	left = waitpid(-1, &stz, WNOHANG);
	bad |= env_leg(left == -1 && errno == ECHILD, "cwd refusal made a child", (int)left, errno);
	char back[256];
	bad |= env_leg(getcwd(back, sizeof back) && !strcmp(back, here), "cwd the parent moved", 0, 0);

	// === test 5: the SETPGROUP attribute (the SPAWN_EXT_JOB tail). getpgid right after the
	//     spawn sees the group the child was born in: no program here changes its own. ===
	const pid_t mine = getpgrp();
	int hold[2];
	if (pipe2(hold, O_CLOEXEC) != 0) return fail("group premise: pipe2", 0);
	pid_t kid = group_child(own, "hold", 0, 0, hold[0], NULL, &erc);
	bad |= env_leg(kid > 0 && getpgid(kid) == mine, "group none: the parent's own", (int)getpgid(kid), erc);
	pid_t lead = group_child(own, "hold", POSIX_SPAWN_SETPGROUP, 0, hold[0], NULL, &erc);
	bad |= env_leg(lead > 0 && getpgid(lead) == lead, "group new", (int)getpgid(lead), erc);
	pid_t join = group_child(own, "hold", POSIX_SPAWN_SETPGROUP, lead, hold[0], NULL, &erc);
	bad |= env_leg(join > 0 && getpgid(join) == lead, "group joined", (int)getpgid(join), erc);
	(void)close(hold[0]);
	(void)close(hold[1]);
	bad |= env_leg(reap(0, kid) == 0, "group wait for the parent's own", (int)kid, errno);
	errno = 0;
	bad |= env_leg(waitpid(0, &stz, WNOHANG) == -1 && errno == ECHILD, "group wait(0) took another group's", 0, errno);
	bad |= env_leg(reap(join, join) == 0, "group wait for the member", (int)join, errno);
	bad |= env_leg(reap(-lead, lead) == 0, "group wait for the group", (int)lead, errno);

	// Nobody is left in it, and no later group can have its number.
	got = (int)group_child(own, "hold", POSIX_SPAWN_SETPGROUP, lead, -1, NULL, &erc);
	bad |= env_leg(got == -1 && erc == EPERM, "group with nobody in it", got, erc);
	const char *text = "/bin/version";
	if (access(text, R_OK) != 0) return fail("group premise: a file that is no program", 0);
	got = (int)group_child(text, "hold", POSIX_SPAWN_SETPGROUP, lead, -1, NULL, &erc);
	bad |= env_leg(got == -1 && erc == EACCES, "group, but the program may not run", got, erc);
	got = (int)group_child(own, "hold", POSIX_SPAWN_SETPGROUP, -5, -1, NULL, &erc);
	bad |= env_leg(got == -1 && erc == EINVAL, "group below 0", got, erc);
	got = (int)group_child(own, "hold", POSIX_SPAWN_SETSID, 0, -1, NULL, &erc);
	bad |= env_leg(got == -1 && erc == ENOSYS, "group a new session", got, erc);
	errno = 0;
	left = waitpid(-1, &stz, WNOHANG);
	bad |= env_leg(left == -1 && errno == ECHILD, "group refusal made a child", (int)left, errno);

	// With a directory the tail is one further on; a bare name is found in it.
	kid = group_child(self, "leader", POSIX_SPAWN_SETPGROUP, 0, -1, "/bin", &erc);
	bad |= env_leg(kid > 0 && getpgid(kid) == kid, "group and directory", (int)getpgid(kid), erc);
	got = reap(kid, kid);
	bad |= env_leg(got == 0, "group a leader's own calls", got, 0);

	// === test 6: a root of the child's own, or none (the SPAWN_EXT_ROOT tail, 0090). It is
	//     eight bytes long, so a group's tail behind it shows that both are where they belong. ===
	int bin = open("/bin", O_RDONLY | O_DIRECTORY | O_CLOEXEC), walk = open("/bin", O_PATH | O_CLOEXEC);
	int file = open(text, O_RDONLY | O_CLOEXEC);
	if (bin < 0 || walk < 0 || file < 0) return fail("root premise: /bin and a file in it", 0);
	const struct { const char *what, *mode; int root, how, want; } rooted[] = {
		{ "root control: the parent's own tree is no empty one", "bare", -3, 0, 31 },
		{ "root none", "bare", -1, 0, 0 }, { "root none, and a group", "bare", -1, 1, 0 },
		{ "root a directory", "inside", bin, 0, 0 }, { "root a directory, and a group", "inside", bin, 1, 0 },
		{ "root a directory to walk from", "inside", walk, 0, 0 },
		{ "root a directory, confined", "kept", bin, ROOT_CONFINED, 0 },
		{ "root a directory, confined, and a group", "kept", walk, ROOT_CONFINED | ROOT_LEAD, 0 },
	};
	for (unsigned i = 0; i < sizeof rooted / sizeof rooted[0]; i++) {
		kid = rooted[i].root == -3 ? group_child(own, rooted[i].mode, 0, 0, -1, NULL, &erc)
			: root_child(own, rooted[i].mode, rooted[i].root, rooted[i].how, NULL, &erc);
		int led = !(rooted[i].how & ROOT_LEAD) || getpgid(kid) == kid;
		got = kid > 0 ? reap(kid, kid) : -1;
		bad |= env_leg(got == rooted[i].want && led, rooted[i].what, got, erc);
	}
	// A child without a root cannot read /env, and what it was sent is on its stack all the same:
	// it knows nothing only when nothing was sent. And capabilities are cut whatever else is asked.
	const unsigned long long nothing = 0, random_alone = PHS_CAP_RANDOM;
	char *marked[] = { (char *)"PHS_MARK=rich", NULL }, *unmarked[] = { NULL };
	const struct { const char *what, *mode; const unsigned long long *caps; int root; char **envp; int want; } cut[] = {
		{ "root none, and what it was sent", "envchk", NULL, -1, marked, ENV_MARK },
		{ "root none, and nothing sent", "envcount", NULL, -1, unmarked, 0 },
		{ "capabilities control: whole", "random", NULL, -3, environ, 0 },
		{ "capabilities control: whole, without a root", "random", NULL, -1, environ, 0 },
		{ "capabilities cut to the one that is asked for", "random", &random_alone, -1, environ, 0 },
		{ "capabilities cut to none", "random", &nothing, -3, environ, 61 },
		{ "capabilities cut to none, without a root", "random", &nothing, -1, environ, 61 },
	};
	for (unsigned i = 0; i < sizeof cut / sizeof cut[0]; i++) {
		kid = cut_child(own, cut[i].mode, cut[i].caps, cut[i].root, cut[i].envp, &erc);
		got = kid > 0 ? reap(kid, kid) : -1;
		bad |= env_leg(got == cut[i].want, cut[i].what, got, erc);
	}
	const struct { const char *what; int root, want; } badr[] = {
		{ "root a file", file, ENOTDIR }, { "root a number that holds nothing", 200, EBADF },
		{ "root no number", -2, EBADF },
	};
	for (unsigned i = 0; i < sizeof badr / sizeof badr[0]; i++) {
		got = (int)root_child(own, "bare", badr[i].root, 0, NULL, &erc);
		bad |= env_leg(got == -1 && erc == badr[i].want, badr[i].what, got, erc);
	}
	got = (int)root_child(own, "kept", -1, ROOT_CONFINED, NULL, &erc);
	bad |= env_leg(got == -1 && erc == EINVAL, "root none is no confined root", got, erc);
	ACTIONS(posix_spawn_file_actions_addopen(&da, 1, "/env/PHS_NEVER", O_WRONLY | O_CREAT, 0644), CHDIR("/env"));
	got = (int)root_child(own, "bare", -1, 0, &da, &erc);
	bad |= env_leg(got == -1 && erc == EINVAL, "root and a directory", got, erc);
	bad |= env_leg(access("/env/PHS_NEVER", F_OK) != 0, "root refused, yet the open before it ran", 0, 0);
	close(bin);
	close(walk);
	close(file);
	errno = 0;
	left = waitpid(-1, &stz, WNOHANG);
	bad |= env_leg(left == -1 && errno == ECHILD, "root refusal made a child", (int)left, errno);

	// === test 7: a memory account that the caller made for the child (the SPAWN_EXT_ACCOUNT
	//     tail, 0093). The last one: whoever holds an account's control is seen by no debugger. ===
	struct t_account_child_rec made = { .h = account_head(sizeof made, 0) };
	int budget = (int)syscall(PHS_SYS_ACCOUNT, (long)T_ACCOUNT_SELF, (long)T_ACCOUNT_CHILD, &made, sizeof made);
	if (budget < 0 || !made.created) return fail("account premise: one below the caller's own", budget);
	struct t_account_limits_rec limits = { .h = account_head(sizeof limits, made.created),
		.limit = { PHS_BUDGET, T_ACCOUNT_LIMIT_NONE, T_ACCOUNT_LIMIT_NONE, T_ACCOUNT_LIMIT_NONE } };
	if (syscall(PHS_SYS_ACCOUNT, (long)budget, (long)T_ACCOUNT_SET_LIMITS, &limits, sizeof limits) != 0)
		return fail("account premise: its limit", budget);
	for (int alone = 0; alone < 2; alone++) {
		kid = counted_child(own, budget, made.created, alone, 0, &erc);
		got = kid > 0 ? reap(kid, kid) : -1;
		bad |= env_leg(got == 0, alone ? "account, and no root" : "account", got, erc);
	}
	// Whoever goes on past the limit ends alone, as one that wrote where nothing is.
	kid = counted_child(own, budget, made.created, 0, 1, &erc);
	stz = 0;
	left = kid > 0 ? waitpid(kid, &stz, 0) : -1;
	bad |= env_leg(kid > 0 && left == kid && WIFSIGNALED(stz) && WTERMSIG(stz) == SIGSEGV, "account, past its limit", stz, erc);
	const struct { const char *what; int handle; unsigned long long incarnation; int want; } bada[] = {
		{ "account a number that holds nothing", 200, made.created, EBADF },
		{ "account a number that holds something else", 1, made.created, EBADF },
		{ "account another than meant", budget, made.created + 1, ESTALE },
		{ "account no number", -1, made.created, EBADF }, { "account no incarnation", budget, 0, EINVAL },
	};
	for (unsigned i = 0; i < sizeof bada / sizeof bada[0]; i++) {
		got = (int)counted_child(own, bada[i].handle, bada[i].incarnation, 0, 0, &erc);
		bad |= env_leg(got == -1 && erc == bada[i].want, bada[i].what, got, erc);
	}
	close(budget);
	errno = 0;
	left = waitpid(-1, &stz, WNOHANG);
	bad |= env_leg(left == -1 && errno == ECHILD, "account refusal made a child", (int)left, errno);
	if (bad) return 1;

	printf("%s\n", POUCH_CENSUS_SPAWN);
	return 0;
}

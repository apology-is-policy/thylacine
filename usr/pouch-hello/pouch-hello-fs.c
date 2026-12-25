// /pouch-hello-fs -- the CL-1a FS/process boundary-line prover (Clade arc,
// docs/LLVM-DESIGN.md sub-chunk CL-1a). Exercises every pouch FS/process
// wire 0024 added, END TO END through the POSIX API (not the raw syscalls),
// so a runtime regression in any translation surfaces as a labelled FAIL.
//
// Runs POST-pivot from a WRITABLE root (spawned by joey after the Stratum
// pivot; the boot-chain identity owns the pool root). It creates its own
// working directory, chdir's in, and drives the full create/write/rename/
// stat/readdir/unlink/rmdir cycle with cwd-relative paths -- which also
// proves chdir + getcwd + the SYS_open cwd-join (a relative path resolving
// against the per-Proc cwd, LS-4).
//
// The wires proven (Linux/POSIX call -> Thylacine kernel syscall):
//   getpid          -> SYS_GETPID
//   getcwd / chdir  -> SYS_GETCWD / SYS_CHDIR
//   mkdir           -> SYS_WALK_CREATE (DMDIR)
//   open(O_CREAT)   -> SYS_WALK_CREATE (regular file)
//   write / read    -> SYS_WRITE / SYS_READ (pre-existing; the round-trip check)
//   ftruncate       -> SYS_WSTAT (SIZE)
//   fchmod          -> SYS_WSTAT (MODE)
//   access          -> SYS_STAT (existence + owner-rwx)
//   rename          -> SYS_RENAME
//   readdir         -> SYS_READDIR (9P-stream -> struct dirent translation)
//   unlink / rmdir  -> SYS_UNLINK (+REMOVEDIR)
//   readlink        -> open+read of /proc/{self,<pid>}/{exe,cwd} (V-4b-4,
//                      patch 0031), else native SYS_READLINK (patch 0059),
//                      whose EINVAL/ENOENT for a non-link these legs check;
//                      real links are pouch-hello-links' legs
//   realpath        -> no wire of its own: musl resolves in userspace atop
//                      readlink, so it works only once readlink tells the truth
//   stat            -> SYS_STAT on the synthetic Devs: /ctl + /env stat as the
//                      directories they are, and a /proc entry's S_IFMT lets
//                      S_ISDIR/S_ISREG classify it (V-4b-5)
//   trailing slash  -> the #86 rows (POSIX 4.13, Linux-shaped): a trailing
//                      '/' asserts the leaf names a directory. The kernel
//                      answers them, and the "." / ".." / root rows
//   no descriptor   -> unlink, rename, mkdir and rmdir work when none is left
//
// On success: "pouch-hello-fs: ALL WIRES PASS" + exit 0. Any wire failing
// prints "pouch-hello-fs: <wire> FAIL ..." and exits non-zero so joey's
// reap sees it. fd 1 is a pipe joey relays to the boot-log UART.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <spawn.h>
#include <sys/stat.h>

extern char **environ;

static int fail(const char *wire, const char *why) {
	printf("pouch-hello-fs: %s FAIL (%s, errno=%d)\n", wire, why, errno);
	return 1;
}

int main(void) {
	// --- getpid ---
	pid_t pid = getpid();
	if (pid <= 0) return fail("getpid", "non-positive pid");

	// --- getcwd (initial) ---
	char cwd0[256];
	if (!getcwd(cwd0, sizeof cwd0)) return fail("getcwd", "returned NULL");
	if (cwd0[0] != '/') return fail("getcwd", "not absolute");

	// --- getcwd with a PATH_MAX buffer (CL-1c-2 audit F1 regression) ---
	// GNU make / clang / git call getcwd(buf, PATH_MAX). The kernel handler used
	// to REJECT any buffer > SYS_OPEN_PATH_MAX+1 (1025) -> EIO -> `make: getcwd:
	// I/O error`. The 256-byte cwd0 above (<= 1025) masked it; this exercises the
	// large-buffer path the fix repairs. It must succeed + agree with cwd0.
	char cwdbig[4096];
	if (!getcwd(cwdbig, sizeof cwdbig))
		return fail("getcwd-pathmax", "PATH_MAX buffer rejected (F1 regression)");
	if (strcmp(cwdbig, cwd0) != 0)
		return fail("getcwd-pathmax", "PATH_MAX cwd disagrees with small-buf cwd");

	// --- readlink on the /proc link-shaped files (V-4b-4, patch 0031) ---
	// Linux serves /proc/{self,<pid>}/{exe,cwd} as SYMLINKS; Thylacine serves
	// them as regular files whose CONTENTS are the path. The boundary-line
	// translates. These run against NATIVE /proc (no diorama in this Proc's
	// namespace), which is the point: the shim must not depend on one.
	char lnk[256];
	ssize_t ln = readlink("/proc/self/exe", lnk, sizeof lnk - 1);
	if (ln < 0) return fail("readlink(exe)", "/proc/self/exe failed");
	if (ln == 0) return fail("readlink(exe)", "empty target");
	lnk[ln] = '\0';                    // readlink never NUL-terminates
	if (lnk[0] != '/') return fail("readlink(exe)", "target not absolute");
	if (!strstr(lnk, "pouch-hello-fs"))
		return fail("readlink(exe)", "target is not this program");

	// `self` must resolve to OUR pid, not the mounter's -- the shim rewrites
	// self -> getpid() rather than passing it through, so the numeric spelling
	// must produce a byte-identical answer.
	char pidpath[64], lnk2[256];
	snprintf(pidpath, sizeof pidpath, "/proc/%d/exe", (int)pid);
	ssize_t ln2 = readlink(pidpath, lnk2, sizeof lnk2 - 1);
	if (ln2 < 0) return fail("readlink(exe)", "numeric /proc/<pid>/exe failed");
	lnk2[ln2] = '\0';
	if (strcmp(lnk, lnk2) != 0)
		return fail("readlink(exe)", "self and <pid> disagree");

	// cwd is the other link-shaped file, and must agree with getcwd().
	char lnkc[256];
	ssize_t lnc = readlink("/proc/self/cwd", lnkc, sizeof lnkc - 1);
	if (lnc < 0) return fail("readlink(cwd)", "/proc/self/cwd failed");
	lnkc[lnc] = '\0';
	if (strcmp(lnkc, cwd0) != 0) return fail("readlink(cwd)", "disagrees with getcwd");

	// TRUNCATION is POSIX-silent: a short buffer yields the truncated length
	// and still no NUL. Asking for 4 bytes of an absolute path must give "/" +
	// 3 more, never a terminator inside the count.
	char tbuf[8];
	memset(tbuf, 'Z', sizeof tbuf);
	ssize_t tn = readlink("/proc/self/exe", tbuf, 4);
	if (tn != 4) return fail("readlink(trunc)", "short buffer did not truncate to 4");
	if (tbuf[0] != '/') return fail("readlink(trunc)", "truncated target not a path");
	if (tbuf[4] != 'Z') return fail("readlink(trunc)", "wrote past the buffer");

	// --- readlink's GENERAL arm: an existing path that is not a link is
	// EINVAL and an absent one is ENOENT. This is the pair musl's realpath()
	// reads as its fork in the road -- under the old ENOSYS sentinel realpath
	// failed on its first component, for every path on the system. ---
	errno = 0;
	if (readlink("/proc", lnk, sizeof lnk) >= 0)
		return fail("readlink(dir)", "an existing path reported a link");
	if (errno != EINVAL) return fail("readlink(dir)", "existing path errno not EINVAL");
	errno = 0;
	if (readlink("/no-such-path-here", lnk, sizeof lnk) >= 0)
		return fail("readlink(absent)", "an absent path reported a link");
	if (errno != ENOENT) return fail("readlink(absent)", "absent path errno not ENOENT");

	// A /proc path whose pid field is a very long digit run must be REJECTED by
	// the matcher and fall to the general arm -- not parsed. The matcher copies
	// those digits into a fixed buffer, so an unbounded run would smash the
	// stack; surviving this call and continuing is the regression.
	//
	// Deliberately a run of NINES, not zeros. It overflows past 31 bits and so
	// cannot name any Proc, which makes ENOENT unambiguous. (When this was
	// written devproc's parse_decimal accepted leading zeros, so a run of zeros
	// resolved to pid 0 and genuinely existed; V-4b-5 has since fixed that, and
	// the zero-padded case is asserted on its own below. Nines still isolate the
	// buffer bound from the pid-parsing rule, which is the point here.)
	errno = 0;
	if (readlink("/proc/99999999999999999999999/exe", lnk, sizeof lnk) >= 0)
		return fail("readlink(longpid)", "an impossible pid reported a link");
	if (errno != ENOENT) return fail("readlink(longpid)", "long-pid errno not ENOENT");

	// --- realpath: repaired for free by the EINVAL above (musl 1.2.x resolves
	// in userspace; it never touches /proc/self/fd, contrary to the note the
	// LLVM fork's getMainExecutable patch carries). Canonicalizing away "//",
	// "/./" and a "/.." must land back on the real path. ---
	// The buffer form of realpath() memcpy's up to PATH_MAX regardless of the
	// result's length (musl copies out of its own PATH_MAX scratch), so the
	// caller's buffer must BE PATH_MAX -- a shorter one is a silent overflow,
	// not a truncation.
	char rp[PATH_MAX];
	if (!realpath("/", rp)) return fail("realpath", "root failed");
	if (strcmp(rp, "/") != 0) return fail("realpath", "root not \"/\"");
	if (!realpath("/proc/./", rp)) return fail("realpath", "/proc/./ failed");
	if (strcmp(rp, "/proc") != 0) return fail("realpath", "/proc/./ not canonical");
	if (realpath("/no-such-path-here", rp)) return fail("realpath", "absent path succeeded");

	// --- the synthetic Devs stat, and their file TYPES are readable (V-4b-5) ---
	// /ctl and /env had no stat_native slot at all, so stat() on them returned
	// EIO -- and realpath() of anything beneath them with it, since musl walks
	// each prefix. devproc had a slot but reported bare permission bits with no
	// S_IFMT, so S_ISDIR of a pid directory was FALSE and every POSIX walker
	// that decides whether to descend (find, nftw, a shell glob) stopped there.
	struct stat sb;
	if (stat("/ctl", &sb) != 0) return fail("stat(/ctl)", "failed");
	if (!S_ISDIR(sb.st_mode)) return fail("stat(/ctl)", "not a directory");
	if (stat("/ctl/procs", &sb) != 0) return fail("stat(/ctl/procs)", "failed");
	if (!S_ISREG(sb.st_mode)) return fail("stat(/ctl/procs)", "not a regular file");
	if (!realpath("/ctl/./procs", rp)) return fail("realpath(/ctl)", "failed");
	if (strcmp(rp, "/ctl/procs") != 0) return fail("realpath(/ctl)", "not canonical");

	if (stat("/env", &sb) != 0) return fail("stat(/env)", "failed");
	if (!S_ISDIR(sb.st_mode)) return fail("stat(/env)", "not a directory");

	// A pid directory must classify AS a directory, and its files as files.
	if (stat(pidpath, &sb) != 0) return fail("stat(/proc/<pid>/exe)", "failed");
	if (!S_ISREG(sb.st_mode)) return fail("stat(/proc/<pid>/exe)", "not a regular file");
	char piddir[64];
	snprintf(piddir, sizeof piddir, "/proc/%ld", (long)pid);
	if (stat(piddir, &sb) != 0) return fail("stat(/proc/<pid>)", "failed");
	if (!S_ISDIR(sb.st_mode)) return fail("stat(/proc/<pid>)", "S_ISDIR is false");

	// A zero-padded pid does not name a Proc (V-4b-5) -- Linux's own rule. One
	// Proc must have exactly one name, or native /proc and the VIVARIUM diorama
	// disagree about which paths exist.
	char padded[64];
	snprintf(padded, sizeof padded, "/proc/0%ld", (long)pid);
	if (stat(padded, &sb) == 0) return fail("stat(padded pid)", "a zero-padded pid resolved");

	// --- mkdir a working dir at root (absolute) ---
	// Stale-run self-heal: the pool PERSISTS across boots, so a mid-leg FAIL
	// leaves residue that would fail the NEXT boot's mkdir even after the
	// bug is fixed (the shared-fixture lesson: a fixture that is not reset
	// generates its own failures). Best-effort remove every name any leg
	// can leave behind, then the empty dir.
	const char *wdir = "/pouch-fs-probe";
	(void)unlink("/pouch-fs-probe/a.txt");
	(void)unlink("/pouch-fs-probe/b.txt");
	(void)unlink("/pouch-fs-probe/ext.txt");
	(void)rmdir("/pouch-fs-probe/d86/sub");
	(void)rmdir("/pouch-fs-probe/d86");
	(void)rmdir("/pouch-fs-probe/m86");
	(void)rmdir(wdir);
	if (mkdir(wdir, 0755) != 0) return fail("mkdir", "create working dir");

	// --- chdir + getcwd round-trip ---
	if (chdir(wdir) != 0) return fail("chdir", "into working dir");
	char cwd1[256];
	if (!getcwd(cwd1, sizeof cwd1)) return fail("getcwd", "post-chdir NULL");
	if (strcmp(cwd1, wdir) != 0) return fail("chdir/getcwd", "cwd mismatch");

	// --- open(O_CREAT) a regular file (RELATIVE path -> cwd-join) ---
	int fd = open("a.txt", O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fd < 0) return fail("open(O_CREAT)", "create a.txt");

	// --- write ---
	static const char payload[] = "clade-cl1a\n";
	const size_t plen = sizeof(payload) - 1;
	if (write(fd, payload, plen) != (ssize_t)plen) { close(fd); return fail("write", "short write"); }

	// --- ftruncate SHRINK a freshly-written file (11 -> 4 = "clad") -- the
	// SYS_WSTAT SIZE wire proof; the read-back below verifies the new length.
	// Tested on a fresh file (not the extend-then-shrink sequence, which
	// exercises a below-wire Stratum sparse-truncate edge -- see the extend
	// test's note). ---
	if (ftruncate(fd, 4) != 0) { close(fd); return fail("ftruncate", "shrink fresh 11->4"); }
	if (close(fd) != 0) return fail("close", "after write");

	// --- open(O_CREAT) without O_EXCL on an EXISTING file: must open, not fail ---
	int fd2 = open("a.txt", O_RDONLY | O_CREAT, 0644);
	if (fd2 < 0) return fail("open(O_CREAT existing)", "reopen a.txt");

	// --- read-back: exactly the 4 bytes ftruncate left ("clad") ---
	char rb[64];
	ssize_t n = read(fd2, rb, sizeof rb);
	close(fd2);
	if (n != 4) return fail("read", "wrong length after shrink");
	if (memcmp(rb, "clad", 4) != 0) return fail("read", "content mismatch");

	// --- ftruncate EXTEND on a SEPARATE fresh file (the lld FileOutputBuffer
	// pattern: create -> ftruncate to the total size -> write). Verified via
	// stat, then cleaned up. This is the load-bearing build-tool use of
	// ftruncate; the SHRINK above and this EXTEND together prove both
	// directions of the wire on fresh files. ---
	int fe = open("ext.txt", O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fe < 0) return fail("open(ext)", "create ext.txt");
	if (ftruncate(fe, 64) != 0) { close(fe); return fail("ftruncate", "extend fresh 0->64"); }
	close(fe);
	struct stat stx;
	if (stat("ext.txt", &stx) != 0) return fail("stat", "ext.txt after extend");
	if (stx.st_size != 64) return fail("ftruncate", "extend size not 64");
	if (unlink("ext.txt") != 0) return fail("unlink", "ext.txt cleanup");

	// --- O_EXCL on an existing file: must be EEXIST (mkstemp's contract) ---
	int fdx = open("a.txt", O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fdx >= 0) { close(fdx); return fail("open(O_EXCL)", "did not reject existing"); }
	if (errno != EEXIST) return fail("open(O_EXCL)", "errno not EEXIST");

	// --- fchmod (path form) via chmod ---
	if (chmod("a.txt", 0600) != 0) return fail("chmod", "set 0600");

	// --- access: exists + readable ---
	if (access("a.txt", F_OK) != 0) return fail("access", "F_OK on existing");
	if (access("a.txt", R_OK) != 0) return fail("access", "R_OK on 0600 owner");
	if (access("nope.txt", F_OK) == 0) return fail("access", "F_OK on absent succeeded");

	// --- rename ---
	if (rename("a.txt", "b.txt") != 0) return fail("rename", "a.txt -> b.txt");
	if (access("a.txt", F_OK) == 0) return fail("rename", "old name still present");
	if (access("b.txt", F_OK) != 0) return fail("rename", "new name absent");

	// --- realpath on a RELATIVE path (the form build tools actually use):
	// resolves against the per-Proc cwd and comes back absolute. ---
	char rpr[PATH_MAX];            // see the PATH_MAX note on the first realpath
	if (!realpath("b.txt", rpr)) return fail("realpath", "relative b.txt failed");
	if (rpr[0] != '/') return fail("realpath", "relative result not absolute");
	if (strcmp(rpr, "/pouch-fs-probe/b.txt") != 0)
		return fail("realpath", "relative result not cwd-joined");

	// --- readdir: the working dir must contain exactly b.txt (+ . / ..) ---
	DIR *d = opendir(".");
	if (!d) return fail("opendir", "cwd");
	int saw_b = 0, saw_a = 0, others = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		if (!strcmp(de->d_name, "b.txt")) saw_b = 1;
		else if (!strcmp(de->d_name, "a.txt")) saw_a = 1;
		else others++;
	}
	closedir(d);
	if (!saw_b) return fail("readdir", "b.txt not enumerated");
	if (saw_a)  return fail("readdir", "renamed-away a.txt still enumerated");
	if (others) return fail("readdir", "unexpected extra entry");

	// --- #86: the trailing-slash rows (POSIX 4.13, LINUX-shaped -- musl's
	// target ABI; where macOS diverges the Linux answer wins: open(O_CREAT)
	// on an absent "x/" is EISDIR not ENOENT, and rename(file, "absent/")
	// is ENOTDIR not ENOENT, per fs/namei.c do_renameat2's "unless the
	// source is a directory, trailing slashes give -ENOTDIR"). Pre-#86 the
	// splitter answered EINVAL for the WHOLE class -- wrong in both
	// directions -- so every leg here fails on the pre-fix libc. ---
	if (mkdir("d86/", 0755) != 0) return fail("mkdir(dir/)", "trailing slash must create");
	if (unlink("b.txt/") == 0) return fail("unlink(file/)", "resolved a file through a trailing slash");
	if (errno != ENOTDIR) return fail("unlink(file/)", "errno not ENOTDIR");
	if (access("b.txt", F_OK) != 0)
		return fail("unlink(file/)", "the file was DELETED (a strip-only fix does this)");
	if (unlink("d86/") == 0) return fail("unlink(dir/)", "unlinked a directory");
	if (errno != EISDIR) return fail("unlink(dir/)", "errno not EISDIR");
	if (unlink("nope86/") == 0) return fail("unlink(absent/)", "resolved an absent path");
	if (errno != ENOENT) return fail("unlink(absent/)", "errno not ENOENT");
	if (rmdir("b.txt/") == 0) return fail("rmdir(file/)", "removed a file");
	if (errno != ENOTDIR) return fail("rmdir(file/)", "errno not ENOTDIR");
	if (mkdir("b.txt/", 0755) == 0) return fail("mkdir(file/)", "created over a file");
	if (errno != EEXIST) return fail("mkdir(file/)", "errno not EEXIST");
	int f86 = open("c86/", O_WRONLY | O_CREAT, 0644);
	if (f86 >= 0) { close(f86); return fail("open(absent/ O_CREAT)", "created at a slash-terminated name"); }
	if (errno != EISDIR) return fail("open(absent/ O_CREAT)", "errno not EISDIR");
	f86 = open("d86/", O_WRONLY | O_CREAT, 0644);
	if (f86 >= 0) { close(f86); return fail("open(dir/ O_CREAT)", "opened a directory O_CREAT"); }
	if (errno != EISDIR) return fail("open(dir/ O_CREAT)", "errno not EISDIR");
	if (rename("b.txt/", "x86") == 0) return fail("rename(file/, x)", "renamed a file through a trailing slash");
	if (errno != ENOTDIR) return fail("rename(file/, x)", "errno not ENOTDIR");
	if (rename("b.txt", "gone86/") == 0) return fail("rename(f, absent/)", "renamed onto an absent slash name");
	if (errno != ENOTDIR) return fail("rename(f, absent/)", "errno not ENOTDIR (the do_renameat2 source rule)");
	if (rename("d86/", "m86") != 0) return fail("rename(dir/, m)", "a slashed directory source must rename");
	if (rename("m86", "d86") != 0) return fail("rename", "restore m86 -> d86");
	// The other splitter branch (a parent component before the leaf):
	if (mkdir("d86/sub/", 0755) != 0) return fail("mkdir(d/sub/)", "nested trailing slash must create");
	if (rmdir("d86/sub/") != 0) return fail("rmdir(d/sub/)", "nested trailing slash must remove");
	// A last component that is ".", ".." or the root, and an empty path.
	static const struct { char op; const char *a, *b; int want; } dots[] = {
		{ 'u', "d86/.",    0,        EISDIR },
		{ 'u', "d86/..",   0,        EISDIR },
		{ 'u', "/",        0,        EISDIR },
		{ 'u', "",         0,        ENOENT },
		{ 'r', "d86/.",    0,        EINVAL },
		{ 'r', "d86/..",   0,        ENOTEMPTY },
		{ 'r', "/",        0,        EBUSY },
		{ 'm', "d86/.",    0,        EEXIST },
		{ 'm', "/",        0,        EEXIST },
		{ 'm', "nope86/.", 0,        ENOENT },
		{ 'm', "",         0,        ENOENT },
		{ 'n', "d86/.",    "x86",    EBUSY },
		{ 'n', "b.txt",    "d86/..", EBUSY },
		{ 'n', "/",        "x86",    EBUSY },
		{ 'n', "b.txt",    "",       ENOENT },
	};
	for (unsigned i = 0; i < sizeof dots / sizeof dots[0]; i++) {
		errno = 0;
		int r = dots[i].op == 'u' ? unlink(dots[i].a)
		      : dots[i].op == 'r' ? rmdir(dots[i].a)
		      : dots[i].op == 'm' ? mkdir(dots[i].a, 0755)
		                          : rename(dots[i].a, dots[i].b);
		if (r == 0 || errno != dots[i].want) {
			printf("pouch-hello-fs: row %u: %c '%s' wants errno %d\n", i,
			       dots[i].op, dots[i].a, dots[i].want);
			return fail("last component", "wrong answer");
		}
	}
	if (rmdir("d86/") != 0) return fail("rmdir(dir/)", "trailing slash must remove");
	if (access("d86", F_OK) == 0) return fail("rmdir(dir/)", "d86 still present");

	// --- posix_spawn of a file that may run and is no image: ENOEXEC, through 9P. The
	//     answer comes from the parent's look: text, and then nothing at all. ---
	static const char *const noimg_path[2] = { "/pouch-fs-probe/notelf", "/pouch-fs-probe/empty" };
	static const char *const noimg_body[2] = { "echo hi\n", "" };
	for (int i = 0; i < 2; i++) {
		int nfd = open(noimg_path[i], O_WRONLY | O_CREAT | O_TRUNC, 0755);
		if (nfd < 0) return fail("posix_spawn(noimg)", "create");
		size_t want = strlen(noimg_body[i]);
		if (write(nfd, noimg_body[i], want) != (ssize_t)want) return fail("posix_spawn(noimg)", "write");
		(void)close(nfd);
		pid_t none = 0;
		char *const nargv[] = { (char *)noimg_path[i], NULL };
		int s_rc = posix_spawn(&none, noimg_path[i], NULL, NULL, nargv, environ);
		(void)unlink(noimg_path[i]);
		if (s_rc != ENOEXEC) {
			errno = s_rc;
			return fail("posix_spawn(noimg)", "must answer ENOEXEC");
		}
	}

	// --- no descriptor left: a name can still be made, renamed and removed, and one
	//     free descriptor is enough to create a file ---
	enum { MOST = 32768 };	/* more than any process may have, a system service too */
	static int full[MOST];
	int nfull = 0, last = open("u216", O_WRONLY | O_CREAT, 0644);
	if (last < 0 || close(last) != 0) return fail("full", "create u216");
	while (nfull < MOST && (last = dup(1)) >= 0) full[nfull++] = last;
	int full_errno = errno;
	int ctl = open("b.txt", O_RDONLY), ctl_errno = errno;
	int mk = mkdir("n216", 0755), mk_errno = errno;
	int rn = rename("n216", "m216"), rn_errno = errno;
	int rd = rmdir("m216"), rd_errno = errno;
	int un = unlink("u216"), un_errno = errno;
	if (nfull > 0) close(full[--nfull]);
	int one = open("o216", O_WRONLY | O_CREAT | O_EXCL, 0644), one_errno = errno;
	if (one >= 0) close(one);
	while (nfull > 0) close(full[--nfull]);
	if (last >= 0 || full_errno != EMFILE) return fail("full", "the table did not fill");
	if (ctl >= 0 || ctl_errno != EMFILE) return fail("full", "control: an open must answer EMFILE");
	if ((errno = mk_errno, mk) != 0) return fail("full", "mkdir");
	if ((errno = rn_errno, rn) != 0) return fail("full", "rename");
	if ((errno = rd_errno, rd) != 0) return fail("full", "rmdir");
	if ((errno = un_errno, un) != 0) return fail("full", "unlink");
	if ((errno = one_errno, one) < 0) return fail("full", "open(O_CREAT) with one descriptor free");
	if (unlink("o216") != 0) return fail("full", "unlink o216");

	// --- unlink ---
	if (unlink("b.txt") != 0) return fail("unlink", "b.txt");
	if (access("b.txt", F_OK) == 0) return fail("unlink", "b.txt still present");

	// --- rmdir (chdir back to root first; a dir cannot be removed as cwd) ---
	if (chdir("/") != 0) return fail("chdir", "back to root");
	if (rmdir(wdir) != 0) return fail("rmdir", "working dir");
	if (access(wdir, F_OK) == 0) return fail("rmdir", "working dir still present");

	printf("pouch-hello-fs: pid=%d cwd0=%s -- ALL WIRES PASS\n", (int)pid, cwd0);
	return 0;
}

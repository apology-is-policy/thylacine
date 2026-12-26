/* /pouch-hello-pty -- the PTY-3 proving binary.
 *
 * Exercises the pouch pty boundary-line (0021-pouch-pty, PTY-DESIGN.md
 * section 7): a pouch/Linux program reaches the PTY-2 ptyfs server + the
 * PTY-1 kernel controlling-terminal syscalls through the STANDARD POSIX
 * calls, translated by the tty ioctl dispatcher + the seam numbers.
 *
 * The GATE is the deterministic control surface -- this one Proc is both
 * the terminal emulator (master) and the session (slave), the same
 * two-roles-one-flow shape as the native /bin/pty-probe:
 *
 *   posix_openpt/grantpt/unlockpt -> /dev/pts/ptmx mint + no-op dance
 *   ptsname_r                     -> TIOCGPTN = the fstat qid decode
 *   isatty                        -> TIOCGWINSZ; 1 on master+slave,
 *                                    0 on a pipe (stdout here)
 *   tcgetattr                     -> the fresh-pts FULL COOKED default
 *   cfmakeraw + tcsetattr         -> the five-flag ctl decompose + readback
 *   TIOCSWINSZ / TIOCGWINSZ       -> the ctl winsize op (+ live WINCH)
 *   setsid + TIOCSCTTY + tcsetpgrp-> the kernel session dance (89/95/96/97)
 *   cooked ISIG ^C                -> SIGINT handler fires; the 0x03 is
 *                                    CONSUMED (never a slave byte) --
 *                                    SignalXorByte through the POSIX view --
 *                                    and it DISCARDS the pending canonical
 *                                    line (POSIX NOFLSH-clear; PTY-DESIGN
 *                                    "ISIG characters DISCARD the pending
 *                                    line", 2026-08-17)
 *   cooked ^D                     -> a read ends without it; on an empty
 *                                    line it returns 0, once
 *   O_NONBLOCK                    -> a read of an empty line is EAGAIN
 *   close(master)                 -> SIGHUP handler fires + slave EOF
 *                                    (drain-then-EOF)
 *   kill/raise of a tty signum    -> EPERM (receive-only; the kernel
 *                                    I-39 POST gate, surfaced POSIX-shaped)
 *   forkpty                       -> -1 (fork is ENOSYS in pouch; a
 *                                    pre-existing pouch-wide seam, not a
 *                                    pty gap -- asserted honest-fail)
 */
#define _GNU_SOURCE   /* ptsname_r */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <sys/ioctl.h>

#define CHECK(cond, msg)                                                   \
	do {                                                               \
		if (!(cond)) {                                             \
			printf("pouch-hello-pty: FAIL %s (errno=%d)\n",    \
			       (msg), errno);                              \
			return 1;                                          \
		}                                                          \
	} while (0)

static volatile sig_atomic_t got_winch;
static volatile sig_atomic_t got_int;
static volatile sig_atomic_t got_hup;

static void on_winch(int sig) { (void)sig; got_winch = 1; }
static void on_int(int sig)   { (void)sig; got_int = 1; }
static void on_hup(int sig)   { (void)sig; got_hup = 1; }

/* Bounded wait for an async note delivery: each poll timeout is an
 * EL0-return (a delivery point) + yields to ptyfs. `fd` must have no
 * pending POLLIN data (a ready fd just makes the loop spin faster --
 * still bounded). */
static int wait_flag(volatile sig_atomic_t *flag, int fd)
{
	for (int i = 0; i < 300 && !*flag; i++) {
		struct pollfd p = { .fd = fd, .events = POLLIN, .revents = 0 };
		poll(&p, 1, 10);
	}
	return *flag != 0;
}

/* Ends a read that waits although it was told not to, so that it fails with a line. */
static volatile sig_atomic_t answered;
static void *type_a_line_late(void *mfd)
{
	for (int i = 0; i < 500 && !answered; i++)
		poll(0, 0, 10);
	if (!answered && write(*(const int *)mfd, "\n", 1) != 1)
		perror("pouch-hello-pty: the late line");
	return 0;
}

int main(int argc, char **argv)
{
	/* --- #55c: the CONSOLE mode (`pouch-hello-pty cons`) ----------
	 * Run FROM ut in a live session so fd 1 is a real inherited cons
	 * fd (the boot prover pipes the probe's stdio, so it cannot carry
	 * this leg). Proves the 0026 cons arm end-to-end: the is-a-cons
	 * qid decode (bit 41) -> TIOCGWINSZ served from /dev/winsize
	 * (aurora's live grid) -> isatty truth on the console ->
	 * TIOCSWINSZ EPERM (renderer-owned geometry) -> tcgetattr ENOTTY
	 * (the console termios stays with the consctl delegation chain --
	 * the documented ARCH 23.5.3 seam). */
	if (argc > 1 && strcmp(argv[1], "cons") == 0) {
		/* fd 1, not fd 0: ut gives an un-redirected fg child a PIPE
		 * stdin on the console (the PTY-4b rule -- Inherit only under
		 * job control, which is pts-only), but stdout rides
		 * stdio_inherit = the cons Spoor. fd 1 is also the fd musl's
		 * stdio line-buffering probe targets -- the load-bearing one. */
		struct winsize ws;
		CHECK(ioctl(1, TIOCGWINSZ, &ws) == 0,
		      "TIOCGWINSZ(cons stdout)");
		CHECK(isatty(1) == 1, "isatty(cons stdout)");
		errno = 0;
		CHECK(ioctl(1, TIOCSWINSZ, &ws) == -1 && errno == EPERM,
		      "TIOCSWINSZ(cons) is EPERM");
		struct termios tio;
		errno = 0;
		CHECK(tcgetattr(1, &tio) == -1 && errno == ENOTTY,
		      "tcgetattr(cons) is ENOTTY (the documented seam)");
		printf("pty-cons: %ux%u isatty=1 setws=EPERM tcgetattr=ENOTTY OK\n",
		       (unsigned)ws.ws_col, (unsigned)ws.ws_row);
		return 0;
	}

	/* --- A. mint + name ------------------------------------------- */
	int mfd = posix_openpt(O_RDWR | O_NOCTTY);
	CHECK(mfd >= 0, "posix_openpt(/dev/pts/ptmx)");
	CHECK(grantpt(mfd) == 0, "grantpt");
	CHECK(unlockpt(mfd) == 0, "unlockpt (TIOCSPTLCK no-op)");

	char sname[32];
	CHECK(ptsname_r(mfd, sname, sizeof(sname)) == 0,
	      "ptsname_r (TIOCGPTN qid decode)");
	CHECK(strncmp(sname, "/dev/pts/", 9) == 0, "ptsname shape");

	int sfd = open(sname, O_RDWR);
	CHECK(sfd >= 0, "open(slave)");

	/* --- B. isatty ------------------------------------------------- */
	CHECK(isatty(mfd) == 1, "isatty(master)");
	CHECK(isatty(sfd) == 1, "isatty(slave)");
	errno = 0;
	CHECK(isatty(1) == 0, "isatty(stdout=pipe) is 0");

	/* --- C. the fresh-pts cooked default --------------------------- */
	struct termios tio0;
	CHECK(tcgetattr(sfd, &tio0) == 0, "tcgetattr(slave)");
	CHECK((tio0.c_lflag & ICANON) && (tio0.c_lflag & ECHO) &&
	      (tio0.c_lflag & ISIG), "cooked default lflag (icanon+echo+isig)");
	CHECK(tio0.c_iflag & ICRNL, "cooked default iflag (icrnl)");
	CHECK((tio0.c_oflag & OPOST) && (tio0.c_oflag & ONLCR),
	      "cooked default oflag (opost+onlcr)");
	CHECK(tio0.c_cc[VINTR] == 0x03, "VINTR is ^C");
	CHECK(tio0.c_cc[VEOF] == 0x04, "VEOF is ^D");

	/* --- D. raw + restore ------------------------------------------ */
	struct termios raw = tio0;
	cfmakeraw(&raw);
	CHECK(tcsetattr(sfd, TCSANOW, &raw) == 0, "tcsetattr(raw)");
	struct termios chk;
	CHECK(tcgetattr(sfd, &chk) == 0, "tcgetattr(raw readback)");
	CHECK(!(chk.c_lflag & (ICANON | ECHO | ISIG)) &&
	      !(chk.c_iflag & ICRNL) && !(chk.c_oflag & ONLCR),
	      "raw readback (all five clear)");
	CHECK(tcsetattr(sfd, TCSAFLUSH, &tio0) == 0, "tcsetattr(restore cooked)");
	CHECK(tcgetattr(sfd, &chk) == 0 && (chk.c_lflag & ICANON),
	      "cooked restore readback");

	/* --- E. winsize ------------------------------------------------ */
	struct winsize ws = { .ws_row = 24, .ws_col = 80 };
	CHECK(ioctl(mfd, TIOCSWINSZ, &ws) == 0, "TIOCSWINSZ(master)");
	struct winsize rd;
	memset(&rd, 0, sizeof(rd));
	CHECK(ioctl(sfd, TIOCGWINSZ, &rd) == 0, "TIOCGWINSZ(slave)");
	CHECK(rd.ws_row == 24 && rd.ws_col == 80, "winsize readback 80x24");

	/* --- F. the session dance (kernel 89/95/96/97) ----------------- */
	/* Before it has a session of its own: no leader takes a terminal, and this
	 * one controls no session, so its foreground is not the caller's to set. */
	CHECK(ioctl(sfd, TIOCSCTTY, 0) == -1 && errno == EPERM, "TIOCSCTTY without a session is EPERM");
	CHECK(tcsetpgrp(sfd, 0x7ffffff0) == -1 && errno == ENOTTY, "tcsetpgrp on a terminal not ours is ENOTTY");
	CHECK(tcgetpgrp(sfd) == -1 && errno == ENOTTY, "tcgetpgrp there is ENOTTY too");
	long sid = setsid();
	CHECK(sid > 0, "setsid (SYS_SETSID=89)");
	CHECK(getsid(0) == (pid_t)sid, "getsid(0) round-trip");
	CHECK(getpgid(0) == (pid_t)sid, "getpgid(0) == new sid");
	CHECK(ioctl(sfd, TIOCSCTTY, 0) == 0, "TIOCSCTTY (SYS_TTY_ACQUIRE)");
	CHECK(tcgetpgrp(sfd) == (pid_t)sid, "tcgetpgrp == leader pgid");
	CHECK(tcsetpgrp(sfd, (pid_t)sid) == 0, "tcsetpgrp (idempotent re-seat)");
	CHECK(tcsetpgrp(sfd, 0x7ffffff0) == -1 && errno == EPERM, "tcsetpgrp to a group with nobody in it is EPERM");
	CHECK(tcgetpgrp(sfd) == (pid_t)sid, "and moves nothing");

	/* --- G. live WINCH through the fg session ---------------------- */
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_winch;
	CHECK(sigaction(SIGWINCH, &sa, 0) == 0, "sigaction(SIGWINCH)");
	ws.ws_row = 25; ws.ws_col = 81;
	CHECK(ioctl(mfd, TIOCSWINSZ, &ws) == 0, "TIOCSWINSZ(changed)");
	CHECK(wait_flag(&got_winch, sfd), "SIGWINCH handler fired");

	/* --- H. cooked ISIG ^C: signal, never a byte ------------------- */
	sa.sa_handler = on_int;
	CHECK(sigaction(SIGINT, &sa, 0) == 0, "sigaction(SIGINT)");
	CHECK(write(mfd, "x\x03y\r", 4) == 4, "master types x ^C y CR");
	char buf[16];
	long r = read(sfd, buf, sizeof(buf));
	/* POSIX NOFLSH-clear (PTY-DESIGN "ISIG characters DISCARD the pending
	 * line", 2026-08-17): the ^C is consumed AND it discards the pending "x",
	 * so the slave line is "y\n" -- as on Linux. (It used to read "xy\n": the
	 * old mode-write reset had masked the missing flush by accident.) */
	CHECK(r == 2 && buf[0] == 'y' && buf[1] == '\n',
	      "slave line is y\\n (the ^C consumed + it discarded the pending x, CR->NL)");
	CHECK(wait_flag(&got_int, sfd), "SIGINT handler fired (ISIG)");
	/* drain the echo so the master side is clean: "xy\r\n" -- the x was
	 * echoed when typed (the discard is of the assembly, not of the echo
	 * already on the master side); the ^C is never echoed; the NL echo is
	 * ONLCR-expanded. */
	r = read(mfd, buf, sizeof(buf));
	CHECK(r == 4 && buf[0] == 'x' && buf[1] == 'y' &&
	      buf[2] == '\r' && buf[3] == '\n', "echo is xy CRNL (no ^C leak)");

	/* --- H2. cooked ^D: the end of the input, never a byte --------- */
	struct pollfd in = { .fd = sfd, .events = POLLIN };
	CHECK(write(mfd, "z\x04\x04", 3) == 3, "master types z ^D ^D");
	CHECK(poll(&in, 1, 5000) == 1 && read(sfd, buf, sizeof(buf)) == 1 && buf[0] == 'z',
	      "the first ^D hands over z, and is not in it");
	CHECK(poll(&in, 1, 5000) == 1 && read(sfd, buf, sizeof(buf)) == 0,
	      "the second, on an empty line, ends the input");
	CHECK(poll(&in, 1, 0) == 0, "once: the terminal goes on");
	r = read(mfd, buf, sizeof(buf));
	CHECK(r == 1 && buf[0] == 'z', "echo is z (no ^D)");

	/* --- H3. O_NONBLOCK: an empty line is EAGAIN, not a wait -------- */
	{
		const int fl = fcntl(sfd, F_GETFL);
		pthread_t late;
		CHECK(fl >= 0 && fcntl(sfd, F_SETFL, fl | O_NONBLOCK) == 0 &&
		      (fcntl(sfd, F_GETFL) & O_NONBLOCK), "the slave is told not to wait");
		CHECK(pthread_create(&late, 0, type_a_line_late, &mfd) == 0, "a thread that types in five seconds");
		errno = 0;
		r = read(sfd, buf, sizeof(buf));
		const int e = errno;
		answered = 1;
		CHECK(r == -1 && e == EAGAIN, "a read of the empty line is EAGAIN at once");
		CHECK(pthread_join(late, 0) == 0, "and nobody had to type");
		CHECK(write(mfd, "n\r", 2) == 2 && poll(&in, 1, 5000) == 1, "master types n CR");
		CHECK(read(sfd, buf, sizeof(buf)) == 2 && buf[0] == 'n' && buf[1] == '\n',
		      "a line that is there is read as ever");
		CHECK(fcntl(sfd, F_SETFL, fl) == 0, "and the slave waits again");
		int on = 1, off = 0;             /* the other door to the same bit */
		CHECK(ioctl(sfd, FIONBIO, &on) == 0 && (fcntl(sfd, F_GETFL) & O_NONBLOCK), "FIONBIO sets it too");
		errno = 0;
		CHECK(poll(&in, 1, 0) == 0 && read(sfd, buf, sizeof(buf)) == -1 && errno == EAGAIN,
		      "and the empty line is EAGAIN");
		CHECK(ioctl(sfd, FIONBIO, &off) == 0 && fcntl(sfd, F_GETFL) == fl, "and clears it");
		r = read(mfd, buf, sizeof(buf));
		CHECK(r == 3 && buf[0] == 'n' && buf[1] == '\r' && buf[2] == '\n', "echo is n CRNL");
	}

	/* --- I. the receive-only tty family + widened sigaction -------- */
	sa.sa_handler = on_hup;
	CHECK(sigaction(SIGHUP, &sa, 0) == 0, "sigaction(SIGHUP)");
	sa.sa_handler = SIG_DFL;
	CHECK(sigaction(SIGTSTP, &sa, 0) == 0, "sigaction(SIGTSTP) accepted");
	CHECK(sigaction(SIGQUIT, &sa, 0) == 0, "sigaction(SIGQUIT) accepted");
	CHECK(sigaction(SIGTTIN, &sa, 0) == 0, "sigaction(SIGTTIN) accepted");
	errno = 0;
	CHECK(kill(0, SIGHUP) == -1 && errno == EPERM,
	      "kill(SIGHUP) is EPERM (receive-only; the kernel POST gate)");
	errno = 0;
	CHECK(raise(SIGTSTP) == -1 && errno == EPERM,
	      "raise(SIGTSTP) is EPERM (receive-only)");
	errno = 0;
	CHECK(raise(SIGTTIN) == -1 && errno == EPERM,
	      "raise(SIGTTIN) is EPERM (receive-only)");

	/* --- J. forkpty: honest-fail (fork is ENOSYS in pouch) --------- */
	{
		int am = -1;
		errno = 0;
		CHECK(forkpty(&am, 0, 0, 0) == -1,
		      "forkpty fails honestly (no fork in pouch)");
	}

	/* --- K. teardown: HUP on last-master close + drain-then-EOF ---- */
	CHECK(close(mfd) == 0, "close(master)");
	r = read(sfd, buf, sizeof(buf));
	CHECK(r == 0, "slave EOF after master close");
	CHECK(wait_flag(&got_hup, sfd), "SIGHUP handler fired (last master)");
	CHECK(close(sfd) == 0, "close(slave)");

	printf("pouch-hello-pty: exit 0\n");
	return 0;
}

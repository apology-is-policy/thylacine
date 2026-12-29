/* What joey says of the children that end: the functions of usr/joey/joey.c over a made-up wait. Each console write has
 * to be one whole line, since another program's can land between two. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* ACTUAL_WAIT */

static const struct child { long pid; int st; } *ends;      /* who ends, in this order; a pid of 0 closes the list */
static long asked;                                          /* the pid of the last wait for one child, -1 for any */
static int answers, bad;                                    /* answers: how many a wait for any child gives, then -1 */
static char said[1 << 14];

static long t_puts(const char *s, size_t n) {
    if (n == 0 || s[n - 1] != '\n' || memchr(s, '\n', n - 1)) { fprintf(stderr, "a write that is no whole line: %.*s\n", (int)n, s); bad = 1; }
    strncat(said, s, n);
    return (long)n;
}
#ifdef IN_PIECES
static long t_putstr(const char *s) { return t_puts(s, strlen(s)); }
#endif
static long t_wait_pid_for(int pid, int flags, int *st) {
    asked = pid;
    if (pid > 0) return pid;
    if (!(flags & WAIT_PACKED)) { fprintf(stderr, "a wait that tells no death by note from an exit\n"); bad = 1; }
    if (answers == 0) return -1;
    if (ends->pid == 0) {
        if (!(flags & WAIT_WNOHANG)) { fprintf(stderr, "a sweep that blocks\n"); bad = 1; }
        return 0;
    }
    answers--; *st = ends->st;
    return ends++->pid;
}

/* ACTUAL_REAPED */

#define KILLED(n) (n)
#define EXITED(n) ((n) << 8)
enum { LOGIN = 90, CARDFS = 21, CORVUS = 22 };
static char expect[1 << 14];

static void begin(const struct child *list, int full) {
    said[0] = expect[0] = 0; ends = list; answers = 1000; asked = 0;
    g_joey_daemon_count = 0; g_joey_daemon_overflow = full;
    joey_daemon_record(CARDFS, "warden"); joey_daemon_record(CORVUS, "corvus");
}
static void end(const char *name) {
    if (bad || strcmp(said, expect)) { fprintf(stderr, "%s:\n%s-- and expected was\n%s", name, said, expect); bad = 1; }
}

int main(void) {
    static const struct child sweep[] = { { CARDFS, KILLED(9) }, { 7, EXITED(3) }, { CORVUS, EXITED(73) }, { 1234567, KILLED(15) }, { 0, 0 } };
    begin(sweep, 0); reap_adopted_orphans();
    strcpy(expect, "joey: DAEMON EXITED: warden pid=21 signal=9\njoey: reaped adopted orphan pid=7 status=3\n"
                   "joey: DAEMON EXITED: corvus pid=22 status=73\njoey: reaped adopted orphan pid=1234567 signal=15\n");
    end("a sweep");

    begin(sweep, 1); reap_adopted_orphans();
#define UNKNOWN "joey: reaped child (daemon-or-orphan UNKNOWN: registry overflowed) pid="
    strcpy(expect, UNKNOWN "21 signal=9\n" UNKNOWN "7 status=3\n" UNKNOWN "22 status=73\n" UNKNOWN "1234567 signal=15\n");
    end("a full table");

    static const struct child session[] = { { 7, EXITED(3) }, { CARDFS, KILLED(9) }, { 8, EXITED(0) }, { LOGIN, 0 }, { 9, 0 }, { 0, 0 } };
    begin(session, 0); wait_session(LOGIN);
    strcpy(expect, "joey: DAEMON EXITED: warden pid=21 signal=9\njoey: reaped adopted orphan pid=7 status=3\njoey: reaped adopted orphan pid=8 status=0\n");
    end("a session");
    if (ends->pid != 9) { fprintf(stderr, "a session: it waited behind the login's end\n"); bad = 1; }

    begin(session, 1); wait_session(LOGIN);
    strcpy(expect, UNKNOWN "7 status=3\n" UNKNOWN "21 signal=9\n" UNKNOWN "8 status=0\n");
    end("a session with a full table");

    static struct child many[SESSION_ORPHANS + 4];
    for (int i = 0; i < SESSION_ORPHANS + 2; i++) many[i].pid = 100 + i;
    many[SESSION_ORPHANS + 2].pid = LOGIN;
    begin(many, 0); wait_session(LOGIN);
    for (int i = 0; i < SESSION_ORPHANS; i++) snprintf(expect + strlen(expect), 80, "joey: reaped adopted orphan pid=%d status=0\n", 100 + i);
    strcat(expect, "joey: and more adopted orphans: 2\n");
    end("a session with many orphans");

    begin(session, 0); answers = 1; wait_session(LOGIN);
    strcpy(expect, "joey: reaped adopted orphan pid=7 status=3\n");
    end("a wait without an answer");
    if (asked != LOGIN) { fprintf(stderr, "a wait without an answer: nobody waited for the login\n"); bad = 1; }

    static char name[400]; memset(name, 'n', sizeof(name) - 1);
    static const struct child one[] = { { 5, EXITED(1) }, { 0, 0 } };
    begin(one, 0); joey_daemon_record(5, name); reap_adopted_orphans();
    snprintf(expect, sizeof(expect), "joey: DAEMON EXITED: %.*s\n", 319 - 21, name);
    end("a name without an end");
    if (!bad) puts("PASS");
    return bad;
}

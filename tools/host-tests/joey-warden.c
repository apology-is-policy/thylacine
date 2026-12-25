/* What joey makes of warden's line, and how long it asks for /srv/net, over a mocked pipe, name
 * and clock. */
#include <stdio.h>
#include <string.h>

#define T_WALK_OPEN_FROM_ROOT (-1L)
#define T_OREAD 0
#define T_CLOCK_MONOTONIC 1
struct t_timespec { long tv_sec, tv_nsec; };

static const char *g_line;
static long g_len, g_at, g_fails_at;    /* the pipe: its bytes, and where a read fails */
static int g_opens, g_good, g_waits, g_said, g_stopped;
static long g_us, g_open_us;            /* the clock, and what an open takes of it */
static long t_read(long fd, void *buf, unsigned long n) {
    if (fd != 7 || n != 1) return -22;
    if (g_at == g_fails_at) return -5;
    if (g_at == g_len) return 0;
    *(char *)buf = g_line[g_at++];
    return 1;
}
static long t_open(long from, const char *path, size_t len, unsigned long mode) {
    (void)from; (void)mode;
    if (strlen(path) != len || strcmp(path, "/srv/net") != 0) return -22;
    g_us += g_open_us;
    return ++g_opens == g_good ? 41 : -2;
}
static long t_clock_gettime(int which, struct t_timespec *t) {
    if (which != T_CLOCK_MONOTONIC || g_stopped) return -1;
    t->tv_sec = 100 + g_us / 1000000;
    t->tv_nsec = g_us % 1000000 * 1000;
    return 0;
}
static long t_torpor_wait(unsigned int *word, unsigned int is, long us) {
    if (*word != is) return -11;
    g_us += us;
    g_waits++;
    return 0;
}
static long t_putstr(const char *s) { (void)s; g_said++; return 0; }

/* ACTUAL_WARDEN */

static int g_bad;
static void check(int ok, const char *what) { if (!ok) { g_bad = 1; fprintf(stderr, "FAIL %s\n", what); } }
static int heard(const char *line, long len, long fails_at, int *netd) {
    g_line = line; g_len = len; g_at = 0; g_fails_at = fails_at;
    return joey_read_ready_line(7, netd);
}
static int says(const char *line, int want, int want_netd) {
    int netd = !want_netd;
    return heard(line, (long)strlen(line), -1, &netd) == want && netd == want_netd;
}
static int refused(const char *line, long len, long fails_at) {
    int netd = 0;
    return heard(line, len, fails_at, &netd) == -1 && netd == 0;
}
static long asks(int kept, int good, long open_us, int stopped) {
    g_opens = g_waits = g_said = 0; g_us = 0;
    g_good = good; g_open_us = open_us; g_stopped = stopped;
    return joey_open_net(kept);
}
int main(void) {
    int netd = 0;
    check(says("READY\n", 1, 0) && says("STAYING\n", 2, 0), "the two words alone");
    check(says("READY netd\n", 1, 1) && says("STAYING netd\n", 2, 1), "netd behind either word");
    check(says("STAYING other netd\n", 2, 1) && says("READY netd other\n", 1, 1), "netd among others");
    check(says("READY other\n", 1, 0) && says("READY net\n", 1, 0) && says("READY ne netx\n", 1, 0) &&
          says("READY netdx\n", 1, 0) && says("READY xnetd\n", 1, 0), "another name is not netd");
    check(heard("", 0, -1, &netd) == 0, "an end without a line is a warden that has nothing to keep");
    check(refused("READY", 5, -1) && refused("READY\n", 6, 3), "a line that breaks off");
    check(refused("HELLO\n", 6, -1) && refused("READYnetd\n", 10, -1) && refused("REA\n", 4, -1) &&
          refused("\n", 1, -1), "another line");
    check(refused("READY\0x\n", 8, -1), "a byte of nothing in it");
    static char full[200];
    memset(full, ' ', sizeof(full));
    memcpy(full, "READY", 5);
    check(refused(full, sizeof(full), -1), "a line without an end");

    check(asks(0, 0, 0, 0) == -2 && g_opens == 1 && !g_waits && !g_said, "nobody waits for a netd that warden does not keep");
    check(asks(0, 1, 0, 0) == 41 && asks(1, 1, 0, 0) == 41 && g_opens == 1 && !g_said, "one that is there is opened at once");
    check(asks(1, 30, 0, 0) == 41 && g_opens == 30 && g_waits == 29 && g_said == 1, "one that comes back is waited for, and said once");
    check(asks(1, 0, 0, 0) == -2 && g_us >= 12000000 && g_us <= 16000000, "and not for ever");
    check(asks(1, 0, 5000000, 0) == -2 && g_us <= 21000000, "opens that take long count");
    check(asks(1, 0, 0, 1) == -2 && g_waits < 100, "nor with a clock that stands");
    return g_bad;
}

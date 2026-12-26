/* joey's look at four sessions' memory, over mocked logins: a system that keeps the accounts apart
 * passes, and each way of not doing it is said by its own message. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define POLLIN 1
struct pollfd { int fd; short events, revents; };
struct registry_login_probe { long pid, input, output; };

enum world { WHOLE, NOISY, BYTEWISE, STATIC, SHARED, MISPAID, TWICE, UNCOUNTED, MOVED, ENDLESS, KEPT, HALF_KEPT,
             STUCK, CROSSED, UNREAPED, MUTE, HUNG_UP, NO_ROOM, NO_ROOM_0, GARBLED, MUTE_AFTER, WORLDS };
static enum world g_world;
static struct { long account, taken; char out[1024]; size_t len, at; int gone; } g_s[4];
static long g_left;
static int g_logged_out, g_sweeps;
static long g_unreaped;
static char g_said[1024];

static long t_putstr(const char *s) { strncat(g_said, s, sizeof(g_said) - strlen(g_said) - 1); return 0; }
static const char *itoa_dec(long v, char *buf, size_t n) { snprintf(buf, n, "%ld", v); return buf; }
static void says(int i, const char *s) {
    size_t n = strlen(s);
    memmove(g_s[i].out, g_s[i].out + g_s[i].at, g_s[i].len - g_s[i].at);
    g_s[i].len -= g_s[i].at; g_s[i].at = 0;
    if (g_s[i].len + n > sizeof(g_s[i].out)) abort();
    memcpy(g_s[i].out + g_s[i].len, s, n); g_s[i].len += n;
}
static void memory(int i, const char *mode) {
    char line[128];
    if (g_world == GARBLED) snprintf(line, sizeof line, "capacity-probe: %s account=%ld\n$ 1 2 ", mode, g_s[i].account);
    else snprintf(line, sizeof line, "capacity-probe: %s account=%ld taken=%ld left=%ld\n\x1b[1m$ \x1b[0m",
                  mode, g_s[i].account, g_s[i].taken, g_left);
    says(i, line);
}
static int registry_probe_send(struct registry_login_probe *p, const char *text, size_t len) {
    int i = (int)p->input; long mib;
    if (len != strlen(text) || text[len - 1] != '\r' || g_s[i].gone) abort();
    /* The shell draws the line it is given again and again. */
    for (int k = 0; k < 2; k++) { says(i, "\r\x1b[2K$ "); says(i, text); }
    says(i, "\n");
    if (g_world == HUNG_UP) { g_s[i].at = g_s[i].len; return 0; }
    if (g_world == MUTE && i == 2) return 0;
    if (g_world == MUTE_AFTER && i == 2 && g_logged_out) return 0;
    if (g_world == NOISY) { g_s[i].taken += 700; g_left -= 1500; }
    if (!strcmp(text, "capacity-probe session\r")) { memory(i, "session"); return 0; }
    if (sscanf(text, "capacity-probe hold %ld &\r", &mib) != 1) abort();
    says(i, "[1] 4711\r\n");
    if ((g_world == NO_ROOM && i == 1) || (g_world == NO_ROOM_0 && i == 0)) return 0;
    long kib = mib * 2048;
    int payer = g_world == MISPAID ? 2 : i;
    if (g_world == TWICE) g_s[2].taken += kib;
    g_s[payer].taken += g_world == UNCOUNTED ? kib / 2 : kib;
    if (g_world != ENDLESS) g_left -= kib;
    if (g_world == MOVED) g_s[i].account += 10;
    memory(i, "hold");
    return 0;
}
static long t_poll(struct pollfd *p, unsigned long n, long ms) {
    (void)ms;
    if (n != 1 || !(p->events & POLLIN)) abort();
    return g_s[p->fd].at < g_s[p->fd].len || g_world == HUNG_UP;
}
static long t_read(long fd, unsigned char *buf, size_t n) {
    size_t have = g_s[fd].len - g_s[fd].at;
    if (g_world == BYTEWISE && n > 3) n = 3;
    if (n > have) n = have;
    memcpy(buf, g_s[fd].out + g_s[fd].at, n); g_s[fd].at += n;
    return (long)n;
}
static void reap_adopted_orphans(void) {
    if (g_world == UNREAPED || !g_logged_out || --g_sweeps) return;
    g_left += g_unreaped;
}
static int registry_probe_finish(struct registry_login_probe *p) {
    int i = (int)p->input;
    if (g_s[i].gone) abort();
    g_s[i].gone = g_logged_out = 1;
    /* What was set aside comes back at once, what the program held when it has been waited for. */
    if (g_world != KEPT) g_left += g_s[i].taken / 2;
    g_unreaped = g_world == KEPT || g_world == HALF_KEPT ? 0 : g_s[i].taken - g_s[i].taken / 2;
    g_sweeps = g_world == BYTEWISE ? 4 : 1;
    if (g_world == NOISY) g_left -= 24 * 1024;
    if (g_world == CROSSED) g_s[0].taken += 64 * 1024;
    return g_world == STUCK ? -1 : 0;
}

/* ACTUAL_SESSIONS */

static int g_bad;
static void world(enum world w, const char *want) {
    struct registry_login_probe ps[4];
    g_world = w; g_said[0] = 0; g_left = 1700 * 1024; g_logged_out = 0;
    memset(g_s, 0, sizeof g_s);
    for (int i = 0; i < 4; i++) {
        ps[i].pid = 100 + i; ps[i].input = ps[i].output = i;
        g_s[i].account = 40 + 3 * i; g_s[i].taken = 9000 + 100 * i;
    }
    if (w == STATIC) g_s[2].account = 1;
    if (w == SHARED) g_s[3].account = g_s[0].account;
    int rc = sessions_beside_each_other(ps);
    if (rc != (w <= BYTEWISE ? 0 : -1) || !strstr(g_said, want)) {
        g_bad = 1; fprintf(stderr, "FAIL %s; rc %d, said: %s\n", want, rc, g_said);
    }
}
int main(void) {
    world(WHOLE, "joey: four sessions, four accounts;");
    world(NOISY, "a logout returns it");
    world(BYTEWISE, "each pays for its own memory");
    world(STATIC, "a session on a static account, 1\n");
    world(SHARED, "two sessions on account, 40\n");
    world(MISPAID, "what a session took is not on its account, off by KiB, -65536\n");
    world(TWICE, "a session at rest pays for another, KiB, 196608\n");
    world(UNCOUNTED, "what a session took is not on its account, off by KiB, -32768\n");
    world(MOVED, "another account than before, 50\n");
    world(ENDLESS, "the machine has not less, KiB, 0\n");
    world(KEPT, "a logout gave back KiB, 0\n");
    world(HALF_KEPT, "a logout gave back KiB, 70086\n");
    world(UNREAPED, "a logout gave back KiB, 70086\n");
    world(STUCK, "the logout of session, 1\n");
    world(CROSSED, "another's logout changed an account by KiB, 65536\n");
    world(MUTE, "no word from session, 2\n");
    world(HUNG_UP, "no word from session, 0\n");
    world(NO_ROOM, "64 MiB not had by session, 1\n");
    world(NO_ROOM_0, "32 MiB not had by session, 0\n");
    world(GARBLED, "no word from session, 0\n");
    world(MUTE_AFTER, "no word after a logout from session, 2\n");
    if (!g_bad) puts("PASS joey-sessions");
    return g_bad;
}

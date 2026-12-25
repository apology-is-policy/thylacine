/* What joey makes of a look for the mark that says a system has no owner, over a mocked open: only
 * a name that is not there says that there is one, and nobody is told to cut the power because of
 * an error that can pass. */
#include <stdio.h>
#include <string.h>

#define T_WALK_OPEN_FROM_ROOT (-1L)
#define T_OREAD 0
static long g_answer;
static int g_closed;
static char g_said[1024];
static long t_open(long from, const char *path, size_t len, unsigned long mode) {
    (void)from; (void)mode;
    return strlen(path) == len && strcmp(path, "/var/lib/corvus/unfounded") == 0 ? g_answer : -22;
}
static long t_close(long fd) { g_closed = (int)fd; return 0; }
static long t_putstr(const char *s) { strncat(g_said, s, sizeof(g_said) - strlen(g_said) - 1); return 0; }

/* ACTUAL_OWNER */

static int g_bad;
static void check(int ok, const char *what) { if (!ok) { g_bad = 1; fprintf(stderr, "FAIL %s\n", what); } }
static enum owner look(long answer) { long err = 0; g_answer = answer; return owner_of_the_system(&err); }

/* `n` looks in a row that all answer `err`: at which one the person is told to switch off, 0 for none. */
static int told_at(long err, int n) {
    int told = 0, at = 0;
    g_said[0] = 0;
    for (int i = 1; i <= n; i++) {
        told = say_unreadable(err, i, told);
        if (told && !at) at = i;
    }
    return at;
}
static int times(const char *what) { int n = 0; for (const char *p = g_said; (p = strstr(p, what)); p++) n++; return n; }

int main(void) {
    check(look(-2) == OWNER_THERE, "a mark that is not there says that there is an owner");
    check(look(7) == OWNER_MISSING && g_closed == 7, "a mark that opens says that there is none");
    for (long e = 1; e < 200; e++)
        if (e != 2) check(look(-e) == OWNER_UNREADABLE, "another error says neither");
    check(told_at(-5, 1) == 1 && times("Switch the machine off") == 1, "a file server that is shut is said at once");
    check(times("Error 5\n") == 1, "with the number");
    check(told_at(-12, 4) == 0 && times("Switch") == 0, "want of memory tells nobody to cut the power");
    check(times("Error 12\n") == 1 && times("\njoey: ") == 1, "it is said once");
    check(told_at(-12, 9) == 5 && times("Switch the machine off") == 1, "until it does not pass");
    check(told_at(-4095, 1) == 0 && times("Error 4095\n") == 1, "the largest number has room");
    check(told_at(-1, 1) == 0 && times("Error 1\n") == 1, "and the smallest");
    if (!g_bad) puts("PASS joey-owner");
    return g_bad;
}

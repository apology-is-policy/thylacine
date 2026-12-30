/* Which disks joey takes from the command line, and what each stratumd is born with: the functions of usr/joey/joey.c
 * over a made-up card server and a made-up spawn. Each case has everything that is to be said and done. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define T_WALK_OPEN_FROM_ROOT (-1L)
#define T_OREAD    0u
#define T_OWRITE   1u
#define T_ORDWR    2u
#define T_RIGHT_WRITE     (1u << 1)
#define T_CAP_HW_CREATE   (1UL << 0)
#define T_CAP_CSPRNG_READ (1UL << 2)
#define T_CAP_POWER       (1UL << 15)
#define T_CAP_TCB_DIAL    (1UL << 16)
#define T_SPAWN_PERM_MAY_POST_SERVICE 1u
#define T_SPAWN_PERM_SEAT_MANAGER 2u
#ifndef THYLA_BOOT_PROBES
#define THYLA_BOOT_PROBES 0
#endif
#define T_SPAWN_EXT_ACCOUNT 8u
struct t_stat { unsigned char qid_type; };
struct t_sys_spawn_args {
    unsigned long name_va, argv_data_va, fd_list_va;
    unsigned int name_len, argv_data_len, argc, fd_count, perm_flags, ext_flags;
    unsigned long cap_mask;
};
struct joey_service_record { struct t_sys_spawn_args a; struct { unsigned int account_h, account_flags; unsigned long incarnation; } acct; };

enum { HANDLES = 32 };
static const char *handle[HANDLES];     /* what each is, NULL for one that is closed */
static const char *line, *fails;        /* the command line, and the step that is refused */
static size_t line_at, line_len;        /* line_len: for a line with a NUL in it, 0 for any other */
static int wanted, bad, pipes;           /* pipes: how many were made: the Warden's second is the card's news */
static char said[1 << 13];
static long g_services_account = 5;
static unsigned long long g_services_incarnation = 77;

static void say(const char *f, ...) {
    va_list v; va_start(v, f);
    size_t n = strlen(said); vsnprintf(said + n, sizeof(said) - n, f, v); va_end(v);
}
static long give(const char *what) {
    if (fails && !strcmp(fails, what)) return -5;
    for (int i = 3; i < HANDLES; i++) if (!handle[i]) { handle[i] = what; return i; }
    return -24;
}
static long t_open(long at, const char *path, size_t len, unsigned mode) {
    if (at != T_WALK_OPEN_FROM_ROOT || strlen(path) != len) bad = 1;
    if (!strcmp(path, "/hw/chosen/bootargs")) { line_at = 0; return give("line"); }
    if (!strcmp(path, "/srv/card") && mode == T_ORDWR) return give("conn");
    if (!strcmp(path, "/dev/null")) return give(mode == T_OWRITE ? "null:write" : mode == T_ORDWR ? "null" : "null:?");
    return -2;
}
static long t_read(long h, void *buf, size_t n) {
    size_t left = (line_len ? line_len : strlen(line)) - line_at;
    if (strcmp(handle[h], "line")) return -9;
    if (n > 7 && !line_len) n = 7;
    if (n > left) n = left;
    memcpy(buf, line + line_at, n); line_at += n;
    return (long)n;
}
static int t_close(long h) {
    if (h < 3 || h >= HANDLES || !handle[h]) { say("closed what is not open\n"); return -9; }
    handle[h] = NULL;
    return 0;
}
static long t_attach_9p_srv(long h, const char *aname, size_t len, unsigned uname, unsigned long flags) {
    if (strcmp(handle[h], "conn") || *aname || len || uname) bad = 1;
    if (flags) say("a card that the kernel remembers\n");
    return give("root");
}
static long t_walk_open(long at, const char *name, size_t len, unsigned mode) {
    if (!handle[at] || strcmp(handle[at], "root") || len != 1) return -9;
    if (*name == '2') return give(mode == T_OREAD ? "card/2:read" : "card/2:write");
    if (*name == '3') return give(mode == T_OREAD ? "card/3:read" : mode == T_ORDWR ? "card/3:write" : "card/3:?");
    return -2;
}
static int t_stat_path(const char *path, size_t len, struct t_stat *st) {
    (void)st;
    if (strcmp(path, "/bin/system-disk.version") || strlen(path) != len) bad = 1;
    return wanted ? 0 : -2;
}
/* The system disk's server and its text are tools/test-joey-sysdisk.py's: here it says what was asked of them, and when. */
#define SYSDISK_TEXT 256u
static void t_putstr(const char *s) { say("%s", s); }
static int keys_asked;
static int disk_keys_check(void) {
    keys_asked++;
    if (!fails || strcmp(fails, "keys")) return 0;
    say("one key for both\n");
    return -1;
}
static long sysdisk_attach(long rd) {
    say("  serves what is behind %s\n", rd >= 0 && handle[rd] ? handle[rd] : "nothing");
    return give("system's root");
}
static long sysdisk_is_ours(long root, char its[SYSDISK_TEXT]) {
    say("  compared by its %s\n", root >= 0 && handle[root] ? handle[root] : "nothing");
    memcpy(its, "of this build", 13);
    return fails && !strcmp(fails, "compare") ? -1 : 13;
}
static int t_pipe(long *rd, long *wr) {
    int news = pipes++ == 1;
    long r = give(news ? "news" : "out"), w = r < 0 ? r : give(news ? "news-in" : "in");
    if (w < 0) { if (r >= 0) (void)t_close(r); return -24; }
    *rd = r; *wr = w;
    return 0;
}
static long t_dup(long h, unsigned long rights) {
    if (h < 0 || !handle[h] || strcmp(handle[h], "console")) return -9;
    return give(rights == T_RIGHT_WRITE ? "console:write" : "console:?");
}
static int pivoted;
static long t_spawn_full_argv(const struct t_sys_spawn_args *a) {
    const char *argv = (const char *)a->argv_data_va;
    const unsigned int *fd = (const unsigned int *)a->fd_list_va;
    unsigned int words = 0;
    const struct joey_service_record *rec = (const struct joey_service_record *)a;
    /* Behind the pivot joey stands in "/": what is in /bin has no other name than its path there, and before it none is asked for by path. */
    const int by_path = a->name_len > 5 && !memcmp((const char *)a->name_va, "/bin/", 5);
    if (by_path != pivoted) { say("spawn of a program that is not found\n"); return -2; }
    const int helper = a->name_len == 16 && !memcmp((const char *)a->name_va, "/bin/card-notice", 16);
    const int warden = a->name_len == 6 && !memcmp((const char *)a->name_va, "warden", 6);
    if (helper) {
        if (a->perm_flags || a->ext_flags || a->cap_mask) bad = 1;
    } else {
        if (!warden && (a->name_len != 8 || memcmp((const char *)a->name_va, "stratumd", 8))) bad = 1;
        if (a->perm_flags != (T_SPAWN_PERM_MAY_POST_SERVICE | (warden ? T_SPAWN_PERM_SEAT_MANAGER : 0u)) ||
            a->ext_flags != T_SPAWN_EXT_ACCOUNT || rec->acct.account_h != 5 || rec->acct.incarnation != 77) bad = 1;
        if (warden && a->cap_mask != (T_CAP_HW_CREATE | T_CAP_CSPRNG_READ | T_CAP_POWER | T_CAP_TCB_DIAL)) bad = 1;
    }
    say("spawn");
    for (unsigned int i = 0; i < a->argv_data_len; i += (unsigned)strlen(argv + i) + 1, words++) say(" %s", argv + i);
    if (argv[a->argv_data_len - 1] || words != a->argc) say(" (%u words, not %u)", words, a->argc);
    say("\n  has");
    for (unsigned int i = 0; i < a->fd_count; i++) say(" %s", fd[i] < HANDLES && handle[fd[i]] ? handle[fd[i]] : "nothing");
    say("%s%s\n", a->cap_mask & T_CAP_CSPRNG_READ ? ", random" : "", a->cap_mask & T_CAP_HW_CREATE ? ", hardware" : "");
    return fails && !strcmp(fails, "spawn") ? -12 : 40;
}
static int g_joey_daemon_overflow;
static void joey_daemon_record(long pid, const char *who) { say("  is %s\n", who); if (pid != 40) bad = 1; }
static void joey_put_line(const char *const *parts, size_t count) { for (size_t i = 0; i < count; i++) say("%s", parts[i]); }
static const char *itoa_dec(long v, char *b, size_t n) { snprintf(b, n, "%ld", v); return b; }
static const char sysdisk_version[] = "/bin/system-disk.version";

/* ACTUAL_DISKS */

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define VISIBLE_IF_KERNEL_TESTS
#define k_strlen strlen
/* ACTUAL_KERNEL */

/* joey and the kernel read the same word of the same line, and what one of them takes for "never" the other must too. */
static void same_number(const char *l, size_t len) {
    enum { LIMIT = 19 };   /* one that the digits below can make */
    u32 got = 0;
    line = l; line_len = len;
    long at = bootarg_after("n=", 2), joeys = at < 0 ? -1 : bootarg_number(at, LIMIT);
    long kernels = dtb_bootargs_scan_number((const u8 *)l, (u32)len, "n=", LIMIT, &got) ? (long)got : -1;
    line_len = 0;
    if (joeys == kernels) return;
    if (bad++ < 5) {
        fprintf(stderr, "FAIL joey and the kernel: %ld and %ld, %zu bytes:", joeys, kernels, len);
        for (size_t i = len > 40 ? len - 40 : 0; i < len; i++) fprintf(stderr, " %02x", (unsigned char)l[i]);
        fprintf(stderr, "\n");
    }
}
static void every_line(void) {
    static const char piece[][3] = { "n=", "0", "1", "9", " ", "\n", "\t", "\r", "\f", "x", "" };  /* the last is a NUL */
    enum { PIECES = sizeof(piece) / sizeof(piece[0]), MOST = 5 };
    size_t all = 1;
    for (int n = 1; n <= MOST; n++) {
        all *= PIECES;
        for (size_t k = 0; k < all; k++) {
            char l[2 * MOST]; size_t len = 0, left = k;
            for (int i = 0; i < n; i++, left /= PIECES) {
                const char *p = piece[left % PIECES]; size_t is = *p ? strlen(p) : 1;
                memcpy(l + len, p, is); len += is;
            }
            same_number(l, len);
        }
    }
    /* Where joey's read ends: a word before it, across it and behind it, alone and as the second one. */
    static char far[4200];
    for (size_t at = 4080; at < 4110; at++) for (int first = 0; first < 2; first++) for (size_t behind = 0; behind < 3; behind++) {
        memset(far, ' ', sizeof(far));
        if (first) memcpy(far, "n=7", 3);
        memcpy(far + at, "n=12", 4);
        same_number(far, at + 4 + behind);
    }
}

/* The start up to the pool's stratumd; what it holds at the end stands behind it. */
static void run(const char *name, int image, const char *words, const char *refused, const char *want) {
    struct disks_up up;
    memset(handle, 0, sizeof(handle)); said[0] = 0; line = words; wanted = image; fails = refused; pipes = 9; keys_asked = 0;
    int is = disks_start(&up);
    if (keys_asked > image || (is == 0 && keys_asked != image)) say("the two keys were compared %d times\n", keys_asked);
    if (is == 0) {
        if (up.pool_rd < 0 || (up.sys_root >= 0) != image || (image && (up.text_len != 13 || memcmp(up.text, "of this build", 13)))) say("handed on wrongly\n");
    }
    if (is == 0 || (refused && (!strcmp(refused, "spawn") || !strcmp(refused, "compare")))) {
        say("holds");
        for (int i = 0; i < HANDLES; i++) if (handle[i]) say(" %s", handle[i]);
        say("\n");
    }
    if (is != 0 && is != -1) bad = 1;
    if (strcmp(said, want)) { bad = 1; fprintf(stderr, "FAIL %s:\n%s---- meant:\n%s", name, said, want); }
}

/* The start of the Warden, and what joey has then; and the console's helper behind the boot. */
static void news(const char *name, int image, const char *words, const char *refused, long pid, const char *want) {
    memset(handle, 0, sizeof(handle)); said[0] = 0; line = words; wanted = image; fails = refused; pipes = 0; g_card_notice = -1; g_joey_daemon_overflow = refused && !strcmp(refused, "-full");
    long rd = -1, is = warden_start(&rd);
    if (is != pid) { bad = 1; fprintf(stderr, "FAIL %s: the Warden is %ld and not %ld\n", name, is, pid); }
    if (is > 0) {
        say("holds");
        for (int i = 0; i < HANDLES; i++) if (handle[i]) say(" %s", handle[i]);
        say("\n");
        if ((rd < 0 || strcmp(handle[rd], "out")) || (g_card_notice >= 0 && strcmp(handle[g_card_notice], "news"))) say("handed on wrongly\n");
        (void)t_close(rd);
        long console = give("console");
        if (refused && *refused == '-') fails = refused + 1;
        pivoted = 1;
        card_notice_start(console);
        pivoted = 0;
        if (g_card_notice != -1) say("the reader is still named\n");
        say("holds");
        for (int i = 0; i < HANDLES; i++) if (handle[i]) say(" %s", handle[i]);
        say("\n");
    }
    if (strcmp(said, want)) { bad = 1; fprintf(stderr, "FAIL %s:\n%s---- meant:\n%s", name, said, want); }
}

#define NO(what) "joey: the system's disk: " what " FAILED\n"
#define SYSTEM_TAIL " --listen /srv/system-fs --keyfile /bin/system-disk.key --read-only --fs-workers 4\n"
#define POOL_TAIL_BUT " --listen /srv/stratum-fs --keyfile /bin/system.key --ctl-listen /srv/stratum-ctl --corvus-socket /srv/corvus/ctl --system-uid 4294967294 --fs-workers 4 --commit-interval "
#define POOL_TAIL POOL_TAIL_BUT "5\n"
#define SYSTEM_IS "  is stratumd-system\n  serves what is behind out\n  compared by its system's root\n"
#define OTHER NO("on a card it is card/2 and the pool is card/3, and the command line says something else")

int main(void) {
    static const char virtio[] = "spawn stratumd /dev/virtio-blk/23" SYSTEM_TAIL "  has in in in, random, hardware\n" SYSTEM_IS
        "spawn stratumd /dev/virtio-blk/31" POOL_TAIL "  has in in in, random, hardware\n  is stratumd\nholds out system's root out\n";
    run("two slots", 1, "quiet thylacine.pool-disk=31 thylacine.system-disk=23\n", NULL, virtio);
    run("one disk, and no word for it", 0, "quiet", NULL,
        "spawn stratumd /dev/virtio-blk" POOL_TAIL "  has in in in, random, hardware\n  is stratumd\nholds out\n");
    run("one disk, with a slot", 0, "thylacine.pool-disk=7", NULL,
        "spawn stratumd /dev/virtio-blk/7" POOL_TAIL "  has in in in, random, hardware\n  is stratumd\nholds out\n");
    /* How often the pool is saved. */
    static const struct { const char *is, *gives; int said; } every[] = {
        { "30", "30", 0 }, { "1", "1", 0 }, { "86400", "86400", 0 }, { "0", "0", 1 }, { "86401", "5", 2 }, { "", "5", 2 }, { "5s", "5", 2 },
        { "-1", "5", 2 }, { "30 thylacine.commit-interval=30", "5", 2 },
    };
    for (size_t i = 0; i < sizeof(every) / sizeof(every[0]); i++) {
        char l[120], w[1024];
        snprintf(l, sizeof(l), "a thylacine.commit-interval=%s", every[i].is);
        snprintf(w, sizeof(w), "%sspawn stratumd /dev/virtio-blk" POOL_TAIL_BUT "%s\n  has in in in, random, hardware\n  is stratumd\nholds out\n",
                 every[i].said == 1 ? "joey: thylacine.commit-interval=0, so the pool is saved when somebody asks for it, and not by the clock\n" :
                 every[i].said == 2 ? "joey: thylacine.commit-interval= wants one number of seconds, up to 86400; the pool is saved after 5\n" : "", every[i].gives);
        run(l, 0, l, NULL, w);
    }
    run("no slot for the system's", 1, "thylacine.pool-disk=7", NULL,
        NO("this image has one, and the command line does not say its slot: thylacine.system-disk="));
    run("no slot for the pool", 1, "thylacine.system-disk=7", NULL,
        NO("beside it the pool needs a slot, and the command line does not say one: thylacine.pool-disk="));
    /* A word that names no place is not a missing one: without one the highest slot is served, for writing. */
    static const char *const nowhere[] = { "", "x", "3x", "-1", "1024", "sd/3", "Card/3", "/card/3", "card", "card3", "\"card/3\"" };
    for (size_t i = 0; i < sizeof(nowhere) / sizeof(nowhere[0]); i++) {
        char l[2][80];
        snprintf(l[0], sizeof(l[0]), "a thylacine.pool-disk=%s b", nowhere[i]); snprintf(l[1], sizeof(l[1]), "thylacine.pool-disk=3 thylacine.system-disk=%s", nowhere[i]);
        run(l[0], 0, l[0], NULL, NO("the command line puts a disk where none can be: thylacine.pool-disk="));
        run(l[1], 0, l[1], NULL, NO("the command line puts a disk where none can be: thylacine.system-disk="));
        run(l[1], 1, l[1], NULL, NO("the command line puts a disk where none can be: thylacine.system-disk="));
    }

    static const char card[] = "spawn stratumd card/2 --device-fd 3" SYSTEM_TAIL "  has in in in card/2:read, random\n" SYSTEM_IS
        "spawn stratumd card/3 --device-fd 3" POOL_TAIL "  has in in in card/3:write, random\n  is stratumd\nholds system's root out out\n";
    run("a card", 1, "a=b thylacine.system-disk=card/2 thylacine.pool-disk=card/3\n", NULL, card);
    run("a card, the words the other way round", 1, "thylacine.pool-disk=card/3 c thylacine.system-disk=card/2", NULL, card);
    run("a card for an image without the system's disk", 0, "thylacine.system-disk=card/2 thylacine.pool-disk=card/3", NULL,
        NO("this image has none, and on a card the pool is not used without it"));
    run("a pool alone on a card", 0, "thylacine.pool-disk=card/3", NULL,
        NO("this image has none, and on a card the pool is not used without it"));
    run("a pool on a card at no number", 0, "thylacine.pool-disk=card/x", NULL,
        NO("this image has none, and on a card the pool is not used without it"));
    /* What the Warden takes for a word, joey does: any blank ends one, and what only ends like one of the two is neither. */
    run("tabs between the words", 1, "a\tthylacine.system-disk=card/2\tthylacine.pool-disk=card/3\t", NULL, card);
    run("a line feed between them", 1, "thylacine.system-disk=card/2\nthylacine.pool-disk=card/3", NULL, card);
    run("a carriage return between them", 1, "thylacine.system-disk=card/2\rthylacine.pool-disk=card/3", NULL, card);
    run("a form feed between them", 1, "thylacine.system-disk=card/2\fthylacine.pool-disk=card/3", NULL, card);
    run("words that only end like them", 1,
        "xthylacine.system-disk=card/9 thylacine.system-disk=card/2 -thylacine.pool-disk=4 thylacine.pool-disk=card/3", NULL, card);
    run("two slots behind other words", 1, "xthylacine.pool-disk=30 thylacine.pool-disk=31\tthylacine.system-disk=23", NULL, virtio);
#define TWICE(word) NO("the command line says more than once where a disk is: " word)
    run("the system's disk twice", 1, "thylacine.system-disk=card/2 thylacine.pool-disk=card/3 thylacine.system-disk=card/2", NULL,
        TWICE("thylacine.system-disk="));
    run("the system's disk three times", 1, "thylacine.system-disk=1 thylacine.system-disk=1 thylacine.system-disk=1", NULL,
        TWICE("thylacine.system-disk="));
    run("a pool in a slot and on a card", 1, "thylacine.pool-disk=31 thylacine.system-disk=23 thylacine.pool-disk=card/3", NULL,
        TWICE("thylacine.pool-disk="));
    run("one disk, with two slots", 0, "thylacine.pool-disk=7 thylacine.pool-disk=8", NULL, TWICE("thylacine.pool-disk="));
    static const char *const other[] = {
        "thylacine.system-disk=card/2", "thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/3 thylacine.pool-disk=card/2",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/2", "thylacine.system-disk=card/3 thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2 thylacine.pool-disk=3", "thylacine.system-disk=2 thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/4", "thylacine.system-disk=card/1 thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/ thylacine.pool-disk=card/", "thylacine.system-disk=card/2x thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/3/", "thylacine.system-disk=card/20 thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/1027", "thylacine.system-disk=card/2 no-thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/-2 thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2\vthylacine.pool-disk=card/3 thylacine.pool-disk=card/3",
    };
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) run(other[i], 1, other[i], NULL, OTHER);

    static const char good[] = "thylacine.system-disk=card/2 thylacine.pool-disk=card/3";
    run("no card server", 1, good, "conn", NO("nothing answers at /srv/card"));
    run("one that takes nobody", 1, good, "root", NO("no root at /srv/card"));
    run("no system's file", 1, good, "card/2:read", NO("its file cannot be opened: card/2"));
    run("no pool's file", 1, good, "card/3:write", NO("beside it the pool's file cannot be opened: card/3"));
    /* What is left is the pool's file: joey ends then, and it with it. */
    run("a stratumd that does not start", 1, good, "spawn", "spawn stratumd card/2 --device-fd 3" SYSTEM_TAIL
        "  has in in in card/2:read, random\n" NO("its server does not start") "holds card/3:write\n");
    /* The pool has no server then, and was not written to. */
    run("a system disk of another build", 1, "thylacine.pool-disk=31 thylacine.system-disk=23", "compare",
        "spawn stratumd /dev/virtio-blk/23" SYSTEM_TAIL "  has in in in, random, hardware\n" SYSTEM_IS "holds out system's root\n");
    /* Then neither disk gets a server. */
    run("one key for both disks", 1, "thylacine.pool-disk=31 thylacine.system-disk=23", "keys", "one key for both\n");
    run("a system disk that nobody serves", 1, "thylacine.pool-disk=31 thylacine.system-disk=23", "system's root",
        "spawn stratumd /dev/virtio-blk/23" SYSTEM_TAIL "  has in in in, random, hardware\n  is stratumd-system\n  serves what is behind out\n");
    run("one disk, and its stratumd does not start", 0, "thylacine.pool-disk=7", "spawn", "spawn stratumd /dev/virtio-blk/7" POOL_TAIL
        "  has in in in, random, hardware\njoey: stratumd-boot t_spawn_full_argv FAILED\nholds\n");
    run("no pipe", 1, "thylacine.pool-disk=31 thylacine.system-disk=23", "in", NO("its server does not start"));

    /* Who is told when the card goes, and how. */
#if THYLA_BOOT_PROBES
#define FIXTURES " --with-fixtures"
#else
#define FIXTURES ""
#endif
#define WARDEN(word, has) "spawn warden" FIXTURES word "\n  has null in null" has ", random, hardware\n"
    static const char quiet[] = WARDEN("", "") "holds out\nholds console\n";
#define ARMED WARDEN(" card-notice=3,4", " news news-in") "holds out news\n"
#define HELPER "spawn card-notice\n  has news console:write null:write\n"
#define UNTOLD "joey: card-notice did not start: the console will not say it when the card's disks go\nholds console\n"
    news("news of a card", 1, good, NULL, 40, ARMED HELPER "  is card-notice\nholds console\n");
    news("news of a card, the words the other way round", 1, "thylacine.pool-disk=card/3 c thylacine.system-disk=card/2", NULL, 40, ARMED HELPER "  is card-notice\nholds console\n");
    news("no news of a card without the image", 0, good, NULL, 40, quiet);
    static const char *const elsewhere[] = {
        "", "quiet", "thylacine.pool-disk=31 thylacine.system-disk=23", "thylacine.system-disk=card/2", "thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/3 thylacine.pool-disk=card/2", "thylacine.system-disk=2 thylacine.pool-disk=3",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/3 thylacine.pool-disk=card/3", "thylacine.system-disk=card/2 thylacine.pool-disk=card/4",
    };
    for (size_t i = 0; i < sizeof(elsewhere) / sizeof(elsewhere[0]); i++) news(elsewhere[i], 1, elsewhere[i], NULL, 40, quiet);
    news("no pipe for the Warden", 1, good, "in", -2, "joey: warden readiness pipe FAILED\n");
    news("no pipe for the news", 1, good, "news-in", -2, "joey: the pipe that tells of the card's end FAILED\n");
    news("a Warden that does not start", 1, good, "spawn", -12, WARDEN(" card-notice=3,4", " news news-in"));
    news("a table with no place for the helper", 1, good, "-full", 40, ARMED HELPER "  is card-notice\njoey: the daemon registry is full with card-notice: bump JOEY_DAEMON_MAX\nholds console\n");
    news("a helper that does not start", 1, good, "-spawn", 40, ARMED HELPER UNTOLD);
    news("a helper without a console", 1, good, "-console:write", 40, ARMED UNTOLD);
    news("a helper without its third", 1, good, "-null:write", 40, ARMED UNTOLD);

    /* A lever is a word of its own, once or more often. */
    static const struct { const char *line; int is; } lever[] = {
        { "a thylacine.lever b", 1 }, { "thylacine.lever\n", 1 }, { "thylacine.lever thylacine.lever", 1 }, { "thylacine.leverX\tthylacine.lever", 1 },
        { "thylacine.leverX", 0 }, { "thylacine.leverX thylacine.leverY", 0 }, { "thylacine.lever=1", 0 }, { "xthylacine.lever", 0 }, { "thylacine.leve", 0 }, { "", 0 },
    };
    fails = NULL;
    for (size_t i = 0; i < sizeof(lever) / sizeof(lever[0]); i++) {
        line = lever[i].line;
        if (bootarg_has("thylacine.lever", 15) != lever[i].is) { bad = 1; fprintf(stderr, "FAIL a lever: %s\n", line); }
    }

    static char much[300]; struct disk d = { 1, -1 }; long rd;
    said[0] = 0; fails = NULL;
    if (sd_start(&d, "x", much, 257, 1, &rd) != -1 || said[0]) { bad = 1; fprintf(stderr, "FAIL more arguments than there is room for\n"); }
    every_line();
    if (!bad) printf("joey-disks: every case holds\n");
    return bad != 0;
}

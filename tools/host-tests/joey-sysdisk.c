/* What joey makes of the pool's and the system's trees before it mounts anything (docs/SYSTEM-DISK-DESIGN.md 5): the
 * functions of usr/joey/joey.c over two trees in memory. Each case has the mounts and the lines that are to come. A new
 * pool is filled (7.2), and its filling is cut and refused at every step that changes something. */
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T_WALK_OPEN_FROM_ROOT (-1L)
#define T_OREAD    0u
#define T_OWRITE   1u
#define T_OTRUNC   0x10u
#define T_OPATH    0x80u
#define T_ONOFOLLOW 0x20u
#define T_MREPL    1
#define T_MAFTER   4
#define T_MCREATE  8
#define T_WALK_CREATE_DMDIR 0x80000000u
struct t_stat { unsigned char qid_type; };

/* A tree is a list of paths: "lib/" a directory, "lib/a" a file, "lib/l@" a link, "lib/x/!" a directory that cannot be
 * listed, "lib/x/?" one whose list breaks off there, "lib/x/#" one that cannot be opened, "lib/x/%" one that no name is looked for in, "+" a tree that takes no directory. The root's text is
 * "thylacine-version=<text>". */
enum { MAXPATH = 512, ENTRIES = 400, HANDLES = 256 };
struct tree { char at[ENTRIES][MAXPATH]; int n; int full; };
static struct tree sys, pool, initrd;
static struct { struct tree *t; char path[MAXPATH]; int used, next, file, off, held; } handle[HANDLES];
static char said[1 << 16];
static int bad;
/* The steps that change the pool or save it, counted from 1: the power goes before the step `cut_at`, and the step `refuse_at`
 * is refused. `saved`: the pool was whole when it was saved. */
static int step, cut_at, refuse_at, saved;
static jmp_buf power;
static int refused(void) { if (++step == cut_at) longjmp(power, 1); return step == refuse_at; }

static void say(const char *f, ...) {
    va_list v; va_start(v, f);
    size_t n = strlen(said); vsnprintf(said + n, sizeof(said) - n, f, v); va_end(v);
}
static int find(struct tree *t, const char *path, char *kind) {
    size_t n = strlen(path);
    if (n == 0) { *kind = '/'; return -2; }
    for (int i = 0; i < t->n; i++) {
        const char *e = t->at[i];
        if (strncmp(e, path, n)) continue;
        if (e[n] == '/' || e[n] == '@') { *kind = e[n]; return i; }
        if (e[n] == 0 || e[n] == '=') { *kind = 'f'; return i; }
    }
    return -1;
}
static int marked(struct tree *t, const char *path, char mark) {
    char want[MAXPATH + 3]; snprintf(want, sizeof(want), "%s/%c", path, mark);
    for (int i = 0; i < t->n; i++) if (!strcmp(t->at[i], *path ? want : want + 1)) return 1;
    return 0;
}
static long give(struct tree *t, const char *path, int file) {
    for (int i = 1; i < HANDLES; i++) if (!handle[i].used) {
        memset(&handle[i], 0, sizeof(handle[i]));
        handle[i].t = t; handle[i].used = 1; handle[i].file = file;
        snprintf(handle[i].path, sizeof(handle[i].path), "%s", path);
        return i;
    }
    printf("no handle is left\n"); exit(2);
}
static struct tree *bin_t; static char bin_at[MAXPATH]; static int no_bin;    /* what is behind the programs of /bin */
static long t_open(long at, const char *name, size_t len, unsigned flags) {
    char path[MAXPATH], kind;
#define IS(what) (len == sizeof(what) - 1 && !memcmp(name, what, len))
    if (at == T_WALK_OPEN_FROM_ROOT && IS("/bin/sh")) {
        snprintf(path, sizeof(path), "%.*s/sh", MAXPATH - 4, bin_at);
        return flags != (T_OPATH | T_ONOFOLLOW) || !bin_t || find(bin_t, path, &kind) == -1 ? -2 : give(bin_t, path, 0);
    }
    if (at == T_WALK_OPEN_FROM_ROOT && IS("/lib/shcompat") && find(&pool, "lib/shcompat", &kind) == -1) return -2;
    if (at == T_WALK_OPEN_FROM_ROOT && len > 5 && !memcmp(name, "/bin/", 5)) {
        static const char *const of[][2] = { { "/bin/system-disk.version", "version" }, { "/bin/system-disk.key", "its-key" }, { "/bin/system.key", "pools-key" } };
        for (size_t i = 0; i < sizeof(of) / sizeof(of[0]); i++) if (strlen(of[i][0]) == len && !memcmp(name, of[i][0], len)) {
            int file = find(&initrd, of[i][1], &kind);
            return file < 0 ? -2 : give(&initrd, of[i][1], file);
        }
        fprintf(stderr, "%.*s is not asked for here\n", (int)len, name); bad = 1; return -2;
    }
    if (at == T_WALK_OPEN_FROM_ROOT) {   /* behind the pivot: the pool's own is the first there */
        snprintf(path, sizeof(path), "%.*s", (int)len - 1, name + 1);
        if (flags != T_OPATH || find(&pool, path, &kind) == -1 || kind != '/') { fprintf(stderr, "%s: no directory of the pool's\n", path); bad = 1; return -2; }
        return give(&pool, path, -1);
    }
    if (len == 1 && name[0] == '.') return marked(handle[at].t, handle[at].path, '!') ? -13 : give(handle[at].t, handle[at].path, -1);
    for (size_t i = 0, part = 0; i < len; i++) if ((part = name[i] == '/' ? 0 : part + 1) > 255) return -22;
    snprintf(path, sizeof(path), "%s%s%.*s", handle[at].path, *handle[at].path ? "/" : "", (int)len, name);
    if (marked(handle[at].t, handle[at].path, '%')) return -13;
    int i = find(handle[at].t, path, &kind);
    if (i == -1) return -2;
    if (marked(handle[at].t, path, '#')) return -5;
    if (flags & T_OTRUNC) { if (refused()) return -5; handle[at].t->at[i][strlen(path)] = 0; }
    /* A link leads to a directory. Not followed it is what the handle is of, and that is no directory. */
    return give(handle[at].t, path, kind == '/' || (kind == '@' && !(flags & T_ONOFOLLOW)) ? -1 : i);
}
static int t_close(long h) {
    if (h < 1 || !handle[h].used) { fprintf(stderr, "a handle is closed twice\n"); bad = 1; return -1; }
    handle[h].used = 0;
    return handle[h].held && refused() ? -5 : 0;   /* what was written may be told of only now */
}
static int t_fstat(long h, struct t_stat *st) { st->qid_type = handle[h].file < 0 ? 0x80 : 0; return 0; }
static long t_read(long h, void *buf, size_t cap) {
    const char *text = strchr(handle[h].t->at[handle[h].file], '='); text = text ? text + 1 : "";
    size_t n = strlen(text) - (size_t)handle[h].off; if (n > cap) n = cap; if (n > 100) n = 100;
    memcpy(buf, text + handle[h].off, n); handle[h].off += (int)n; return (long)n;
}
static long t_readdir(long h, void *buf, size_t cap) {
    unsigned char *o = buf; size_t n = 0, base = strlen(handle[h].path);
    static const char *const dots[] = { ".", ".." };
    for (;; handle[h].next++) {
        int i = handle[h].next - 2, dir = 1; const char *e;
        if (i < 0) e = dots[handle[h].next];
        else {
            if (i >= handle[h].t->n) break;
            e = handle[h].t->at[i];
            if (base) { if (strncmp(e, handle[h].path, base) || e[base] != '/') continue; e += base + 1; }
            size_t l = strcspn(e, "/@=");
            if (!l || strchr("!?#%+", *e) || (e[l] == '/' && e[l + 1])) { if (*e == '?') return n ? (long)n : -5; continue; }
            if (strchr(e, '/') && e[l] != '/') continue;
            dir = e[l] == '/';
        }
        size_t l = i < 0 ? strlen(e) : strcspn(e, "/@=");
        if (n + 24 + l > cap) return (long)n;
        memset(o + n, 0, 24); o[n] = dir ? 0x80 : 0; o[n + 22] = l & 255; o[n + 23] = (unsigned char)(l >> 8);
        memcpy(o + n + 24, e, l); n += 24 + l;
    }
    return (long)n;
}
static long t_walk_create(long at, const char *name, size_t len, unsigned flags, unsigned mode) {
    char path[MAXPATH], kind; int dir = mode == (T_WALK_CREATE_DMDIR | 0755u);
    if ((!dir && (mode != 0644u || flags != T_OWRITE)) || handle[at].t != &pool) { fprintf(stderr, "made with %x in the wrong tree\n", mode); bad = 1; }
    snprintf(path, sizeof(path), "%s%s%.*s", handle[at].path, *handle[at].path ? "/" : "", (int)len, name);
    if (find(&pool, path, &kind) != -1) return -17;
    if (pool.full) return -28;
    if (refused()) return -5;
    snprintf(pool.at[pool.n++], MAXPATH, dir ? "%s/" : "%s", path);
    return give(&pool, path, dir ? -1 : pool.n - 1);
}
static long t_write(long h, const void *buf, size_t n) {
    char *e = pool.at[handle[h].file]; size_t at = strlen(e);
    if (handle[h].t != &pool) { fprintf(stderr, "written to the wrong tree\n"); bad = 1; return -5; }
    if (refused()) return -5;
    if (!strchr(e, '=')) e[at++] = '=';
    if (n > 10) n = 10;
    memcpy(e + at, buf, n); e[at + n] = 0; handle[h].held = 1;
    return (long)n;
}
static int t_unlink(long at, const char *name, size_t len, unsigned long flags) {
    char path[MAXPATH], kind; int i;
    snprintf(path, sizeof(path), "%.*s", (int)len, name);
    if (handle[at].t != &pool || flags != 0 || (i = find(&pool, path, &kind)) < 0 || kind != 'f') return -2;
    if (refused()) return -5;
    pool.at[i][0] = 0;
    return 0;
}
static int t_fsync(long h, unsigned long data) {
    char kind; (void)data;
    if (refused()) return -5;
    saved = handle[h].t == &pool && find(&pool, "var/lib/corvus", &kind) >= 0 && find(&pool, "being-made", &kind) == -1;
    return 0;
}
/* "behind": the pool's own takes the creates, and the system's is behind it. "bare": behind nothing. */
static int mounts, no_mount;
static long t_mount(const char *path, size_t len, long src, int flags) {
    static char mine[MAXPATH]; int own = flags == (T_MREPL | T_MCREATE);
    if (len == 4 && !strcmp(path, "/bin")) {
        if (flags != T_MAFTER) { fprintf(stderr, "/bin: not behind its programs\n"); bad = 1; }
        if (no_bin) return -12;
        bin_t = handle[src].t; snprintf(bin_at, sizeof(bin_at), "%s", handle[src].path);
        return 0;
    }
    if (strlen(path) != len || strcmp(path + 1, handle[src].path) || handle[src].t != (own ? &pool : &sys)) { fprintf(stderr, "%s: not from its place\n", path); bad = 1; }
    if (++mounts == no_mount) return -12;
    if (!own) say("%s %s\n", flags == T_MREPL ? "whole" : flags != T_MAFTER ? "?" : strcmp(mine, path) ? "bare" : "behind", path);
    snprintf(mine, sizeof(mine), "%s", own ? path : "");
    return 0;
}
static void joey_put_line(const char *const *parts, size_t count) { for (size_t i = 0; i < count; i++) say("%s", parts[i]); }
static const char *itoa_dec(long v, char *b, size_t n) { snprintf(b, n, "%ld", v); return b; }

/* ACTUAL_SYSDISK */

static void fill(struct tree *t, const char *list) {
    memset(t, 0, sizeof(*t));
    for (const char *p = list; *p;) {
        size_t n = strcspn(p, " "); if (n == 1 && *p == '+') t->full = 1;
        else if (n) { memcpy(t->at[t->n], p, n); t->at[t->n++][n] = 0; }
        p += n; while (*p == ' ') p++;
    }
}
#define SYS "thylacine-version=one lib/ lib/halcyon/ lib/halcyon/profile lib/halcyon/themes/ lib/halcyon/themes/a lib/ndb/ lib/ndb/local manual/ manual/1 etc/ etc/ssl/ etc/ssl/ca goroot/ goroot/bin/ goroot/bin/go "
#define POOL "thylacine-version=mine lib/ lib/aurora/ lib/aurora/config etc/ var/ var/lib/ "
#define SEEN "joey: the system's disk is in the tree: "
static int look(long a, long b) {   /* as the start does it: nothing is asked of the pool beside another build's disk */
    char text[SYSDISK_TEXT]; long n = sysdisk_is_ours(a, text);
    return n < 0 ? -1 : sysdisk_look(a, b, text, n);
}
static void started(const char *name, int want_rc, const char *want) {
    memset(&g_sysdisk, 0, sizeof(g_sysdisk)); said[0] = 0; step = saved = mounts = 0;
    fill(&initrd, "version=one"); memset(handle, 0, sizeof(handle));
    long a = give(&sys, "", -1), b = give(&pool, "", -1);
    int rc = look(a, b); if (rc == 0) rc = sysdisk_bind(a);
    int open = 0; for (int i = 1; i < HANDLES; i++) open += handle[i].used;
    if (rc != want_rc || strcmp(said, want) || open != 2) {
        bad = 1; fprintf(stderr, "FAIL %s: %d, %d handles, and not what was meant:\n%s---- meant:\n%s", name, rc, open, said, want);
    }
}
static void run(const char *name, const char *s, const char *p, int want_rc, const char *want) {
    fill(&sys, s); fill(&pool, p); started(name, want_rc, want);
}
/* The two keys, as the ramfs has them. */
static void keys(const char *name, const char *has, int want_rc, const char *want) {
    fill(&initrd, has); memset(handle, 0, sizeof(handle)); said[0] = 0;
    int rc = disk_keys_check(), left = 0;
    for (int i = 1; i < HANDLES; i++) left += handle[i].used;
    for (size_t i = 0; i < sizeof(g_disk_key); i++) left += ((const char *)g_disk_key)[i] != 0;
    if (rc != want_rc || strcmp(said, want) || left) { bad = 1; fprintf(stderr, "FAIL %s: %d, %d handles or bytes of a key are left, and it says\n%s---- meant:\n%s", name, rc, left, said, want); }
}
/* The shell behind /bin, once the two trees are joined; `s` is NULL for an image whose system is in the pool. */
static void shim(const char *name, const char *s, const char *p, const char *want) {
    fill(&sys, s ? s : ""); fill(&pool, p); fill(&initrd, "version=one");
    memset(&g_sysdisk, 0, sizeof(g_sysdisk)); memset(handle, 0, sizeof(handle)); step = mounts = 0; bin_t = NULL;
    long a = give(&sys, "", -1), b = give(&pool, "", -1);
    if (s && (look(a, b) || sysdisk_bind(a))) { bad = 1; fprintf(stderr, "FAIL %s: the trees are not joined\n", name); }
    said[0] = 0; bin_shim(s ? a : -1);
    int open = 0; for (int i = 1; i < HANDLES; i++) open += handle[i].used;
    if (strcmp(said, want) || open != 2) { bad = 1; fprintf(stderr, "FAIL %s: %d handles: %s", name, open, said); }
}
static int by_name(const void *a, const void *b) { return strcmp(a, b); }
static void holds(const char *name, const char *want) {   /* what the pool has, by name */
    static struct tree t; static char has[1 << 12]; size_t at = 0;
    t = pool; qsort(t.at, (size_t)t.n, sizeof(t.at[0]), by_name); has[0] = 0;
    for (int i = 0; i < t.n; i++) if (t.at[i][0]) at += (size_t)snprintf(has + at, sizeof(has) - at, "%s\n", t.at[i]);
    if (strcmp(has, want)) { bad = 1; fprintf(stderr, "FAIL %s: the pool has\n%s---- meant:\n%s", name, has, want); }
}
static char *many(const char *f, int n, const char *front) {
    static char out[2][1 << 15]; static int which; char *o = out[which ^= 1]; size_t at = (size_t)snprintf(o, 1 << 15, "%s", front);
    for (int i = 0; i < n; i++) at += (size_t)snprintf(o + at, (1 << 15) - at, f, i, i);
    return o;
}

int main(void) {
#define B(path) "behind " path "\n"
#define HALCYON B("/lib/halcyon") B("/lib/halcyon/themes")
#define ETC B("/etc") B("/etc/ssl")
#define GO "whole /goroot\n"
#define TREE(whole, behind) SEEN whole " directories whole, " behind " behind the pool's own OK\n"
#define MOUNTED B("/lib") HALCYON B("/lib/ndb") B("/manual") ETC GO TREE("1", "7")
    run("a fresh pool", SYS, POOL, 0, MOUNTED);
    /* Each mount refused: the start ends there, and says where. */
    int all = mounts;
    if (all != 15) { bad = 1; fprintf(stderr, "FAIL a fresh pool: %d mounts\n", all); }
    for (int i = 1; i <= all; i++) {
        static const char *const at[] = { "/lib", "/lib/halcyon", "/lib/halcyon/themes", "/lib/ndb", "/manual", "/etc", "/etc/ssl", "/goroot" };
        static char want[1 << 10], name[64]; size_t n = 0; snprintf(name, sizeof(name), "mount %d is refused", i);
        for (int k = 0; k < (i - 1) / 2; k++) n += (size_t)snprintf(want + n, sizeof(want) - n, "behind %s\n", at[k]);
        snprintf(want + n, sizeof(want) - n, "joey: the system's disk: no mount at %s FAILED\n", at[(i - 1) / 2]);
        no_mount = i; run(name, SYS, POOL, -1, want); no_mount = 0;
    }
#define SHELL "lib/shcompat/ lib/shcompat/sh@ "
#define SHIM "joey: UM-6 /bin/sh shim "
    shim("a shell of the system's", SYS SHELL, POOL, SHIM "mount OK (union /bin: devramfs + shcompat)\n");
    shim("a shell in the pool", NULL, POOL SHELL, SHIM "mount OK (union /bin: devramfs + shcompat)\n");
    shim("no shell on two disks", SYS, POOL, SHIM "SKIPPED (no /lib/shcompat)\n");
    shim("no shell on one", NULL, POOL, SHIM "SKIPPED (no /lib/shcompat)\n");
    shim("a shim without a shell", SYS "lib/shcompat/ ", POOL, SHIM "FAILED: no sh in it\n");
    no_bin = 1; shim("no mount at /bin", SYS SHELL, POOL, SHIM "t_mount(/bin MAFTER) FAILED\n"); no_bin = 0;
#define READY(was) "joey: the pool was " was " and has now what a first start needs OK\n"
/* The text of the disk that made it, and the line of a pool (pool_says). */
#define SAYS "oneThis is the pool of that build.\n\n"
#define MADE "etc/\netc/ssl/\ngoroot/\nlib/\nlib/aurora/\nlib/halcyon/\nlib/halcyon/themes/\nlib/ndb/\nmanual/\nthylacine-version=" SAYS "tmp/\nvar/\nvar/lib/\nvar/lib/corvus/\n"
#define NOBODYS MADE "var/lib/corvus/unfounded=This system has no owner yet.\n\n"
    run("a new pool", SYS, "", 0, READY("empty") MOUNTED);
    holds("a new pool", NOBODYS);
    if (!saved) { bad = 1; fprintf(stderr, "FAIL a new pool: it was not saved when it was whole\n"); }
    /* What the first start does to it before the first mount: the last seven steps make the places for what is mounted. */
    int steps = step - 7;
    if (steps < 12) { bad = 1; fprintf(stderr, "FAIL a new pool: %d steps are too few\n", steps); }
    started("the second start", 0, MOUNTED);
    holds("the second start", NOBODYS);
    for (volatile int i = 1; i <= steps + 7; i++) {
        static char name[64]; char kind; snprintf(name, sizeof(name), "a cut before step %d", i);
        fill(&sys, SYS); fill(&pool, "");
        cut_at = i;
        if (!setjmp(power)) { started(name, 0, ""); bad = 1; fprintf(stderr, "FAIL %s: there was none\n", name); }
        cut_at = 0;
        int left = 0; for (int k = 0; k < pool.n; k++) left += pool.at[k][0] != 0;
        int marked_new = find(&pool, "being-made", &kind) != -1;
        started(name, 0, marked_new ? READY("not finished") MOUNTED : left ? MOUNTED : READY("empty") MOUNTED);
        holds(name, NOBODYS);
        if (i > steps) continue;
        /* The same step refused: the start ends there and says so, and the next one does it all. */
        snprintf(name, sizeof(name), "step %d is refused", i);
        fill(&pool, ""); refuse_at = i;
        memset(&g_sysdisk, 0, sizeof(g_sysdisk)); said[0] = 0; step = 0; memset(handle, 0, sizeof(handle));
        long a = give(&sys, "", -1), b = give(&pool, "", -1);
        int rc = look(a, b), open = 0; refuse_at = 0;
        for (int k = 1; k < HANDLES; k++) open += handle[k].used;
        const char *end = strchr(said, '\n');
        if (rc != -1 || open != 2 || strncmp(said, "joey: the new pool: ", 20) || !end || end[1] || end - said < 7 || strncmp(end - 7, " FAILED", 7)) {
            bad = 1; fprintf(stderr, "FAIL %s: %d, %d handles, and it says\n%s", name, rc, open, said);
        }
        marked_new = find(&pool, "being-made", &kind) != -1;
        started(name, 0, marked_new ? READY("not finished") MOUNTED : i == 1 ? READY("empty") MOUNTED : MOUNTED);
        holds(name, NOBODYS);
    }
    run("the mark in a pool with an owner", SYS, "being-made thylacine-version=an-older-one-with-a-longer-text-than-the-new-one-and-its-line var/ var/lib/ var/lib/corvus/ var/lib/corvus/founded", 0, READY("not finished") MOUNTED);
    holds("the mark in a pool with an owner", MADE "var/lib/corvus/founded\n");
#define NEW_ENDS(what) "joey: the new pool: " what " FAILED\n"
    run("an owner beside the word for none", SYS, "being-made var/ var/lib/ var/lib/corvus/ var/lib/corvus/unfounded=before var/lib/corvus/system-wrap", 0, READY("not finished") MOUNTED);
    holds("an owner beside the word for none", MADE "var/lib/corvus/system-wrap\nvar/lib/corvus/unfounded=before\n");
    run("a name that begins like it", SYS, "being-made var/ var/lib/ var/lib/corvus/ var/lib/corvus/unfounded.old", 0, READY("not finished") MOUNTED);
    holds("a name that begins like it", MADE "var/lib/corvus/unfounded.old\n");
    run("the mark, and an owner that nobody can see", SYS, "being-made var/ var/lib/ var/lib/corvus/ var/lib/corvus/! var/lib/corvus/founded", -1, NEW_ENDS("nobody can say whether the system has an owner"));
    run("a list of corvus's that breaks off", SYS, "being-made var/ var/lib/ var/lib/corvus/ var/lib/corvus/? var/lib/corvus/founded", -1, NEW_ENDS("nobody can say whether the system has an owner"));
    run("the mark, and a file in a directory's place", SYS, "being-made tmp", -1, NEW_ENDS("it takes no directory tmp"));
    run("a new pool that takes nothing", SYS, "+", -1, NEW_ENDS("it takes no file being-made"));
#define UNREAD "joey: the pool cannot be read, so nobody can say whether it is new\n"
    run("a pool whose top cannot be listed", SYS, "!", 0, UNREAD MOUNTED);
    run("a pool whose top breaks off", SYS, "?", 0, UNREAD MOUNTED);
    run("one file is no new pool", SYS, "mine", 0, MOUNTED);
    run("a new pool and another build's disk", "thylacine-version=two lib/", "", -1, "joey: the system's disk: it is of another build than this kernel's files FAILED\n");
    run("a file of the owner's", SYS, POOL "lib/halcyon/ lib/halcyon/profile", 0, MOUNTED);
    run("one that the system does not have", SYS, POOL "lib/mine/ lib/mine/a manual/ manual/2 manual/mine/", 0, MOUNTED);
    /* Below /manual and /deck only what the pool has too is a union, and nothing is made there. */
    run("below the manual", SYS "manual/pictures/ manual/pictures/a deck/ deck/more/ deck/more/1", POOL "deck/ deck/more/", 0,
        B("/lib") HALCYON B("/lib/ndb") B("/manual") ETC GO B("/deck") B("/deck/more") TREE("1", "9"));
    holds("below the manual", "deck/\ndeck/more/\netc/\netc/ssl/\ngoroot/\nlib/\nlib/aurora/\nlib/aurora/config\nlib/halcyon/\nlib/halcyon/themes/\nlib/ndb/\nmanual/\nthylacine-version=mine\nvar/\nvar/lib/\n");
#define BUT_GO B("/lib") HALCYON B("/lib/ndb") B("/manual") ETC
    run("the deck", SYS "deck/ deck/1", POOL, 0, BUT_GO GO B("/deck") TREE("1", "8"));
    run("an empty toolchain", SYS, POOL "goroot/", 0, MOUNTED);
    run("a toolchain of the owner's", SYS, POOL "goroot/ goroot/bin/ goroot/mine", 0, BUT_GO B("/goroot") B("/goroot/bin") TREE("0", "9"));
#define HIDDEN(what) "joey: the system's disk: " what ", so the system's is not seen there\n"
#define BELOW(what) "joey: the system's disk: " what ", so a directory in it hides the system's of that name\n"
#define ALONE(what) "joey: the system's disk: " what ", so no file can go in front of the system's there\n"
    run("a file in a directory's place", SYS, POOL "lib/halcyon", 0,
        HIDDEN("the pool has something else at /lib/halcyon") B("/lib") B("/lib/ndb") B("/manual") ETC GO TREE("1", "5"));
    run("a link in a directory's place", SYS, POOL "lib/halcyon@ manual@", 0, HIDDEN("the pool has something else at /lib/halcyon")
        HIDDEN("the pool has something else at /manual") B("/lib") B("/lib/ndb") ETC GO TREE("1", "4"));
#define N64 "nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn"
    run("a long name of the owner's own", SYS, POOL "lib/" N64 N64 N64 "/", 0, MOUNTED);
#define LONG_ONES "lib/" N64 "/ lib/" N64 "/" N64 "/ lib/" N64 "/" N64 "/" N64 "/ "
#define TO_THERE B("/lib") HALCYON B("/lib/ndb") B("/lib/" N64) B("/lib/" N64 "/" N64) B("/manual") ETC GO TREE("1", "9")
    run("a long path that both have", SYS LONG_ONES, POOL LONG_ONES, 0, HIDDEN("a path is too long, in /lib/" N64 "/" N64) TO_THERE);
    run("a long path that the pool has not", SYS LONG_ONES, POOL, 0, ALONE("a path is too long, in /lib/" N64 "/" N64) TO_THERE);
#define N150 N64 N64 "nnnnnnnnnnnnnnnnnnnnnn"
    run("the longest path that there is room for", SYS "lib/" N150 "nnnn/", POOL "lib/" N150 "nnnn/", 0,
        B("/lib") HALCYON B("/lib/ndb") B("/lib/" N150 "nnnn") B("/manual") ETC GO TREE("1", "8"));
    run("one byte more", SYS "lib/" N150 "nnnnn/", POOL "lib/" N150 "nnnnn/", 0, HIDDEN("a path is too long, in /lib") MOUNTED);
    /* By the system's names it does not matter that the pool's says nothing of its own. */
    run("a list that nobody needs", SYS, POOL "lib/halcyon/ lib/halcyon/! lib/ndb/ lib/ndb/?", 0, MOUNTED);
    run("one that cannot be listed", SYS, POOL "manual/ manual/!", 0, BELOW("the pool's own cannot be listed: /manual") MOUNTED);
    run("one that breaks off", SYS, POOL "manual/ manual/a manual/?", 0, BELOW("the pool's own cannot be listed: /manual") MOUNTED);
    static const char *const unlisted[] = { "goroot/ goroot/!", "goroot/ goroot/? goroot/a", "goroot/ goroot/a goroot/?" };
    for (int i = 0; i < 3; i++) {
        static char p[256]; snprintf(p, sizeof(p), "%s%s", POOL, unlisted[i]);
        run("a toolchain that cannot be listed", SYS, p, 0, BELOW("the pool's own cannot be listed: /goroot") BUT_GO B("/goroot") TREE("0", "8"));
    }
    run("one that cannot be looked at", SYS, POOL "lib/ndb/ lib/ndb/#", 0,
        HIDDEN("the pool's own cannot be read: /lib/ndb") B("/lib") HALCYON B("/manual") ETC GO TREE("1", "6"));
    run("one that no name is looked for in", SYS "lib/halcyon/more/ lib/halcyon/more/a ", POOL "lib/halcyon/ lib/halcyon/themes/ lib/halcyon/more/ lib/halcyon/% lib/ndb/ lib/ndb/a", 0,
        BELOW("the pool's own cannot be looked into: /lib/halcyon") B("/lib") B("/lib/halcyon") B("/lib/ndb") B("/manual") ETC GO TREE("1", "6"));
    run("a pool that no name is looked for in", SYS, POOL "%", 0, UNREAD HIDDEN("the pool's own cannot be read: /lib") HIDDEN("the pool's own cannot be read: /manual")
        HIDDEN("the pool's own cannot be read: /etc") HIDDEN("the pool's own cannot be read: /goroot") TREE("0", "0"));
    run("a pool that takes no directory", SYS, "+ lib/ lib/a", 0, ALONE("the pool takes no directory /lib/halcyon") ALONE("the pool takes no directory /lib/ndb")
        HIDDEN("the pool takes no directory /manual") HIDDEN("the pool takes no directory /etc") HIDDEN("the pool takes no directory /goroot") B("/lib") TREE("0", "1"));
    run("nine deep", SYS "lib/x/ lib/x/x/ lib/x/x/x/ lib/x/x/x/x/ lib/x/x/x/x/x/ lib/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/x/",
        POOL "lib/x/ lib/x/x/ lib/x/x/x/ lib/x/x/x/x/ lib/x/x/x/x/x/ lib/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/x/", 0,
        BELOW("the pool shares directories too deep down, at /lib/x/x/x/x/x/x/x") B("/lib") HALCYON B("/lib/ndb") B("/lib/x") B("/lib/x/x") B("/lib/x/x/x")
        B("/lib/x/x/x/x") B("/lib/x/x/x/x/x") B("/lib/x/x/x/x/x/x") B("/lib/x/x/x/x/x/x/x") B("/manual") ETC GO TREE("1", "14"));

    /* 60 below /lib, over more than one read of the directory: 47 beside /lib itself have room, and the top's always do. The
     * pool's own hides the system's where there is no room, and where it has none it gets none. */
#define TOPS "thylacine-version=one lib/ manual/ manual/1 etc/ etc/a goroot/ goroot/a "
    static char want[1 << 15], s[1 << 15], p[1 << 15];
    for (int has = 1; has >= 0; has--) {
        size_t at = 0; char kind;
        for (int i = 47; i < 60; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, has
            ? HIDDEN("the pool shares too many directories, at /lib/a-directory-that-both-have-%d") : ALONE("it has too many directories, at /lib/a-directory-that-both-have-%d"), i);
        at += (size_t)snprintf(want + at, sizeof(want) - at, B("/lib"));
        for (int i = 0; i < 47; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, B("/lib/a-directory-that-both-have-%d"), i);
        snprintf(want + at, sizeof(want) - at, B("/manual") B("/etc") GO TREE("1", "50"));
        run(has ? "more than there is room for" : "more than there is room for, and the pool has none", many("lib/a-directory-that-both-have-%d/ lib/a-directory-that-both-have-%d/x ", 60, TOPS),
            many("lib/a-directory-that-both-have-%d/ ", has ? 60 : 0, POOL), 0, want);
        if (find(&pool, "lib/a-directory-that-both-have-46", &kind) == -1 || (find(&pool, "lib/a-directory-that-both-have-47", &kind) == -1) == has) {
            bad = 1; fprintf(stderr, "FAIL more than there is room for: the pool has the wrong ones\n");
        }
    }

    /* What is below the top has taken all that it may: 16 more have room at the top, behind the pool's or whole, and no more. */
    size_t at = (size_t)snprintf(want, sizeof(want), B("/lib"));
    for (int i = 0; i < 47; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, B("/lib/d%d"), i);
    for (int i = 0; i < 16; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, B("/t%d"), i);
    snprintf(want + at, sizeof(want) - at, TREE("0", "64"));
    snprintf(s, sizeof(s), "%s", many("lib/d%d/ lib/d%d/x ", 47, "thylacine-version=one lib/ ")); snprintf(p, sizeof(p), "%s", many("lib/d%d/ ", 47, "lib/ "));
    size_t sn = strlen(s), pn = strlen(p);
    snprintf(s + sn, sizeof(s) - sn, "%s", many("t%d/ t%d/x ", 16, "")); snprintf(p + pn, sizeof(p) - pn, "%s", many("t%d/ t%d/mine ", 16, ""));
    run("a top that is full", s, p, 0, want);
    snprintf(s + sn, sizeof(s) - sn, "%s", many("t%d/ t%d/x ", 17, ""));
    run("one more at the top", s, p, -1, "joey: the system's disk: it has too many directories at its top, at /t16 FAILED\n");
    static char full[1 << 15]; snprintf(full, sizeof(full), HIDDEN("the pool shares too many directories, at /t16") "%s", want);
    size_t end = strlen(p);
    snprintf(p + end, sizeof(p) - end, "t16/ ");
    run("one more at the top, and the pool has it", s, p, 0, full);
    snprintf(p + end, sizeof(p) - end, "t16/ t16/mine ");
    run("one more at the top, with a file in it", s, p, 0, full);

#define ENDS(what) "joey: the system's disk: " what " FAILED\n"
    run("the system's top cannot be read", SYS "!", POOL, -1, ENDS("its top cannot be read"));
    run("the system's top breaks off", SYS "?", POOL, -1, ENDS("its top cannot be read"));
    run("a directory of the system's cannot be read", SYS "lib/ndb/#", POOL "lib/halcyon/ lib/ndb/", -1, ENDS("a directory of its own cannot be read, in /lib"));
    run("a directory of the system's cannot be listed", SYS "lib/ndb/!", POOL, -1, ENDS("a directory of its own cannot be listed: /lib/ndb"));
    run("a list of the system's breaks off", SYS "etc/ssl/?", POOL, -1, ENDS("a directory of its own cannot be listed: /etc/ssl"));
    run("another build's", "thylacine-version=two lib/", POOL, -1, ENDS("it is of another build than this kernel's files"));
    run("a longer text", "thylacine-version=one, lib/", POOL, -1, ENDS("it is of another build than this kernel's files"));
    /* The two disks in each other's place, and their keys with them: what joey made of an empty disk is the system's now. */
#define ITS_POOL ENDS("it is the pool, so the two disks may have each other's place")
    fill(&sys, SYS); fill(&pool, ""); started("a pool to change over", 0, READY("empty") MOUNTED);
    static struct tree before; char kind_of;
    sys = pool; fill(&pool, SYS); before = pool; started("the two changed over", -1, ITS_POOL);
    if (memcmp(&before, &pool, sizeof(pool))) { bad = 1; fprintf(stderr, "FAIL the two changed over: the system's disk was written to\n"); }
    char *its = strchr(sys.at[find(&sys, "thylacine-version", &kind_of)], '=') + 1;
    its[0] = 't'; started("another build's pool", -1, ENDS("it is of another build than this kernel's files")); its[0] = 'o';
    its[3] = 't'; started("a line that is not a pool's", -1, ENDS("it is of another build than this kernel's files")); its[3] = 'T';
    its[strlen(its) - 1] = 0; started("a pool's line cut short", -1, ENDS("it is of another build than this kernel's files"));
    if (DISK_KEY <= 3656u) { bad = 1; fprintf(stderr, "FAIL a key of its real length: there is room for %u bytes\n", DISK_KEY); }   /* STM_KEYFILE_SIZE */
    keys("a key for each", "its-key=one-of-many pools-key=one-of-mine", 0, "");
    keys("a key that begins like the other", "its-key=one pools-key=one-of-mine", 0, "");
    keys("and the other way", "its-key=one-of-many pools-key=one", 0, "");
    keys("one key for both", "its-key=one-of-many pools-key=one-of-many", -1, ENDS("the pool has the same key, so it may be the same disk"));
    keys("no key for the pool", "its-key=one", -1, ENDS("its key or the pool's cannot be read"));
    keys("none for the system's", "pools-key=one", -1, ENDS("its key or the pool's cannot be read"));
    keys("an empty one", "its-key=one pools-key=", -1, ENDS("its key or the pool's cannot be read"));
    run("no text", "thylacine-version= lib/", POOL, -1, ENDS("it does not say what it is"));
    run("no version", "lib/", POOL, -1, ENDS("it does not say what it is"));
    if (!bad) printf("joey-sysdisk: every case holds\n");
    return bad;
}

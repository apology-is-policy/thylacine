/* What joey makes of the pool's and the system's trees before it mounts anything (docs/SYSTEM-DISK-DESIGN.md 5): the
 * functions of usr/joey/joey.c over two trees in memory. Each case has the mounts and the lines that are to come. */
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T_WALK_OPEN_FROM_ROOT (-1L)
#define T_OREAD    0u
#define T_OPATH    0x80u
#define T_ONOFOLLOW 0x20u
#define T_MREPL    1
#define T_MAFTER   4
#define T_WALK_CREATE_DMDIR 0x80000000u
struct t_stat { unsigned char qid_type; };

/* A tree is a list of paths: "lib/" a directory, "lib/a" a file, "lib/l@" a link, "lib/x/!" a directory that cannot be
 * listed, "lib/x/?" one whose list breaks off there, "lib/x/#" one that cannot be opened, "lib/x/%" one that no name is looked for in, "+" a tree that takes no directory. The root's text is
 * "thylacine-version=<text>". */
enum { MAXPATH = 512, ENTRIES = 400, HANDLES = 256 };
struct tree { char at[ENTRIES][MAXPATH]; int n; int full; };
static struct tree sys, pool, initrd;
static struct { struct tree *t; char path[MAXPATH]; int used, next, file, off; } handle[HANDLES];
static char said[1 << 16];
static int bad;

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
static long t_open(long at, const char *name, size_t len, unsigned flags) {
    char path[MAXPATH], kind;
    if (at == T_WALK_OPEN_FROM_ROOT) return give(&initrd, "version", find(&initrd, "version", &kind));
    if (len == 1 && name[0] == '.') return marked(handle[at].t, handle[at].path, '!') ? -13 : give(handle[at].t, handle[at].path, -1);
    for (size_t i = 0, part = 0; i < len; i++) if ((part = name[i] == '/' ? 0 : part + 1) > 255) return -22;
    snprintf(path, sizeof(path), "%s%s%.*s", handle[at].path, *handle[at].path ? "/" : "", (int)len, name);
    if (marked(handle[at].t, handle[at].path, '%')) return -13;
    int i = find(handle[at].t, path, &kind);
    if (i == -1) return -2;
    if (marked(handle[at].t, path, '#')) return -5;
    /* A link leads to a directory. Not followed it is what the handle is of, and that is no directory. */
    return give(handle[at].t, path, kind == '/' || (kind == '@' && !(flags & T_ONOFOLLOW)) ? -1 : i);
}
static int t_close(long h) { if (h < 1 || !handle[h].used) { fprintf(stderr, "a handle is closed twice\n"); bad = 1; return -1; } handle[h].used = 0; return 0; }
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
    char path[MAXPATH], kind; (void)flags;
    if (mode != (T_WALK_CREATE_DMDIR | 0755u) || handle[at].t != &pool) { fprintf(stderr, "made with %x in the wrong tree\n", mode); bad = 1; }
    snprintf(path, sizeof(path), "%.*s", (int)len, name);
    if (find(&pool, path, &kind) != -1) return -17;
    if (pool.full) return -28;
    snprintf(pool.at[pool.n++], MAXPATH, "%s/", path);
    return give(&pool, path, -1);
}
static long t_mount(const char *path, size_t len, long src, int flags) {
    if (strlen(path) != len || strcmp(path + 1, handle[src].path) || handle[src].t != &sys) { fprintf(stderr, "%s: not from its place\n", path); bad = 1; }
    say("%s %s\n", flags == T_MREPL ? "whole" : flags == T_MAFTER ? "behind" : "?", path); return 0;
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
#define SYS "thylacine-version=one lib/ lib/halcyon/ lib/halcyon/profile lib/halcyon/themes/ lib/halcyon/themes/a lib/ndb/ lib/ndb/local manual/ manual/1 etc/ etc/ssl/ etc/ssl/ca "
#define POOL "thylacine-version=mine lib/ lib/aurora/ lib/aurora/config etc/ var/ var/lib/ "
#define SEEN "joey: the system's disk is in the tree: "
static void run(const char *name, const char *s, const char *p, int want_rc, const char *want) {
    fill(&sys, s); fill(&pool, p); memset(&g_sysdisk, 0, sizeof(g_sysdisk)); said[0] = 0;
    fill(&initrd, "version=one"); memset(handle, 0, sizeof(handle));
    long a = give(&sys, "", -1), b = give(&pool, "", -1);
    int rc = sysdisk_look(a, b); if (rc == 0) rc = sysdisk_bind(a);
    int open = 0; for (int i = 1; i < HANDLES; i++) open += handle[i].used;
    if (rc != want_rc || strcmp(said, want) || open != 2) {
        bad = 1; fprintf(stderr, "FAIL %s: %d, %d handles, and not what was meant:\n%s---- meant:\n%s", name, rc, open, said, want);
    }
}
static char *many(const char *f, int n, const char *front) {
    static char out[2][1 << 15]; static int which; char *o = out[which ^= 1]; size_t at = (size_t)snprintf(o, 1 << 15, "%s", front);
    for (int i = 0; i < n; i++) at += (size_t)snprintf(o + at, (1 << 15) - at, f, i, i);
    return o;
}

int main(void) {
    run("a fresh pool", SYS, POOL, 0, "behind /lib\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 1 behind the pool's own OK\n");
    run("a file of the owner's", SYS, POOL "lib/halcyon/ lib/halcyon/profile", 0,
        "behind /lib\nbehind /lib/halcyon\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 2 behind the pool's own OK\n");
    run("an empty directory", SYS, POOL "lib/halcyon/", 0,
        "behind /lib\nwhole /lib/halcyon\nwhole /manual\nwhole /etc\n" SEEN "3 directories whole, 1 behind the pool's own OK\n");
    run("one that the system does not have", SYS, POOL "lib/mine/ lib/mine/a manual/ manual/2", 0,
        "behind /lib\nbehind /manual\nwhole /etc\n" SEEN "1 directories whole, 2 behind the pool's own OK\n");
#define HIDDEN(what) "joey: the system's disk: " what ", so the system's is not seen there\n"
#define BELOW(what) "joey: the system's disk: " what ", so a directory in it hides the system's of that name\n"
    run("a file in a directory's place", SYS, POOL "lib/halcyon", 0,
        HIDDEN("the pool has something else at /lib/halcyon") "behind /lib\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 1 behind the pool's own OK\n");
    run("a link in a directory's place", SYS, POOL "lib/halcyon@ manual@", 0, HIDDEN("the pool has something else at /lib/halcyon")
        HIDDEN("the pool has something else at /manual") "behind /lib\nwhole /etc\n" SEEN "1 directories whole, 1 behind the pool's own OK\n");
#define N64 "nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn"
    run("a long name of the owner's own", SYS, POOL "lib/" N64 N64 N64 "/", 0,
        "behind /lib\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 1 behind the pool's own OK\n");
    run("a long path that both have", SYS "lib/" N64 "/ lib/" N64 "/" N64 "/ lib/" N64 "/" N64 "/" N64 "/", POOL "lib/" N64 "/ lib/" N64 "/" N64 "/ lib/" N64 "/" N64 "/" N64 "/ ", 0,
        HIDDEN("a path of the pool's is too long, in /lib/" N64 "/" N64) "behind /lib\nbehind /lib/" N64 "\nbehind /lib/" N64 "/" N64
        "\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 3 behind the pool's own OK\n");
    run("one that cannot be listed", SYS, POOL "lib/halcyon/ lib/halcyon/!", 0,
        BELOW("the pool's own cannot be listed: /lib/halcyon") "behind /lib\nbehind /lib/halcyon\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 2 behind the pool's own OK\n");
    run("one that breaks off", SYS, POOL "lib/ndb/ lib/ndb/a lib/ndb/?", 0,
        BELOW("the pool's own cannot be listed: /lib/ndb") "behind /lib\nbehind /lib/ndb\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 2 behind the pool's own OK\n");
    run("one that breaks off at once", SYS, POOL "lib/ndb/ lib/ndb/? lib/ndb/a", 0,
        BELOW("the pool's own cannot be listed: /lib/ndb") "behind /lib\nbehind /lib/ndb\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 2 behind the pool's own OK\n");
#define N150 N64 N64 "nnnnnnnnnnnnnnnnnnnnnn"
    run("the longest path that there is room for", SYS "lib/" N150 "nnnn/", POOL "lib/" N150 "nnnn/", 0,
        "behind /lib\nwhole /lib/" N150 "nnnn\nwhole /manual\nwhole /etc\n" SEEN "3 directories whole, 1 behind the pool's own OK\n");
    run("one byte more", SYS "lib/" N150 "nnnnn/", POOL "lib/" N150 "nnnnn/", 0,
        HIDDEN("a path of the pool's is too long, in /lib") "behind /lib\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 1 behind the pool's own OK\n");
    run("one that cannot be looked at", SYS, POOL "lib/ndb/ lib/ndb/#", 0,
        HIDDEN("the pool's own cannot be read: /lib/ndb") "behind /lib\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 1 behind the pool's own OK\n");
    run("one that no name is looked for in", SYS "lib/halcyon/more/ lib/halcyon/more/a ", POOL "lib/halcyon/ lib/halcyon/themes/ lib/halcyon/more/ lib/halcyon/% lib/ndb/ lib/ndb/a", 0,
        BELOW("the pool's own cannot be looked into: /lib/halcyon") "behind /lib\nbehind /lib/halcyon\nbehind /lib/ndb\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 3 behind the pool's own OK\n");
    run("a pool that no name is looked for in", SYS, POOL "%", 0, HIDDEN("the pool's own cannot be read: /lib") HIDDEN("the pool's own cannot be read: /manual")
        HIDDEN("the pool's own cannot be read: /etc") SEEN "0 directories whole, 0 behind the pool's own OK\n");
    run("a pool that takes no directory", SYS, "+ lib/ lib/a", 0, HIDDEN("the pool takes no directory /manual") HIDDEN("the pool takes no directory /etc")
        "behind /lib\n" SEEN "0 directories whole, 1 behind the pool's own OK\n");
    run("nine deep", SYS "lib/x/ lib/x/x/ lib/x/x/x/ lib/x/x/x/x/ lib/x/x/x/x/x/ lib/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/x/",
        POOL "lib/x/ lib/x/x/ lib/x/x/x/ lib/x/x/x/x/ lib/x/x/x/x/x/ lib/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/ lib/x/x/x/x/x/x/x/x/", 0,
        BELOW("the pool shares directories too deep down, at /lib/x/x/x/x/x/x/x") "behind /lib\nbehind /lib/x\nbehind /lib/x/x\nbehind /lib/x/x/x\nbehind /lib/x/x/x/x\n"
        "behind /lib/x/x/x/x/x\nbehind /lib/x/x/x/x/x/x\nbehind /lib/x/x/x/x/x/x/x\nwhole /manual\nwhole /etc\n" SEEN "2 directories whole, 8 behind the pool's own OK\n");

    /* 60 that both have, over more than one read of the directory: 47 beside /lib itself have room, and the top's always do. */
    static char want[1 << 15]; size_t at = 0;
    for (int i = 47; i < 60; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, "joey: the system's disk: the pool shares too many directories, at /lib/a-directory-that-both-have-%d, so the system's is not seen there\n", i);
    at += (size_t)snprintf(want + at, sizeof(want) - at, "behind /lib\n");
    for (int i = 0; i < 47; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, "whole /lib/a-directory-that-both-have-%d\n", i);
    snprintf(want + at, sizeof(want) - at, "whole /manual\nwhole /etc\n" SEEN "49 directories whole, 1 behind the pool's own OK\n");
    run("more than there is room for", many("lib/a-directory-that-both-have-%d/ lib/a-directory-that-both-have-%d/x ", 60, SYS),
        many("lib/a-directory-that-both-have-%d/ ", 60, POOL), 0, want);

    /* The same with a file in each: the pool's are in front. */
    at = 0;
    for (int i = 47; i < 49; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, "joey: the system's disk: the pool shares too many directories, at /lib/d%d, so the system's is not seen there\n", i);
    at += (size_t)snprintf(want + at, sizeof(want) - at, "behind /lib\n");
    for (int i = 0; i < 47; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, "behind /lib/d%d\n", i);
    snprintf(want + at, sizeof(want) - at, "whole /manual\nwhole /etc\n" SEEN "2 directories whole, 48 behind the pool's own OK\n");
    run("more that both have files in", many("lib/d%d/ lib/d%d/x ", 49, SYS), many("lib/d%d/ lib/d%d/mine ", 49, POOL), 0, want);

    /* What is below the top has taken all that it may: 16 more have room at the top, in front of or whole, and no more. */
    at = (size_t)snprintf(want, sizeof(want), "behind /lib\n");
    for (int i = 0; i < 47; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, "whole /lib/d%d\n", i);
    for (int i = 0; i < 16; i++) at += (size_t)snprintf(want + at, sizeof(want) - at, "behind /t%d\n", i);
    snprintf(want + at, sizeof(want) - at, SEEN "47 directories whole, 17 behind the pool's own OK\n");
    static char s[1 << 15], p[1 << 15];
    snprintf(s, sizeof(s), "%s", many("lib/d%d/ lib/d%d/x ", 47, "thylacine-version=one lib/ ")); snprintf(p, sizeof(p), "%s", many("lib/d%d/ ", 47, "lib/ "));
    size_t sn = strlen(s), pn = strlen(p);
    snprintf(s + sn, sizeof(s) - sn, "%s", many("t%d/ t%d/x ", 16, "")); snprintf(p + pn, sizeof(p) - pn, "%s", many("t%d/ t%d/mine ", 16, ""));
    run("a top that is full", s, p, 0, want);
    snprintf(s + sn, sizeof(s) - sn, "%s", many("t%d/ t%d/x ", 17, ""));
    run("one more at the top", s, p, -1, "joey: the system's disk: it has too many directories at its top, at /t16 FAILED\n");

#define ENDS(what) "joey: the system's disk: " what " FAILED\n"
    run("the system's top cannot be read", SYS "!", POOL, -1, ENDS("its top cannot be read"));
    run("the system's top breaks off", SYS "?", POOL, -1, ENDS("its top cannot be read"));
    run("a directory of the system's cannot be read", SYS "lib/ndb/#", POOL "lib/halcyon/ lib/ndb/", -1, ENDS("a directory of its own cannot be read, in /lib"));
    run("another build's", "thylacine-version=two lib/", POOL, -1, ENDS("it is of another build than this kernel's files"));
    run("a longer text", "thylacine-version=one, lib/", POOL, -1, ENDS("it is of another build than this kernel's files"));
    run("no text", "thylacine-version= lib/", POOL, -1, ENDS("it does not say what it is"));
    run("no version", "lib/", POOL, -1, ENDS("it does not say what it is"));
    if (!bad) printf("joey-sysdisk: every case holds\n");
    return bad;
}

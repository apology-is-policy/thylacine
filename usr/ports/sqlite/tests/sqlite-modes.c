// sqlite-modes -- the locking mode the browser's SQLite is built with (Boosty
// B-3i, dec-2026-10-14-b3-sqlite-9p-locks): EXCLUSIVE by default, over the 9P
// byte-range locks.
//
//   sqlite-modes exclusive DIR   the library WebKit links
//   sqlite-modes normal DIR      upstream's default, as mptester uses it: the
//                                control, with the opposite answer in `second`
//
// Legs, each in a file of its own under DIR:
//   default : a new connection is in the mode named, and maps no file.
//   second  : while this process holds the database, another process reads and
//             writes it. Exclusive: SQLITE_BUSY both times, and what the holder
//             wrote stands. Normal: both succeed. After the close, a read
//             succeeds in either.
//   wal     : (exclusive) journal_mode=WAL takes, with a -wal file and no -shm;
//             a truncating checkpoint, as WebKit makes, empties the -wal.
//   crash   : (exclusive) a process that dies inside a transaction leaves its
//             -wal; the next open reads what was committed and nothing more.
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sqlite3.h"

extern char **environ;

enum { ROWS = 100, CRASHED = 7, OTHER = 99 };

static const char *g_self;
static int g_failed;

static void check(int ok, const char *leg, const char *what) {
    if (ok) return;
    printf("sqlite-modes: %s: FAILED: %s\n", leg, what);
    g_failed++;
}

static int run(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, 0, 0, 0);
}

// The first column of the first row as text, or "" (out holds n bytes).
static int one(sqlite3 *db, const char *sql, char *out, size_t n) {
    sqlite3_stmt *st = 0;
    out[0] = 0;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
    if (rc != SQLITE_OK) return rc;
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        snprintf(out, n, "%s", t ? t : "");
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE) {
        rc = SQLITE_OK;
    }
    sqlite3_finalize(st);
    return rc;
}

static int count_is(sqlite3 *db, int want) {
    char got[32];
    return one(db, "SELECT count(*) FROM t", got, sizeof got) == SQLITE_OK &&
           atoi(got) == want;
}

static int intact(sqlite3 *db) {
    char got[256];
    return one(db, "PRAGMA integrity_check", got, sizeof got) == SQLITE_OK &&
           strcmp(got, "ok") == 0;
}

static int fill(sqlite3 *db, int rows) {
    char sql[200];
    snprintf(sql, sizeof sql,
             "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<%d)"
             " INSERT INTO t SELECT i, randomblob(300) FROM n", rows);
    return run(db, sql);
}

// The size of path with a suffix, or -1 when there is no such file.
static long size_of(const char *path, const char *suffix) {
    char p[600];
    struct stat st;
    snprintf(p, sizeof p, "%s%s", path, suffix);
    if (stat(p, &st) == 0) return (long)st.st_size;
    return errno == ENOENT ? -1 : -2;
}

// This program again, as another process: its exit status, or -1.
static int child(const char *what, const char *path) {
    char *av[] = { (char *)g_self, (char *)what, (char *)path, 0 };
    pid_t pid;
    int st;
    fflush(stdout);
    if (posix_spawn(&pid, g_self, 0, 0, av, environ) != 0) return -1;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

// A child answers with SQLite's result code, or OTHER where it says less.
static int child_main(const char *what, const char *path) {
    sqlite3 *db = 0;
    if (sqlite3_open(path, &db) != SQLITE_OK) return OTHER;
    if (strcmp(what, "child-read") == 0) {
        char got[32];
        return one(db, "SELECT count(*) FROM t", got, sizeof got) & 0xff;
    }
    if (strcmp(what, "child-write") == 0)
        return run(db, "INSERT INTO t(b) VALUES('second')") & 0xff;
    if (strcmp(what, "child-crash") == 0) {
        char got[32];
        if (one(db, "PRAGMA journal_mode=WAL", got, sizeof got) != SQLITE_OK ||
            strcmp(got, "wal") != 0 ||
            run(db, "CREATE TABLE t(a INTEGER PRIMARY KEY, b)") != SQLITE_OK ||
            fill(db, ROWS) != SQLITE_OK ||
            // Spilled to the -wal before its commit, which never comes.
            run(db, "PRAGMA cache_size=2; BEGIN; UPDATE t SET b=randomblob(900)") !=
                SQLITE_OK)
            return OTHER;
        _exit(CRASHED);
    }
    return OTHER;
}

static sqlite3 *fresh(const char *dir, const char *name, char *path, size_t n) {
    static const char *const suffix[] = { "", "-journal", "-wal", "-shm" };
    sqlite3 *db = 0;
    snprintf(path, n, "%s/%s.db", dir, name);
    for (size_t i = 0; i < 4; i++) {
        char p[600];
        snprintf(p, sizeof p, "%s%s", path, suffix[i]);
        if (unlink(p) != 0 && errno != ENOENT) return 0;
    }
    return sqlite3_open(path, &db) == SQLITE_OK ? db : 0;
}

int main(int argc, char **argv) {
    g_self = argv[0];
    if (argc == 3 && strncmp(argv[1], "child-", 6) == 0)
        return child_main(argv[1], argv[2]);
    if (argc != 3 || (strcmp(argv[1], "exclusive") != 0 && strcmp(argv[1], "normal") != 0)) {
        fprintf(stderr, "usage: %s exclusive|normal DIR\n", argv[0]);
        return 2;
    }
    const int excl = strcmp(argv[1], "exclusive") == 0;
    const char *dir = argv[2];
    char path[500], got[64];
    int legs = 0;

    sqlite3 *db = fresh(dir, "second", path, sizeof path);
    if (!db) {
        printf("sqlite-modes: cannot open a database in %s\n", dir);
        return 1;
    }
    check(one(db, "PRAGMA locking_mode", got, sizeof got) == SQLITE_OK &&
              strcmp(got, argv[1]) == 0, "default", "the mode a connection starts in");
    check(one(db, "PRAGMA mmap_size=1048576", got, sizeof got) == SQLITE_OK &&
              atoi(got) == 0, "default", "a database file can be mapped");
    legs++;

    check(run(db, "CREATE TABLE t(a INTEGER PRIMARY KEY, b)") == SQLITE_OK &&
              fill(db, ROWS) == SQLITE_OK, "second", "the holder's own writes");
    const int want = excl ? SQLITE_BUSY : SQLITE_OK;
    check(child("child-read", path) == want, "second", "another process's read");
    check(child("child-write", path) == want, "second", "another process's write");
    check(count_is(db, excl ? ROWS : ROWS + 1) && intact(db), "second",
          "the holder's rows afterwards");
    check(sqlite3_close(db) == SQLITE_OK, "second", "the close");
    check(child("child-read", path) == SQLITE_OK, "second", "a read after the close");
    legs++;

    if (excl) {
        db = fresh(dir, "wal", path, sizeof path);
        check(db && one(db, "PRAGMA journal_mode=WAL", got, sizeof got) == SQLITE_OK &&
                  strcmp(got, "wal") == 0, "wal", "journal_mode=WAL");
        check(run(db, "CREATE TABLE t(a INTEGER PRIMARY KEY, b)") == SQLITE_OK &&
                  fill(db, ROWS) == SQLITE_OK && count_is(db, ROWS), "wal", "the writes");
        check(size_of(path, "-wal") > 0, "wal", "no -wal file");
        check(size_of(path, "-shm") == -1, "wal", "a -shm file");
        check(sqlite3_wal_checkpoint_v2(db, 0, SQLITE_CHECKPOINT_TRUNCATE, 0, 0) == SQLITE_OK &&
                  size_of(path, "-wal") == 0, "wal", "a truncating checkpoint");
        check(child("child-read", path) == SQLITE_BUSY, "wal", "another process's read");
        check(sqlite3_close(db) == SQLITE_OK, "wal", "the close");
        legs++;

        db = fresh(dir, "crash", path, sizeof path);
        sqlite3_close(db);
        check(child("child-crash", path) == CRASHED, "crash", "the process that dies");
        check(size_of(path, "-wal") > 0, "crash", "it left no -wal file");
        check(sqlite3_open(path, &db) == SQLITE_OK && count_is(db, ROWS) && intact(db),
              "crash", "the committed rows");
        check(one(db, "SELECT count(*) FROM t WHERE length(b)=300", got, sizeof got) ==
                  SQLITE_OK && atoi(got) == ROWS, "crash", "the unfinished update is gone");
        check(size_of(path, "-shm") == -1, "crash", "a -shm file");
        check(sqlite3_close(db) == SQLITE_OK, "crash", "the close");
        legs++;
    }
    if (g_failed) return 1;
    printf("sqlite-modes: %s: %d legs, all as expected\n", argv[1], legs);
    return 0;
}

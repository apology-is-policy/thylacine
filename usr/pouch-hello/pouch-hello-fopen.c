// /pouch-hello-fopen — the create-mode fopen / unlink-family prover
// (task #50; the 0024-pouch-fopen-create boundary-line).
//
// Runs POST-PIVOT (spawned as /bin/pouch-hello-fopen) so every leg lands
// on the persistent Stratum FS — the surface Quake's config.cfg rides.
// Legs, each printed + boot-fatal via the joey expect string:
//
//   create   : fopen("w") on an ABSENT path — openat's O_CREAT arm
//              (parent T_OPATH open + SYS_WALK_CREATE) — write, close,
//              re-open "r", verify.
//   append   : fopen("a") — O_CREAT on the now-EXISTING file takes the
//              plain-open fast path + the O_APPEND seek-to-END; both
//              lines must survive.
//   truncate : fopen("w") again — the existing-file path must carry
//              T_OTRUNC (the 0021 silent no-op made fopen("w")
//              overwrite-in-place); ONLY the new content may remain.
//   excl     : open(O_CREAT|O_EXCL) on the existing path — EEXIST.
//   unlink   : unlink() (the unlinkat boundary-line: parent T_OPATH +
//              SYS_UNLINK) — a re-open must ENOENT.
//   remove   : remove() on a fresh file — the stdio-facing arm.
//   tmpfile  : tmpfile() has no name from the start, and its file lives as
//              long as somebody holds it: the stream, a dup() of it after
//              fclose(), a child it was handed to. A child that dies by
//              _exit() leaves no name either.
//   scan     : fscanf over a real FILE, three pushbacks deep (0035): the
//              read backend must leave the last byte at rpos[-1] or every
//              pushed-back delimiter is re-read as a stale buffer byte.
//
// fd 1 is a pipe write-end joey relays to the boot log. Cross-compiled
// with tools/pouch-clang against the pouch sysroot.

#include "pouch-census.h"
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>

#define PROBE "/pouch-fopen-probe.txt"
#define PROBE2 "/pouch-fopen-probe2.txt"
#define SELF "/bin/pouch-hello-fopen"
#define TMP_CONTROL "/tmp/tmpfile_control"
#define TMP_GATE 3

enum { TMP_BYTES = 3 * 4096 + 5 };

extern char **environ;

// How many /tmp/tmpfile_* names exist right now; -1 if /tmp cannot be read.
static int count_tmpfiles(void) {
    DIR *d = opendir("/tmp");
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (!strncmp(e->d_name, "tmpfile_", 8)) n++;
    closedir(d);
    return n;
}

static unsigned char tmp_byte(unsigned i) { return (unsigned char)(i * 131u + 7u); }

// 0 if `fd` reads as the tmpfile legs wrote it, whatever its offset is.
static int tmp_reads(int fd) {
    static unsigned char in[TMP_BYTES];
    size_t got = 0;
    ssize_t k;
    while (got < TMP_BYTES && (k = pread(fd, in + got, TMP_BYTES - got, (off_t)got)) > 0)
        got += (size_t)k;
    for (unsigned i = 0; i < got; i++)
        if (in[i] != tmp_byte(i)) return -1;
    return got == TMP_BYTES ? 0 : -1;
}

static int fail(const char *leg) {
    printf("pouch-hello-fopen: FAIL %s (errno %d)\n", leg, errno);
    return 1;
}

// The scanf family pushes its terminating byte back with a bare `rpos--`, which
// only works if the read backend left that byte at rpos[-1]. Each step re-reads a
// pushed-back delimiter: the space after "alpha", the newline a "%d" stops at, and
// the byte fgetc must then see. Then a small fread() followed by a scan, which
// must continue from whatever the fread left buffered. Checks are on VALUES, so
// a scan that "succeeds" on the wrong bytes still fails.
static int scan_pass(size_t vsize) {
    static char vbuf[16];
    char line[64];
    char w1[8] = {0}, w2[8] = {0}, h[5];
    int a = 0, b = 0, n;
    unsigned x = 0;
    FILE *f = tmpfile();
    if (!f) return fail("scan tmpfile");
    if (vsize && setvbuf(f, vbuf, _IOFBF, vsize)) return fail("scan setvbuf");
    if (fputs("alpha 12 -7\n0x1f beta\ntail line\n", f) == EOF) return fail("scan fputs");
    if (fflush(f)) return fail("scan fflush");
    rewind(f);
    n = fscanf(f, "%7s %d %d", w1, &a, &b);
    if (n != 3 || strcmp(w1, "alpha") || a != 12 || b != -7) {
        printf("pouch-hello-fopen: scan[%lu] line1 n=%d w1=[%s] a=%d b=%d\n",
               (unsigned long)vsize, n, w1, a, b);
        return fail("scan line1 (fscanf pushback)");
    }
    if (fgetc(f) != '\n') return fail("scan pushed-back newline not re-read");
    n = fscanf(f, "%x %7s", &x, w2);
    if (n != 2 || x != 0x1f || strcmp(w2, "beta")) {
        printf("pouch-hello-fopen: scan[%lu] line2 n=%d x=%#x w2=[%s]\n",
               (unsigned long)vsize, n, x, w2);
        return fail("scan line2");
    }
    if (fgetc(f) != '\n') return fail("scan second pushed-back newline");
    if (!fgets(line, sizeof line, f) || strcmp(line, "tail line\n"))
        return fail("scan fgets after fscanf");
    {
        int c = fgetc(f);
        if (c != EOF || !feof(f)) {
            // Say what the stream and the fd each think: a FAIL with no evidence
            // costs a second boot to understand.
            int se = errno, fe = feof(f), fr = ferror(f);
            char one;
            errno = 0;
            long r = (long)read(fileno(f), &one, 1);
            printf("pouch-hello-fopen: scan[%lu] at EOF: fgetc=%d feof=%d ferror=%d errno=%d; "
                   "raw read=%ld errno=%d\n", (unsigned long)vsize, c, fe, fr, se, r, errno);
            return fail("scan EOF");
        }
    }

    rewind(f);
    a = b = 0;
    if (fread(h, 1, sizeof h, f) != sizeof h || memcmp(h, "alpha", sizeof h))
        return fail("scan small fread");
    n = fscanf(f, "%d %d", &a, &b);
    if (n != 2 || a != 12 || b != -7) {
        printf("pouch-hello-fopen: scan[%lu] after fread n=%d a=%d b=%d\n",
               (unsigned long)vsize, n, a, b);
        return fail("scan after small fread");
    }
    if (fclose(f)) return fail("scan fclose");
    return 0;
}

int main(int argc, char **argv) {
    // CHILDREN (self-respawn, the tmpfile legs). 42 and 43, not 0: the parent
    // must see that THESE arms ran (argv arrived), not merely that some run of
    // this binary exited cleanly.
    if (argc >= 2 && !strcmp(argv[1], "tmpdies")) {
        FILE *t = tmpfile();
        if (!t || fputs("left open on purpose\n", t) == EOF || fflush(t)) _exit(2);
        _exit(42);
    }
    if (argc >= 2 && !strcmp(argv[1], "tmpstdin")) {
        char g = 0;
        if (read(TMP_GATE, &g, 1) != 1 || g != 'g') _exit(3);
        _exit(tmp_reads(0) ? 4 : 43);
    }

    // create
    FILE *f = fopen(PROBE, "w");
    if (!f) return fail("create fopen(w)");
    if (fputs("alpha\n", f) == EOF) return fail("create fputs");
    if (fclose(f)) return fail("create fclose");
    f = fopen(PROBE, "r");
    if (!f) return fail("create reopen(r)");
    char buf[64];
    if (!fgets(buf, sizeof buf, f) || strcmp(buf, "alpha\n"))
        return fail("create verify");
    if (fclose(f)) return fail("create verify fclose");
    puts("pouch-hello-fopen: create OK");

    // append
    f = fopen(PROBE, "a");
    if (!f) return fail("append fopen(a)");
    if (fputs("beta\n", f) == EOF) return fail("append fputs");
    if (fclose(f)) return fail("append fclose");
    f = fopen(PROBE, "r");
    if (!f) return fail("append reopen");
    if (!fgets(buf, sizeof buf, f) || strcmp(buf, "alpha\n"))
        return fail("append line1");
    if (!fgets(buf, sizeof buf, f) || strcmp(buf, "beta\n"))
        return fail("append line2");
    if (fclose(f)) return fail("append verify fclose");
    // O_APPEND means EVERY write lands at end-of-file, not just the first one
    // after open. "a+", seek to 0, write: the bytes must follow "beta". With
    // the one-time-seek emulation they overwrote "alpha" in place.
    f = fopen(PROBE, "a+");
    if (!f) return fail("append fopen(a+)");
    if (fseek(f, 0, SEEK_SET)) return fail("append fseek");
    if (fputs("gamma\n", f) == EOF) return fail("append fputs after seek");
    if (fclose(f)) return fail("append a+ fclose");
    f = fopen(PROBE, "r");
    if (!f) return fail("append a+ reopen");
    {
        char all[64];
        size_t k = fread(all, 1, sizeof all - 1, f);
        all[k] = 0;
        if (strcmp(all, "alpha\nbeta\ngamma\n")) {
            printf("pouch-hello-fopen: after a+ / seek 0 / write the file reads \"%s\"\n", all);
            return fail("O_APPEND write did not land at end-of-file");
        }
    }
    if (fclose(f)) return fail("append a+ verify fclose");
    puts("pouch-hello-fopen: append OK (a write after a seek still lands at EOF)");

    // truncate
    f = fopen(PROBE, "w");
    if (!f) return fail("trunc fopen(w)");
    if (fputs("gamma\n", f) == EOF) return fail("trunc fputs");
    if (fclose(f)) return fail("trunc fclose");
    f = fopen(PROBE, "r");
    if (!f) return fail("trunc reopen");
    if (!fgets(buf, sizeof buf, f) || strcmp(buf, "gamma\n"))
        return fail("trunc line1");
    if (fgets(buf, sizeof buf, f) != NULL) return fail("trunc not-truncated");
    if (fclose(f)) return fail("trunc verify fclose");
    puts("pouch-hello-fopen: truncate OK");

    // excl
    errno = 0;
    int fd = open(PROBE, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0 || errno != EEXIST) return fail("excl not-EEXIST");
    puts("pouch-hello-fopen: excl OK");

    // unlink
    if (unlink(PROBE)) return fail("unlink");
    errno = 0;
    f = fopen(PROBE, "r");
    if (f || errno != ENOENT) return fail("unlink reopen not-ENOENT");
    puts("pouch-hello-fopen: unlink OK");

    // remove
    f = fopen(PROBE2, "w");
    if (!f) return fail("remove fopen(w)");
    if (fclose(f)) return fail("remove fclose");
    if (remove(PROBE2)) return fail("remove");
    errno = 0;
    f = fopen(PROBE2, "r");
    if (f || errno != ENOENT) return fail("remove reopen not-ENOENT");
    puts("pouch-hello-fopen: remove OK");

    // tmpfile: the name goes at creation and the file stays while anyone holds
    // it (pouch 0036; Stratum T0.28). Names are COUNTED before and after, not
    // asked for: a preserved pool may carry residue of older images.
    //   1. the counter sees a tmpfile_* name (a control: a blind counter would
    //      read "unchanged" on a libc that leaks);
    //   2. the stream works with no name: three pages out, back to a clean EOF
    //      (that last read goes over the wire);
    //   3. a dup() keeps the file past fclose() (GNU make's os_anontmp);
    //   4. so does a child given it as stdin, which reads after the parent
    //      closed;
    //   5. a child that ends by _exit() leaves no name.
    int tmp_before = count_tmpfiles();
    if (tmp_before < 0) return fail("tmpfile opendir /tmp (before)");
    {
        int c = open(TMP_CONTROL, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (c < 0) return fail("tmpfile control create");
        int n = count_tmpfiles();
        close(c);
        if (unlink(TMP_CONTROL)) return fail("tmpfile control unlink");
        if (n != tmp_before + 1) {
            printf("pouch-hello-fopen: /tmp tmpfile_* names %d -> %d with one made\n",
                   tmp_before, n);
            return fail("the tmpfile counter is blind");
        }
    }
    f = tmpfile();
    if (!f) return fail("tmpfile");
    {
        static unsigned char out[TMP_BYTES];
        for (unsigned i = 0; i < TMP_BYTES; i++) out[i] = tmp_byte(i);
        if (fwrite(out, 1, TMP_BYTES, f) != TMP_BYTES) return fail("tmpfile fwrite");
        if (fflush(f)) return fail("tmpfile fflush");
        int n = count_tmpfiles();
        if (n != tmp_before) {
            printf("pouch-hello-fopen: /tmp tmpfile_* names %d -> %d while one is open\n",
                   tmp_before, n);
            return fail("tmpfile kept its name");
        }
        rewind(f);
        static unsigned char in[TMP_BYTES];
        size_t got = 0, k;
        while ((k = fread(in + got, 1, TMP_BYTES - got, f)) > 0) got += k;
        if (got != TMP_BYTES || memcmp(in, out, TMP_BYTES)) {
            printf("pouch-hello-fopen: tmpfile read back %lu of %d, ferror=%d errno=%d\n",
                   (unsigned long)got, TMP_BYTES, ferror(f), errno);
            return fail("tmpfile round trip");
        }
        if (fgetc(f) != EOF || !feof(f) || ferror(f)) {
            printf("pouch-hello-fopen: tmpfile EOF: feof=%d ferror=%d errno=%d\n",
                   feof(f), ferror(f), errno);
            return fail("tmpfile clean EOF");
        }
    }
    {
        int d = dup(fileno(f));
        if (d < 0) return fail("tmpfile dup");
        if (fclose(f)) return fail("tmpfile fclose");
        if (tmp_reads(d)) return fail("tmpfile read by a dup after fclose");
        unsigned char b = 0x5A, r = 0;
        if (pwrite(d, &b, 1, TMP_BYTES) != 1 || pread(d, &r, 1, TMP_BYTES) != 1 || r != b)
            return fail("tmpfile write by a dup after fclose");

        // The child's copy comes from the dup; ours is closed before it reads.
        int gate[2], st = 0;
        pid_t pid;
        posix_spawn_file_actions_t fa;
        char *cargv[] = { (char *)SELF, (char *)"tmpstdin", NULL };
        if (pipe(gate)) return fail("tmpfile pipe");
        if (posix_spawn_file_actions_init(&fa) ||
            posix_spawn_file_actions_adddup2(&fa, d, 0) ||
            posix_spawn_file_actions_adddup2(&fa, gate[0], TMP_GATE))
            return fail("tmpfile file actions");
        if (posix_spawn(&pid, SELF, &fa, NULL, cargv, environ) != 0)
            return fail("tmpfile spawn with it as stdin");
        posix_spawn_file_actions_destroy(&fa);
        close(gate[0]);
        if (close(d)) return fail("tmpfile close of the dup");
        if (write(gate[1], "g", 1) != 1) return fail("tmpfile gate");
        close(gate[1]);
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 43) {
            printf("pouch-hello-fopen: tmpstdin child status %#x\n", st);
            return fail("tmpfile read by a child after the last close here");
        }
    }
    {
        char *cargv[] = { (char *)SELF, (char *)"tmpdies", NULL };
        pid_t pid;
        int st = 0;
        if (posix_spawn(&pid, SELF, NULL, NULL, cargv, environ) != 0)
            return fail("tmpfile respawn");
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 42) {
            printf("pouch-hello-fopen: tmpdies child status %#x\n", st);
            return fail("tmpfile child");
        }
        int n = count_tmpfiles();
        if (n != tmp_before) {
            printf("pouch-hello-fopen: /tmp tmpfile_* names %d -> %d in all\n",
                   tmp_before, n);
            return fail("tmpfile left a name");
        }
    }
    puts("pouch-hello-fopen: tmpfile OK");

    // scan: three passes over the same text. The default buffer; then a setvbuf()
    // buffer of UNGET+1 and UNGET+2 bytes (musl keeps UNGET = 8 of them for
    // pushback, so the stream buffer is ONE and TWO bytes) -- the sizes at which a
    // one-byte request meets the read backend's buffered/direct boundary.
    if (scan_pass(0) || scan_pass(9) || scan_pass(10)) return 1;
    puts("pouch-hello-fopen: scan OK");

    // The census is what joey matches: a stale binary prints the old marker.
    puts(POUCH_CENSUS_FOPEN);
    return 0;
}

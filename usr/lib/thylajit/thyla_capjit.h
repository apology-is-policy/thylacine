/* thyla_capjit.h -- acquire CAP_JIT by walking the corvus clearance path.
 *
 * `CAP_JIT` is ELEVATION-ONLY: it is stripped at every fork, so no parent can
 * hand it to a child at spawn and no amount of privilege in joey helps. A Proc
 * holds it only by redeeming a grant that corvus made out to it. That is the
 * concrete sense in which a GL program on Thylacine is a capability client
 * rather than an ordinary binary: llvmpipe JITs inside the calling process, so
 * every GL program must do this before it touches a context.
 *
 * A process that was born without a root cannot reach corvus. Its parent asks
 * for it, by its pid (thyla_capjit_connect, thyla_capjit_for_child;
 * CORVUS-DESIGN 5.7), and it redeems the grant itself (thyla_capjit_take).
 *
 * Header-only, freestanding-ish (raw `svc` for the two syscalls musl does not
 * carry), so a pouch C program can `#include` it and call
 * `thyla_acquire_cap_jit()` once at startup.
 *
 * It quotes no credential, and must not: what includes this goes into images
 * that people get. corvus authorizes the connection's own kernel-stamped
 * principal (CLEARANCE_ACTIVATE_SELF, verb 18), so it works for a program that
 * a user runs while they are logged in, and for none that joey starts as
 * PRINCIPAL_SYSTEM, which is no corvus user. Mesa's osmesa-prove is one of those (usr/ports/mesa/patches/0005)
 * and has a walk of its own, with verb 15 and a test account's password; so has
 * /bin/jit-prover. If the corvus wire protocol or the clearance's name changes,
 * all three move: grep for `CLEARANCE_ACTIVATE`.
 */
#ifndef THYLA_CAPJIT_H
#define THYLA_CAPJIT_H

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* THYLA_CAPJIT_SELF_ONLY sends the reports to stderr, for a program whose stdout
 * is its output (jsc: a script's print). The name is from when this header had
 * another form of the walk beside that one. */
#ifdef THYLA_CAPJIT_SELF_ONLY
#define THYLA_CAPJIT_OUT stderr
#else
#define THYLA_CAPJIT_OUT stdout
#endif

#define THYLA_CAP_JIT     (1ull << 11)
#define THYLA_SYS_CAP_USE 33
#define THYLA_SYS_OPEN    65
#define THYLA_FROM_ROOT   (-1L)
#define THYLA_OREAD       0
#define THYLA_ORDWR       2

/* Reaching corvus needs SYS_OPEN (65), NOT SYS_WALK_OPEN (34): 34 walks
 * exactly one path component, so it cannot resolve "/srv/corvus". Measured,
 * not assumed -- with 34 the open failed every retry while jit-prover
 * connected fine in the same boot. */
static long thyla_capjit_open(long dirfd, const char *name, unsigned long len,
                              unsigned long omode)
{
    register long x0 __asm__("x0") = dirfd;
    register long x1 __asm__("x1") = (long)(uintptr_t)name;
    register long x2 __asm__("x2") = (long)len;
    register long x3 __asm__("x3") = (long)omode;
    register long x8 __asm__("x8") = THYLA_SYS_OPEN;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x8)
                     : "memory", "cc");
    return x0;
}

static long thyla_capjit_cap_use(unsigned long long mask)
{
    register long x0 __asm__("x0") = (long)mask;
    register long x8 __asm__("x8") = THYLA_SYS_CAP_USE;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory", "cc");
    return x0;
}

static int thyla_capjit_rd(int fd, void *p, size_t n)
{
    unsigned char *b = (unsigned char *)p;
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, b + off, n - off);
        if (r <= 0) {
            return -1;
        }
        off += (size_t)r;
    }
    return 0;
}

static int thyla_capjit_wr(int fd, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, b + off, n - off);
        if (w <= 0) {
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

/* One corvus request/response. Request: verb, version, len16 LE, payload.
 * Response: status, len16 LE, payload. */
static int thyla_capjit_rpc(int fd, unsigned char verb, const unsigned char *pl,
                            size_t pl_len, unsigned char *rx, size_t rx_cap,
                            size_t *rx_len, unsigned char *status)
{
    unsigned char hdr[4], rh[3];
    size_t n;

    hdr[0] = verb;
    hdr[1] = 1; /* protocol version */
    hdr[2] = (unsigned char)(pl_len & 0xff);
    hdr[3] = (unsigned char)((pl_len >> 8) & 0xff);
    if (thyla_capjit_wr(fd, hdr, sizeof hdr) != 0) {
        return -1;
    }
    if (pl_len && thyla_capjit_wr(fd, pl, pl_len) != 0) {
        return -1;
    }
    if (thyla_capjit_rd(fd, rh, sizeof rh) != 0) {
        return -1;
    }
    n = (size_t)rh[1] | ((size_t)rh[2] << 8);
    if (n > rx_cap) {
        return -1;
    }
    if (n && thyla_capjit_rd(fd, rx, n) != 0) {
        return -1;
    }
    *rx_len = n;
    *status = rh[0];
    return 0;
}

/* Returns 0 when this Proc holds CAP_JIT, else a DISTINCT non-zero per
 * station (THYLA_CAPJIT_E*). The station must be readable from the return
 * value and not only from stdout: the console truncates short lines
 * nondeterministically (task #95 -- observed losing 2, 0 and 4 bytes off the
 * end of one message of this function's across three identical runs), so a
 * diagnosis that lives only in printf output is a diagnosis that sometimes
 * does not arrive. A refusal prints the status that corvus gave; that no whole
 * answer came is said in other words, for a status of 0 would be corvus's OK. */
#define THYLA_CAPJIT_OK        0
#define THYLA_CAPJIT_ENOSRV    11 /* /srv/corvus unreachable        */
#define THYLA_CAPJIT_ENOCTL    12 /* corvus ctl would not open      */
#define THYLA_CAPJIT_ECLEAR    14 /* CLEARANCE_ACTIVATE(jit) refused*/
#define THYLA_CAPJIT_EGRANT    15 /* granted mask was not CAP_JIT   */
#define THYLA_CAPJIT_EREDEEM   16 /* SYS_CAP_USE refused the grant  */

/* A connection to corvus, or -THYLA_CAPJIT_E*. Who holds it speaks for this process
 * there, so no program that this one starts gets it. */
static int thyla_capjit_connect(void)
{
    long root = -1, ctl;
    int i;

    for (i = 0; i < 16 && root < 0; i++) {
        root = thyla_capjit_open(THYLA_FROM_ROOT, "/srv/corvus", 11,
                                 THYLA_OREAD);
    }
    if (root < 0) {
        return -THYLA_CAPJIT_ENOSRV;
    }
    ctl = thyla_capjit_open(root, "ctl", 3, THYLA_ORDWR);
    close((int)root);
    if (ctl < 0) {
        return -THYLA_CAPJIT_ENOCTL;
    }
    if (fcntl((int)ctl, F_SETFD, FD_CLOEXEC) != 0) {
        close((int)ctl);
        return -THYLA_CAPJIT_ENOCTL;
    }
    return (int)ctl;
}

/* One CLEARANCE_ACTIVATE_SELF, or for child != 0 one CLEARANCE_ACTIVATE_CHILD. 0 with
 * *granted filled; 1 with *st, corvus's status of a refusal; -1 without an answer that
 * is whole. */
static int thyla_capjit_activate(int ctl, unsigned int child, unsigned long long *granted,
                                 unsigned char *st)
{
    unsigned char pl[24], rx[256];
    size_t rl, n = 0;
    int i, rc;

    for (i = 0; child != 0 && i < 4; i++) {
        pl[n++] = (unsigned char)(child >> (8 * i));
    }
    pl[n++] = 3;
    memcpy(pl + n, "jit", 3);
    n += 3;
    memset(pl + n, 0, 16); /* self_restrict, valid_until_req */
    n += 16;

    rc = thyla_capjit_rpc(ctl, child != 0 ? 22 : 18, pl, n, rx, sizeof rx, &rl, st);
    if (rc != 0 || (*st == 0 && rl != 12)) {
        return -1;
    }
    if (*st != 0) {
        return 1;
    }
    *granted = 0;
    for (i = 0; i < 8; i++) {
        *granted |= (unsigned long long)rx[4 + i] << (8 * i);
    }
    return 0;
}

/* Has the grant made out to a living child of this process, which takes it with
 * thyla_capjit_take. 0, or THYLA_CAPJIT_E* with corvus's status in *st (0: no answer
 * that was whole). */
__attribute__((unused)) static int thyla_capjit_for_child(int ctl, int child, unsigned char *st)
{
    unsigned long long granted = 0;
    int rc;

    *st = 0;
    if (child <= 0) {
        return THYLA_CAPJIT_ECLEAR;
    }
    rc = thyla_capjit_activate(ctl, (unsigned int)child, &granted, st);
    if (rc != 0) {
        if (rc < 0) {
            *st = 0;
        }
        return THYLA_CAPJIT_ECLEAR;
    }
    return granted == THYLA_CAP_JIT ? THYLA_CAPJIT_OK : THYLA_CAPJIT_EGRANT;
}

/* The child's half. */
__attribute__((unused)) static int thyla_capjit_take(void)
{
    return thyla_capjit_cap_use(THYLA_CAP_JIT) == 0 ? THYLA_CAPJIT_OK : THYLA_CAPJIT_EREDEEM;
}

/* Held-once, PROCESS-wide -- and deliberately a weak GLOBAL rather than a
 * function-static.
 *
 * Since GLQuake this header is included by more than one TU of the same
 * program: libSDL2.a's GL backend acquires the capability so that STOCK
 * SDL-GL programs need no Thylacine-specific code at all (LLVM-DESIGN section
 * 9 step 2), while gl-sdl-prove also calls it directly, because its gate
 * tells a refusal here from a failure of GL's. A
 * function-static would be per-TU and let the walk run twice in that binary --
 * a second corvus round-trip whose only two possible outcomes are "the same
 * answer again" and "a NEW failure on a path that had already succeeded".
 *
 * A weak definition merges to ONE object across TUs, including when one of
 * them arrives from an archive (verified by compiling both topologies and
 * comparing the address, not assumed -- a weak UNDEFINED reference behaves
 * nothing like a weak definition, and that distinction already cost #138 a
 * link that succeeded with an inert GL path). So the two callers compose in
 * either order: whichever runs first walks, the other sees it done.
 *
 * Not thread-safe and does not need to be: both call sites are startup, and
 * SDL_GL_CreateContext is documented main-thread-only. */
__attribute__((weak)) int thyla_capjit_held;

/* Acquire CAP_JIT for this process, once. */
__attribute__((unused)) static int thyla_acquire_cap_jit(const char *who)
{
    unsigned long long granted = 0;
    unsigned char st = 0;
    int ctl, rc;

    if (thyla_capjit_held) {
        return THYLA_CAPJIT_OK;
    }

    ctl = thyla_capjit_connect();
    if (ctl == -THYLA_CAPJIT_ENOSRV) {
        fprintf(THYLA_CAPJIT_OUT, "%s: FAIL cannot reach /srv/corvus\n", who);
        return THYLA_CAPJIT_ENOSRV;
    }
    if (ctl < 0) {
        fprintf(THYLA_CAPJIT_OUT, "%s: FAIL cannot open corvus ctl\n", who);
        return THYLA_CAPJIT_ENOCTL;
    }

    rc = thyla_capjit_activate(ctl, 0, &granted, &st);
    if (rc != 0) {
        close(ctl);
        if (rc > 0) {
            fprintf(THYLA_CAPJIT_OUT, "%s: FAIL corvus refused the jit clearance, status %u\n", who,
                   (unsigned)st);
        } else {
            fprintf(THYLA_CAPJIT_OUT, "%s: FAIL corvus gave no answer about the jit clearance\n", who);
        }
        return THYLA_CAPJIT_ECLEAR;
    }

    if (granted != THYLA_CAP_JIT) {
        close(ctl);
        fprintf(THYLA_CAPJIT_OUT, "%s: FAIL clearance granted 0x%llx, want CAP_JIT\n", who,
               granted);
        return THYLA_CAPJIT_EGRANT;
    }
    if (thyla_capjit_cap_use(granted) != 0) {
        close(ctl);
        fprintf(THYLA_CAPJIT_OUT, "%s: FAIL redeeming the CAP_JIT grant\n", who);
        return THYLA_CAPJIT_EREDEEM;
    }
    /* ctl is deliberately left open for the life of the process, as
     * /jit-prover does: the capability is already ours (a legate scope is torn
     * down by the holder's own death, not by a session close) and the jit level
     * carries time_bound_ns 0, so nothing expires underneath us. */
    thyla_capjit_held = 1;
    fprintf(THYLA_CAPJIT_OUT, "%s: CAP_JIT acquired (SELF) via the corvus jit clearance\n", who);
    fflush(THYLA_CAPJIT_OUT);
    return THYLA_CAPJIT_OK;
}

#endif /* THYLA_CAPJIT_H */

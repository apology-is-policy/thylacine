// /pouch-hello — the first POSIX C program Thylacine runs (Phase 6 sub-chunk 5).
//
// Cross-compiled with tools/pouch-clang against the pouch sysroot
// (build/sysroot): musl's static CRT + libc.a, retargeted at the syscall
// seam to the Thylacine ABI. This binary is the first *runtime* exercise
// of everything sub-chunks 3-4 built:
//   - the System V startup frame (auxv) the kernel writes in exec_setup
//   - musl's static CRT: _start -> __libc_start_main -> __init_libc -> main
//   - SYS_SET_TID_ADDRESS, issued by musl's thread-pointer init
//   - the raw write(2) seam — write maps 1:1 onto SYS_WRITE
//   - the exit seam — exit() folds onto SYS_EXITS
//
// It is also the durable runtime regression for the P6-pouch-syscall-seam
// 0xFFFF unimplemented-syscall sentinel. Until a pouch binary could run,
// the only regression was build_sysroot's structural greps. Two checks,
// one per musl syscall path — both must short-circuit to errno == ENOSYS
// *without* issuing the trap (a foreign number reaching the kernel would
// be rejected with a flat -1, decoding to EIO, not ENOSYS):
//   - chdir() — non-cancellable; SYS_chdir is the sentinel, caught by the
//     __syscall0..6 guard in syscall_arch.h.
//   - open()  — a cancellation point; SYS_openat is the sentinel, caught
//     by the __syscall_cp guard (the P6-pouch-syscall-seam audit's F1
//     fix — the cancellable path had bypassed the non-cancellable guards).
//
// stdout (fd 1) is a pipe write-end joey installs via t_spawn_with_fds;
// joey relays it to the boot-log UART and content-checks it. main returns
// non-zero on any failed assertion — joey treats that as a boot regression.

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// W1u-b (#71). compiler-rt's outline-atomics helpers branch on this byte;
// usr/lib/pouch/compiler-rt/aarch64-thylacine.c sets it from AT_HWCAP in a
// priority-90 constructor. Declared hidden to match the definition.
extern _Bool __aarch64_have_lse_atomics __attribute__((visibility("hidden")));

// emit — write the whole NUL-terminated string to stdout, looping on
// short writes. Returns 0 on success, -1 if a write makes no progress.
static int emit(const char *s) {
    size_t len = strlen(s);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(1, s + off, len - off);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

int main(void) {
    if (emit("pouch-hello: hello from a POSIX C program (pouch libc)\n") != 0)
        return 1;

    // The path argument is never resolved — each syscall short-circuits
    // in pouch before the trap — so it is deliberately bogus.
    static const char probe_path[] = "/pouch-seam-probe-never-resolved";

    // CL-1a (Clade arc, docs/LLVM-DESIGN.md): chdir() is now WIRED
    // (0024-pouch-fs-process-wires -> SYS_CHDIR 69). This sentinel is
    // repurposed exactly like the open() one below (16b-gamma): where it
    // once proved the seam's non-cancellable guard returned ENOSYS for the
    // 0xFFFF SYS_chdir, it now proves the wire is LIVE -- chdir to a valid
    // directory succeeds, and a bogus path FAILS (with the seam's real
    // decode, NOT the ENOSYS sentinel). The sys_chdir_handler returns a
    // bare -1 on a walk miss (not -errno), so the assertion checks only
    // "failed and not ENOSYS", never a specific errno.
    if (chdir("/") != 0) {
        (void)emit("pouch-hello: FAIL chdir(/) -- expected success (wired)\n");
        return 1;
    }
    errno = 0;
    if (chdir(probe_path) != -1 || errno == ENOSYS) {
        (void)emit("pouch-hello: FAIL chdir sentinel -- expected wired failure, not ENOSYS\n");
        return 1;
    }
    if (emit("pouch-hello: sentinel ok - chdir wired (/ ok; bogus fails, not ENOSYS)\n") != 0)
        return 1;

    // P6-pouch-stratumd-boot 16b-gamma: open() now works (it forwards to
    // openat -> SYS_walk_open via patches 0009 + 0010). The cancellable
    // sentinel test is repurposed: a non-existent path returns ENOENT
    // (the file walk misses), not ENOSYS. The cancellable-path syscall
    // surface that DOES still 0xFFFF is exercised elsewhere.
    errno = 0;
    if (open(probe_path, O_RDONLY) != -1 || errno != ENOENT) {
        (void)emit("pouch-hello: FAIL open returns ENOENT for missing path\n");
        return 1;
    }
    if (emit("pouch-hello: open -> ENOENT (16b-gamma openat live)\n") != 0)
        return 1;

    // #37: pread/pwrite ride SYS_PREAD/SYS_PWRITE (musl's pread64/pwrite64
    // seam numbers went 0xFFFF -> 85/86). Pre-#37 both short-circuited to
    // ENOSYS, so a successful pread IS the wiring proof. /bin/welcome is the
    // read-only devramfs smoke file ("Welcome to Thylacine ramfs.\n",
    // pinned by tools/build.sh) -- runs PRE-pivot. The read()-pread()-read()
    // sandwich proves the POSIX cursor contract end-to-end through musl: the
    // positioned read must not move the fd cursor.
    {
        int fd = open("/bin/welcome", O_RDONLY);
        if (fd < 0) {
            (void)emit("pouch-hello: FAIL open /bin/welcome\n");
            return 1;
        }
        char a[4], b[4], c[3];
        if (read(fd, a, 4) != 4 || memcmp(a, "Welc", 4) != 0) {
            (void)emit("pouch-hello: FAIL read /bin/welcome head\n");
            return 1;
        }
        errno = 0;
        ssize_t pn = pread(fd, b, 4, 1);
        if (pn != 4 || memcmp(b, "elco", 4) != 0) {
            (void)emit(errno == ENOSYS
                       ? "pouch-hello: FAIL pread -> ENOSYS (seam not wired)\n"
                       : "pouch-hello: FAIL pread @1 content\n");
            return 1;
        }
        if (read(fd, c, 3) != 3 || memcmp(c, "ome", 3) != 0) {
            (void)emit("pouch-hello: FAIL cursor moved by pread\n");
            return 1;
        }
        // pwrite must reach the kernel (devramfs is read-only and the fd is
        // O_RDONLY, so it fails there) -- ENOSYS would mean the seam number
        // never left musl.
        errno = 0;
        if (pwrite(fd, "x", 1, 0) != -1 || errno == ENOSYS) {
            (void)emit("pouch-hello: FAIL pwrite seam (expected kernel -1, not ENOSYS)\n");
            return 1;
        }
        (void)close(fd);
        if (emit("pouch-hello: pread/pwrite seam ok (#37: cursor untouched, wired to 85/86)\n") != 0)
            return 1;
    }

    // #33: sched_yield rides SYS_YIELD (musl's seam number went 0xFFFF -> 87).
    // Pre-#33 it short-circuited to ENOSYS -> musl returned -1, so rc == 0 IS
    // the wiring proof (the kernel handler always returns 0).
    errno = 0;
    if (sched_yield() != 0) {
        (void)emit(errno == ENOSYS
                   ? "pouch-hello: FAIL sched_yield -> ENOSYS (seam not wired)\n"
                   : "pouch-hello: FAIL sched_yield rc\n");
        return 1;
    }
    if (emit("pouch-hello: sched_yield ok (#33: wired to 87)\n") != 0)
        return 1;

    // POUNCE P-4 (patch 0019): stat(path) rides SYS_STAT (musl's fstatat
    // AT_FDCWD/absolute forms went 0xFFFF -> SYS_thyla_stat 88; there is
    // no aarch64 __NR_stat, so pre-0019 the whole stat(path) family
    // short-circuited to ENOSYS -- success IS the wiring proof). Field
    // equality against fstat(2) on the same file proves the 0019 t_stat
    // translation agrees with 0010's (both mirror the 80-byte kernel
    // struct); the miss leg proves resolution errnos pass through.
    {
        struct stat st, fst;
        errno = 0;
        if (stat("/bin/welcome", &st) != 0) {
            (void)emit(errno == ENOSYS
                       ? "pouch-hello: FAIL stat -> ENOSYS (0019 seam not wired)\n"
                       : "pouch-hello: FAIL stat /bin/welcome\n");
            return 1;
        }
        int fd = open("/bin/welcome", O_RDONLY);
        if (fd < 0 || fstat(fd, &fst) != 0) {
            (void)emit("pouch-hello: FAIL fstat /bin/welcome (stat probe)\n");
            return 1;
        }
        (void)close(fd);
        if (st.st_size != fst.st_size || st.st_ino != fst.st_ino ||
            st.st_mode != fst.st_mode || st.st_uid != fst.st_uid ||
            st.st_gid != fst.st_gid) {
            (void)emit("pouch-hello: FAIL stat/fstat field mismatch\n");
            return 1;
        }
        errno = 0;
        if (stat("/no-such-pouch-stat-probe", &st) != -1 || errno != ENOENT) {
            (void)emit("pouch-hello: FAIL stat miss -> ENOENT\n");
            return 1;
        }
        if (emit("pouch-hello: stat(path) ok (0019: SYS_STAT=88, fields == fstat, miss -> ENOENT)\n") != 0)
            return 1;
    }

    // clock_gettime rides SYS_CLOCK_GETTIME (musl's seam number went
    // 0xFFFF -> 75; the LS-K kernel surface predates the wiring). Pre-wiring
    // it short-circuited to ENOSYS and left the timespec untouched, so a
    // 0-rc + a sane advancing MONOTONIC value IS the wiring proof. musl
    // routes gettimeofday()/time() through the same call, so this covers
    // the whole ported-code time family.
    {
        struct timespec t1, t2;
        errno = 0;
        if (clock_gettime(CLOCK_MONOTONIC, &t1) != 0) {
            (void)emit(errno == ENOSYS
                       ? "pouch-hello: FAIL clock_gettime -> ENOSYS (seam not wired)\n"
                       : "pouch-hello: FAIL clock_gettime rc\n");
            return 1;
        }
        for (volatile int spin = 0; spin < 50000; spin++) { }
        if (clock_gettime(CLOCK_MONOTONIC, &t2) != 0) {
            (void)emit("pouch-hello: FAIL clock_gettime 2nd rc\n");
            return 1;
        }
        if (t1.tv_sec == 0 && t1.tv_nsec == 0) {
            (void)emit("pouch-hello: FAIL clock_gettime returned zero time\n");
            return 1;
        }
        if (t2.tv_sec < t1.tv_sec ||
            (t2.tv_sec == t1.tv_sec && t2.tv_nsec < t1.tv_nsec)) {
            (void)emit("pouch-hello: FAIL MONOTONIC went backward\n");
            return 1;
        }
        // The date of a machine with a clock chip is after 2020-01-01. Without one the wall
        // clock begins at 1970 and is the time since the start (ARCH 22.6): the same number.
        struct timespec t3;
        errno = 0;
        if (clock_gettime(CLOCK_REALTIME, &t1) != 0 || clock_gettime(CLOCK_MONOTONIC, &t3) != 0) {
            (void)emit("pouch-hello: FAIL clock_gettime REALTIME rc\n");
            return 1;
        }
        const long long before = t2.tv_sec * 1000000000ll + t2.tv_nsec, at = t1.tv_sec * 1000000000ll + t1.tv_nsec,
                        after = t3.tv_sec * 1000000000ll + t3.tv_nsec;
        const _Bool dated = t1.tv_sec >= 1577836800;
        if (!dated && (at < before || at > after)) {
            (void)emit("pouch-hello: FAIL clock_gettime REALTIME is neither a date nor the time since the start\n");
            return 1;
        }
        if (emit(dated ? "pouch-hello: clock_gettime ok (wired to 75: MONOTONIC advances, REALTIME > 2020)\n"
                       : "pouch-hello: clock_gettime ok (wired to 75: MONOTONIC advances, REALTIME is the time since the start: no clock chip)\n") != 0)
            return 1;
    }

    // W1u-b (#71): outline atomics take their FEAT_LSE arm iff AT_HWCAP says
    // the CPU has it. W1u-a compiled pouch at the ARMv8.0 floor with
    // -moutline-atomics, so every atomic RMW is a call to __aarch64_*, which
    // loads __aarch64_have_lse_atomics and branches. compiler-rt leaves that
    // byte false on platforms it does not know; the Thylacine arm sets it.
    //
    // Assert AGREEMENT, not a value -- the expected answer differs per CPU
    // (M2/`-cpu max`: set; Cortex-A72: clear), and asserting agreement catches
    // BOTH failure directions with one CPU-independent check. hw != 0 keeps it
    // from passing vacuously if the auxv were empty: the kernel always reports
    // at least FP|ASIMD (arch/arm64/hwfeat.c), so a zero word means the
    // constructor read nothing and the flag is false for the wrong reason.
    {
        unsigned long hw = getauxval(AT_HWCAP);
        if (hw == 0) {
            (void)emit("pouch-hello: FAIL AT_HWCAP absent (kernel auxv or getauxval broken)\n");
            return 1;
        }
        _Bool expect = (hw & HWCAP_ATOMICS) != 0;
        if (__aarch64_have_lse_atomics != expect) {
            (void)emit(expect
                       ? "pouch-hello: FAIL LSE present but outline atomics stuck on LL/SC\n"
                       : "pouch-hello: FAIL outline atomics claim LSE on a core without it\n");
            return 1;
        }
        // Drive a real helper. Whichever arm the flag selected has to execute
        // and compute correctly -- on ARMv8.0 the LL/SC retry loop, on FEAT_LSE
        // a single ldaddal. The asm barrier makes the object opaque so the
        // optimizer cannot fold the RMW away and leave nothing to prove.
        static unsigned lse_probe = 7;
        unsigned *p = &lse_probe;
        __asm__ volatile("" : "+r"(p) : : "memory");
        unsigned prev = __atomic_fetch_add(p, 35, __ATOMIC_ACQ_REL);
        if (prev != 7 || __atomic_load_n(p, __ATOMIC_ACQUIRE) != 42) {
            (void)emit("pouch-hello: FAIL outline-atomics RMW wrong result\n");
            return 1;
        }
        if (emit(expect
                 ? "pouch-hello: outline atomics ok (#71: FEAT_LSE arm, agrees with AT_HWCAP)\n"
                 : "pouch-hello: outline atomics ok (#71: LL/SC arm, agrees with AT_HWCAP)\n") != 0)
            return 1;
    }

    if (emit("pouch-hello: exit 0\n") != 0)
        return 1;
    return 0;
}

// VIVARIUM V-2 — tests for the Linux syscall translation table.
//
// `vivarium_translate` is PURE, so these need no Proc, no handle table, no user
// memory, no boot state — a synthetic argument vector is the whole fixture. That
// property is the reason the table was built before the syscall-entry branch
// (V-1b): the piece carrying the actual content is provable in isolation, while
// the branch it will eventually plug into is five lines.
//
// Coverage:
//   vivarium.t1_renumbers          every T1 row renumbers + carries args verbatim
//   vivarium.rejects_are_deliberate the FORWARDs, the T2s, and brk's ENOSYS, by name
//   vivarium.unknown_forwards       an unclassified number forwards, not ENOSYS
//   vivarium.fails_closed           NULL args/out -> ENOSYS, `out` untouched
//   vivarium.no_wide_alias          a >16-bit number cannot alias a real row
//   vivarium.openat_domain          the admitted flag set vs the rejects, by name
//   vivarium.openat_at_fdcwd        both AT_FDCWD encodings; a real dirfd forwards
//   vivarium.openat_build           SYS_OPEN's argument order
//   vivarium.stat_to_linux          88B -> 128B, incl. the I-13 no-leak property
//   vivarium.fstatat_domain         the AT_* domain; AT_FDCWD-only is structural
//   vivarium.mmap_domain            the anon-private domain; PROT_EXEC refused
//   vivarium.pselect6_decide        the domain + the nfds clamp to the table
//   vivarium.fdset_bytes            FDS_BYTES -- Linux's 8-byte-granular copy
//   vivarium.fdset_to_pollfds       3 fd_sets -> pollfds; exceptfds DECLINES
//   vivarium.pollfds_to_fdset       the asymmetric reverse map; a count of BITS
//   vivarium.fd_freeing_rows        close is the ONLY served fd-freeing call
//   vivarium.clone_domain           the exact vfork flags word; every widening
//
// The T2 tests (V-2b/V-2c/V-2d) stay just as pure: no decide function reads user
// memory by construction, and the stat conversion is data-in/data-out.

#include "test.h"

#include <thylacine/syscall.h>
#include <thylacine/types.h>
#include <thylacine/handle.h>
#include <thylacine/notes.h>        // V-6b: the canonical note-name literals
#include <thylacine/proc.h>         // L-6b: WAIT_*, so the collision is asserted
#include <thylacine/rendez.h>       // the TSLEEP_* outcomes a sleep row judges
#include <thylacine/sched.h>
                                    //       against the REAL constants, not copies
#include <thylacine/vivarium.h>
#include <thylacine/burrow.h>       // vote 115: the /dev/zero mapping's type
#include <thylacine/9p_wire.h>      // the marks of a conversation
#include <thylacine/dev.h>          // devzero, devnull
#include <thylacine/exec.h>         // EXEC_USER_BURROW_BASE / TOP
#include <thylacine/page.h>
#include <thylacine/pipe.h>         // a refused pipe allocation, for pipe2's ENFILE
#include <thylacine/vma.h>
#include <thylacine/cons.h>          // C2-k1b: CONS_* flags + the cons test hooks
#include <thylacine/spoor.h>         // C2-k1b F1: struct Spoor for the identity test
#include <thylacine/territory.h>
#include <thylacine/dev.h>           // C2-k1b F1: devcons/devramfs + spoor_is_console

#include <thylacine/image.h>
#include <thylacine/poll.h>
#include "../../mm/phys.h"
#include "../../mm/slub.h"          // #127: a real sigtab, so proc_free frees it
#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/uaccess.h"  // a vector in real user pages
#include "../../arch/arm64/uart.h"
#include <thylacine/errno.h>
#include <thylacine/thread.h>

// A recognisable argument vector: every word distinct and non-zero, so a
// dropped, duplicated, or reordered word is visible rather than accidentally
// correct (0 would pass a memset bug; equal values would pass a swap bug).
static void viv_fill_args(u64 *a) {
    for (u32 i = 0; i < VIV_NARGS; i++) a[i] = 0x1000u + i;
}

static void viv_expect_renumber(u64 linux_nr, u64 want_thyla, const char *what) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    // Poison `out` so "translated" cannot be confused with "left alone".
    out.nr = 0xDEADu;
    for (u32 i = 0; i < VIV_NARGS; i++) out.args[i] = 0xBADu;

    TEST_EXPECT_EQ((int)vivarium_translate(linux_nr, args, &out),
                   (int)VIV_TRANSLATED, what);
    TEST_EXPECT_EQ((u64)out.nr, want_thyla, what);

    // The args must carry across VERBATIM. A T1 row's whole claim is that no
    // mapping is needed, so any mutation here is the claim being false.
    for (u32 i = 0; i < VIV_NARGS; i++)
        TEST_EXPECT_EQ(out.args[i], (u64)(0x1000u + i),
                       "T1 carries every argument word unchanged");
}

void test_vivarium_t1_renumbers(void) {
    viv_expect_renumber(VIV_LINUX_READ,       SYS_READ,       "read -> SYS_READ");
    viv_expect_renumber(VIV_LINUX_WRITE,      SYS_WRITE,      "write -> SYS_WRITE");
    viv_expect_renumber(VIV_LINUX_CLOSE,      SYS_CLOSE,      "close -> SYS_CLOSE");
    viv_expect_renumber(VIV_LINUX_LSEEK,      SYS_LSEEK,      "lseek -> SYS_LSEEK");
    // pread64/pwrite64 (the git 6.27 clone arm): 4-arg renumbers -- git's
    // index-pack reads the cloned pack via pread, and the (fd, buf, count,
    // offset) shape matches SYS_PREAD/SYS_PWRITE exactly, so no shell.
    viv_expect_renumber(VIV_LINUX_PREAD64,    SYS_PREAD,      "pread64 -> SYS_PREAD");
    viv_expect_renumber(VIV_LINUX_PWRITE64,   SYS_PWRITE,     "pwrite64 -> SYS_PWRITE");
    viv_expect_renumber(VIV_LINUX_EXIT_GROUP, SYS_EXIT_GROUP, "exit_group -> SYS_EXIT_GROUP");
    // N-3: a musl THREAD exits via SYS_exit(93) -> SYS_THREAD_EXIT (thread_exit_
    // self: last-out zombies, else this Thread retires + the CLEARTID handoff
    // wakes a joiner). SUB-CEILING (93 == native PTY_REGISTER) but harmless --
    // the phenotype rewrites regs[8] here before the native switch ever sees 93.
    viv_expect_renumber(VIV_LINUX_EXIT,       SYS_THREAD_EXIT, "exit(93) -> SYS_THREAD_EXIT");

    // The lseek row's equivalence rests on the two enumerations coinciding. Pin
    // it here rather than only in a comment: if T_SEEK_* ever moves, this fails
    // and the row must drop to T2 (a flag mapping) instead of silently
    // translating a Linux SEEK_END into some other Thylacine whence.
    TEST_EXPECT_EQ((int)T_SEEK_SET, 0, "T_SEEK_SET == Linux SEEK_SET");
    TEST_EXPECT_EQ((int)T_SEEK_CUR, 1, "T_SEEK_CUR == Linux SEEK_CUR");
    TEST_EXPECT_EQ((int)T_SEEK_END, 2, "T_SEEK_END == Linux SEEK_END");
}

// A word Linux declares narrower than a register arrives with an unspecified
// high half (AAPCS64), and Linux's SYSCALL_DEFINE narrows it by construction.
// The native handlers refuse a word that does not fit (ERRORS.md principle 6),
// so a T1 row narrows exactly the words Linux's prototype names and carries the
// rest whole. The expected widths are Linux's prototypes, not the table:
//   read/write/close(unsigned int fd, ...), lseek(unsigned int fd, off_t,
//   unsigned int whence), pread64/pwrite64(unsigned int fd, ...),
//   getpgid/getsid(pid_t), exit_group(int). exit and getpid read no word. The
//   list is every row of g_viv_t1, and its length is checked against the table.
void test_vivarium_t1_narrows_linux_widths(void) {
    static const struct { u64 nr; u8 u32w, s32w; const char *what; } rows[] = {
        { VIV_LINUX_READ,       0x1, 0,   "read" },
        { VIV_LINUX_WRITE,      0x1, 0,   "write" },
        { VIV_LINUX_CLOSE,      0x1, 0,   "close" },
        { VIV_LINUX_LSEEK,      0x5, 0,   "lseek" },
        { VIV_LINUX_PREAD64,    0x1, 0,   "pread64" },
        { VIV_LINUX_PWRITE64,   0x1, 0,   "pwrite64" },
        { VIV_LINUX_GETPGID,    0,   0x1, "getpgid" },
        { VIV_LINUX_GETSID,     0,   0x1, "getsid" },
        { VIV_LINUX_EXIT_GROUP, 0,   0x1, "exit_group" },
        { VIV_LINUX_EXIT,       0,   0,   "exit" },
        { VIV_LINUX_GETPID,     0,   0,   "getpid" },
    };
    TEST_EXPECT_EQ((u64)(sizeof rows / sizeof rows[0]), (u64)vivarium_t1_count_for_test(),
                   "the list names every T1 row: a new row joins it");
    for (u32 r = 0; r < sizeof rows / sizeof rows[0]; r++) {
        u64 args[VIV_NARGS];
        struct viv_call out;
        // Junk above every low half, and bit 31 set in it, so a zero-extension
        // and a sign-extension give different words.
        for (u32 i = 0; i < VIV_NARGS; i++) args[i] = 0xA5A5000000000000ull | (0x80001000u + i);
        TEST_EXPECT_EQ((int)vivarium_translate(rows[r].nr, args, &out), (int)VIV_TRANSLATED,
                       rows[r].what);
        for (u32 i = 0; i < VIV_NARGS; i++) {
            u64 want = args[i];
            if (rows[r].u32w & (1u << i))      want = (u64)(u32)args[i];
            else if (rows[r].s32w & (1u << i)) want = (u64)(s64)(s32)(u32)args[i];
            TEST_EXPECT_EQ(out.args[i], want, rows[r].what);
        }
    }
}

static s64 viv_shell_call(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3) {
    struct exception_context c;
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = nr;
    c.regs[0] = a0; c.regs[1] = a1; c.regs[2] = a2; c.regs[3] = a3;
    bool native = viv_linux_dispatch_for_test(&c, kproc());
    current_thread()->note_interruptible = false;   // syscall_dispatch's job on the way out
    return native ? (s64)0x7fffffffffffffffll : (s64)c.regs[0];
}

// Vote 115: Linux maps /dev/zero as anonymous memory, so the phenotype serves a
// /dev/zero descriptor exactly as it serves MAP_ANONYMOUS: read-write (an arm a
// file never reaches) and read-only (the file arm, which refuses every Dev but
// dev9p and devramfs). The control, one variable away: the same calls on
// /dev/null, which Linux refuses too.
static s64 viv_mmap_args(struct Proc *p, u64 addr, u64 len, u64 prot, u64 flags,
                         u64 fd, u64 off);

static s64 viv_mmap_call(struct Proc *p, u64 prot, u64 fd) {
    struct exception_context c;
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = VIV_LINUX_MMAP;
    c.regs[1] = PAGE_SIZE;
    c.regs[2] = prot;
    c.regs[3] = VIV_MAP_PRIVATE;
    c.regs[4] = fd;
    bool native = viv_linux_dispatch_for_test(&c, p);
    current_thread()->note_interruptible = false;
    return native ? (s64)0x7fffffffffffffffll : (s64)c.regs[0];
}

// The anonymous reserve mints a lazy Burrow, at the prot the call asked for.
static bool viv_anon_at(struct Proc *p, s64 va, u32 prot) {
    if (va <= 0 || ((u64)va & (PAGE_SIZE - 1))) return false;
    if ((u64)va < EXEC_USER_BURROW_BASE || (u64)va >= EXEC_USER_BURROW_TOP) return false;
    struct Vma *v = vma_lookup(p, (u64)va);
    return v && v->burrow && v->burrow->type == BURROW_TYPE_ANON_LAZY && v->prot == prot;
}

// Votes 117 + 119: a shared anonymous mint at `prot` under an RW ceiling, paid
// by the space that made it.
static bool viv_shared_at(struct Proc *p, s64 va, u32 prot) {
    if (va <= 0 || ((u64)va & (PAGE_SIZE - 1))) return false;
    struct Vma *v = vma_lookup(p, (u64)va);
    return v && v->burrow && v->burrow->type == BURROW_TYPE_ANON_SHARED &&
           v->prot == prot && vma_prot_max(v) == VMA_PROT_RW &&
           vma_pays(v) && burrow_payer_for_test(v->burrow) == p->as;
}

static hidx_t viv_opath_handle(struct Proc *p, struct Dev *d) {
    struct Spoor *sp = d->attach("");
    if (!sp) return -1;
    sp->flag |= CWALKONLY;
    return handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, sp);
}

void test_vivarium_mmap_dev_zero_is_anonymous(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t zfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, devzero.attach(""));
    hidx_t nfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, devnull.attach(""));
    hidx_t wfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_WRITE, devzero.attach(""));
    hidx_t ofd = viv_opath_handle(p, &devzero);
    s64 zrw = -1, zro = -1, nrw = 0, nro = 0, wro = 0, oro = 0, zhuge = 0;
    bool zrw_anon = false, zro_anon = false;
    if (zfd >= 0 && nfd >= 0 && wfd >= 0 && ofd >= 0) {
        zrw = viv_mmap_call(p, VIV_PROT_READ | VIV_PROT_WRITE, (u64)zfd);
        zro = viv_mmap_call(p, VIV_PROT_READ, (u64)zfd);
        nrw = viv_mmap_call(p, VIV_PROT_READ | VIV_PROT_WRITE, (u64)nfd);
        nro = viv_mmap_call(p, VIV_PROT_READ, (u64)nfd);
        wro = viv_mmap_call(p, VIV_PROT_READ, (u64)wfd);
        oro = viv_mmap_call(p, VIV_PROT_READ, (u64)ofd);
        zhuge = viv_mmap_args(p, 0, PAGE_SIZE, VIV_PROT_READ | VIV_PROT_WRITE,
                              VIV_MAP_PRIVATE | VIV_MAP_HUGETLB, (u64)zfd, 0);
        zrw_anon = viv_anon_at(p, zrw, (u32)(VMA_PROT_READ | VMA_PROT_WRITE));
        zro_anon = viv_anon_at(p, zro, (u32)VMA_PROT_READ);
    }
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(zfd >= 0 && nfd >= 0 && wfd >= 0 && ofd >= 0, "handle_alloc");
    TEST_ASSERT(zrw_anon, "a read-write private map of /dev/zero is anonymous memory, RW");
    TEST_ASSERT(zro_anon, "a read-only one is too, R");
    TEST_EXPECT_EQ(nrw, -(s64)T_E_NOSYS, "control: /dev/null read-write is in no arm's domain");
    TEST_EXPECT_EQ(nro, -(s64)T_E_NODEV, "control: /dev/null read-only is refused by the file arm");
    // Only a descriptor a file mapping would accept is rewritten (round 32 F3).
    TEST_EXPECT_EQ(wro, -(s64)T_E_ACCES, "a write-only /dev/zero: EACCES, as Linux");
    TEST_EXPECT_EQ(oro, -(s64)T_E_BADF, "an O_PATH /dev/zero: EBADF, as Linux");
    TEST_EXPECT_EQ(zhuge, -(s64)T_E_INVAL, "MAP_HUGETLB through /dev/zero (not hugetlbfs): EINVAL, as Linux (zrw is the control)");
}

// Both mapping cores judge the descriptor as Linux's mmap does: one naming
// nothing or opened O_PATH is EBADF, one not open for reading EACCES. The
// readable control reaches the next gate (devzero backs no mapping: ENODEV),
// so each refusal above is the descriptor check's own.
void test_vivarium_mmap_descriptor_errnos(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t rfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, devzero.attach(""));
    hidx_t wfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_WRITE, devzero.attach(""));
    hidx_t ofd = viv_opath_handle(p, &devzero);
    const u64 fixed = EXEC_USER_BURROW_BASE + 0x200000ull;
    const u64 none  = (u64)HANDLE_TEST_LIMIT - 1u;
    s64 m[4] = {0, 0, 0, 0}, f[4] = {0, 0, 0, 0};
    struct Handle probe;
    bool empty = handle_get(p, (hidx_t)none, &probe) < 0;
    if (!empty) handle_put(&probe);
    bool ok = rfd >= 0 && wfd >= 0 && ofd >= 0 && empty;
    if (ok) {
        const u64 fds[4] = { none, (u64)wfd, (u64)ofd, (u64)rfd };
        for (int i = 0; i < 4; i++) {
            m[i] = sys_mmap_file_for_proc(p, fds[i], PAGE_SIZE, false, 0);
            f[i] = sys_mmap_fixed_file_for_proc(p, fixed, fds[i], PAGE_SIZE,
                                                (u32)VIV_PROT_READ, 0);
        }
    }
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(ok, "handles, and an empty slot");
    TEST_EXPECT_EQ(m[0], -(s64)T_E_BADF,  "a descriptor naming nothing: EBADF");
    TEST_EXPECT_EQ(f[0], -(s64)T_E_BADF,  "MAP_FIXED: EBADF");
    TEST_EXPECT_EQ(m[1], -(s64)T_E_ACCES, "not open for reading: EACCES");
    TEST_EXPECT_EQ(f[1], -(s64)T_E_ACCES, "MAP_FIXED: EACCES");
    TEST_EXPECT_EQ(m[2], -(s64)T_E_BADF,  "O_PATH: EBADF");
    TEST_EXPECT_EQ(f[2], -(s64)T_E_BADF,  "MAP_FIXED: EBADF");
    TEST_EXPECT_EQ(m[3], -(s64)T_E_NODEV, "control: a readable one passes to the opt-in floor");
    TEST_EXPECT_EQ(f[3], -(s64)T_E_NODEV, "MAP_FIXED control: the same floor");
}

static s64 viv_mmap_args(struct Proc *p, u64 addr, u64 len, u64 prot, u64 flags,
                         u64 fd, u64 off) {
    struct exception_context c;
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = VIV_LINUX_MMAP;
    c.regs[0] = addr; c.regs[1] = len; c.regs[2] = prot;
    c.regs[3] = flags; c.regs[4] = fd; c.regs[5] = off;
    bool native = viv_linux_dispatch_for_test(&c, p);
    current_thread()->note_interruptible = false;
    return native ? (s64)0x7fffffffffffffffll : (s64)c.regs[0];
}

// Votes 117 + 119 (VIVARIUM 6.21): MAP_SHARED|MAP_ANONYMOUS mints shared
// anonymous memory at the asked prot under an RW ceiling, paid by the caller,
// MAP_FIXED too; the private call one variable away mints private memory.
// Linux's anonymous switch knows shared, droppable and private: shared-validate
// and no type at all are EINVAL (ENOMEM past the window first); droppable, which
// Linux serves, declines here, as PROT_EXEC does.
void test_vivarium_mmap_shared_anon(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u64 R = VIV_PROT_READ, RW = VIV_PROT_READ | VIV_PROT_WRITE, ANY = (u64)(u32)-1;
    const u64 SH = VIV_MAP_SHARED | VIV_MAP_ANONYMOUS;
    const u64 SV = VIV_MAP_SHARED_VALIDATE | VIV_MAP_ANONYMOUS;
    const u64 fixed = EXEC_USER_BURROW_BASE + 0x400000ull;
    const u32 VRW = (u32)(VMA_PROT_READ | VMA_PROT_WRITE);
    bool rw = viv_shared_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW, SH, ANY, 0), VRW);
    bool ro = viv_shared_at(p, viv_mmap_args(p, 0, PAGE_SIZE, R, SH, ANY, 0), (u32)VMA_PROT_READ);
    bool none = viv_shared_at(p, viv_mmap_args(p, 0, PAGE_SIZE, 0, SH, ANY, 0), 0);
    s64 fx = viv_mmap_args(p, fixed, PAGE_SIZE, RW, SH | VIV_MAP_FIXED, ANY, 0);
    bool fxs = fx == (s64)fixed && viv_shared_at(p, fx, VRW);
    bool priv = viv_anon_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW,
                                             VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS, ANY, 0), VRW);
    // A shared call never extends a neighbour: a private call placed beside a
    // private mapping is served from that mapping's Burrow (the premise), and a
    // shared call placed beside the same mapping mints its own.
    s64 pa = viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS, ANY, 0);
    s64 pb = viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS, ANY, 0);
    s64 sc = viv_mmap_args(p, 0, PAGE_SIZE, RW, SH, ANY, 0);
    struct Vma *vpa = pa > 0 ? vma_lookup(p, (u64)pa) : NULL;
    struct Vma *vpb = pb > 0 ? vma_lookup(p, (u64)pb) : NULL;
    bool merged = vpa && vpb && pb == pa + (s64)PAGE_SIZE && vpa->burrow == vpb->burrow;
    bool beside = sc == pb + (s64)PAGE_SIZE && viv_shared_at(p, sc, VRW);
    s64 sv     = viv_mmap_args(p, 0, PAGE_SIZE, RW, SV, ANY, 0);
    s64 svbig  = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, RW, SV, ANY, 0);
    s64 notype = viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_ANONYMOUS, ANY, 0);
    s64 big    = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, RW, SH, ANY, 0);
    s64 zero   = viv_mmap_args(p, 0, 0, RW, SH, ANY, 0);
    s64 ex     = viv_mmap_args(p, 0, PAGE_SIZE, R | VIV_PROT_EXEC, SH, ANY, 0);
    s64 dropc  = viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_DROPPABLE | VIV_MAP_ANONYMOUS, ANY, 0);
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(rw,   "MAP_SHARED|MAP_ANONYMOUS RW: shared memory, RW, RW ceiling, the caller pays");
    TEST_ASSERT(ro,   "PROT_READ: shared, R, under the RW ceiling");
    TEST_ASSERT(none, "PROT_NONE: shared, minted at none");
    TEST_ASSERT(fxs,  "MAP_FIXED: the fixed overlay mints shared memory at the address");
    TEST_ASSERT(priv, "control: the private call mints private memory");
    TEST_ASSERT(merged, "control: a private call beside a private mapping is served from its Burrow");
    TEST_ASSERT(beside, "a shared call beside the same mapping mints its own shared memory");
    TEST_EXPECT_EQ(sv, -(s64)T_E_INVAL, "MAP_SHARED_VALIDATE|MAP_ANONYMOUS: EINVAL");
    TEST_EXPECT_EQ(svbig, -(s64)T_E_NOMEM, "past the window first: ENOMEM");
    TEST_EXPECT_EQ(notype, -(s64)T_E_INVAL, "an anonymous call with no map type: EINVAL");
    TEST_EXPECT_EQ(big, -(s64)T_E_NOMEM, "the shared mint's length rule: ENOMEM past the window");
    TEST_EXPECT_EQ(zero, -(s64)T_E_INVAL, "and EINVAL for 0");
    TEST_EXPECT_EQ(ex, -(s64)T_E_NOSYS, "PROT_EXEC declines");
    TEST_EXPECT_EQ(dropc, -(s64)T_E_NOSYS, "MAP_DROPPABLE|MAP_ANONYMOUS, a type Linux serves: declined");
}

// Votes 117 + 119 (VIVARIUM 6.21): a shared /dev/zero map is shared anonymous
// memory through a descriptor open for writing (MAP_SHARED and
// MAP_SHARED_VALIDATE alike); through one that is not it is EACCES when it asks
// PROT_WRITE, and otherwise a private map whose ceiling is READ, which a
// protect cannot raise. A write-only descriptor is EACCES either way
// (FMODE_READ). The control: a private map of the read-only descriptor may
// write, as Linux's private /dev/zero may.
void test_vivarium_mmap_shared_dev_zero(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t rwfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, devzero.attach(""));
    hidx_t rofd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, devzero.attach(""));
    hidx_t wofd = handle_alloc(p, KOBJ_SPOOR, RIGHT_WRITE, devzero.attach(""));
    const u64 R = VIV_PROT_READ, RW = VIV_PROT_READ | VIV_PROT_WRITE;
    const u64 fixed = EXEC_USER_BURROW_BASE + 0x400000ull;
    const u32 VRW = (u32)(VMA_PROT_READ | VMA_PROT_WRITE);
    bool ok = rwfd >= 0 && rofd >= 0 && wofd >= 0;
    bool s_rw = false, sv_rw = false, fx_rw = false, ro_priv = false, priv_rw = false;
    s64 ro_w = 0, raise = 0, wo_r = 0, wo_w = 0, notype = 0, big_w = 0, big_t = 0, q_raise = 0;
    bool q_merged = false, q_own = false;
    if (ok) {
        s_rw  = viv_shared_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_SHARED, (u64)rwfd, 0), VRW);
        sv_rw = viv_shared_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_SHARED_VALIDATE,
                                               (u64)rwfd, 0), VRW);
        s64 f = viv_mmap_args(p, fixed, PAGE_SIZE, RW, VIV_MAP_SHARED | VIV_MAP_FIXED, (u64)rwfd, 0);
        fx_rw = f == (s64)fixed && viv_shared_at(p, f, VRW);
        ro_w  = viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_SHARED, (u64)rofd, 0);
        s64 r = viv_mmap_args(p, 0, PAGE_SIZE, R, VIV_MAP_SHARED, (u64)rofd, 0);
        struct Vma *v = r > 0 ? vma_lookup(p, (u64)r) : NULL;
        ro_priv = v && v->burrow && v->burrow->type == BURROW_TYPE_ANON_LAZY &&
                  v->prot == (u32)VMA_PROT_READ && vma_prot_max(v) == (u32)VMA_PROT_READ;
        raise = r > 0 ? sys_burrow_protect_for_proc(p, (u64)r, PAGE_SIZE,
                                                    BURROW_PROT_READ | BURROW_PROT_WRITE, 0) : 0;
        priv_rw = viv_anon_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_PRIVATE, (u64)rofd, 0), VRW);
        wo_r   = viv_mmap_args(p, 0, PAGE_SIZE, R, VIV_MAP_SHARED, (u64)wofd, 0);
        wo_w   = viv_mmap_args(p, 0, PAGE_SIZE, RW, VIV_MAP_SHARED, (u64)wofd, 0);
        notype = viv_mmap_args(p, 0, PAGE_SIZE, R, 0, (u64)rofd, 0);
        // The window first, as get_unmapped_area answers before the file
        // switch: two of the refusals above, past the window, are ENOMEM.
        big_w  = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, RW, VIV_MAP_SHARED,
                               (u64)rofd, 0);
        big_t  = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, R, 0, (u64)rofd, 0);
        // The read-ceilinged map never extends a neighbour: a private PROT_READ
        // call beside a private PROT_READ mapping is served from its Burrow (the
        // premise), and the read-only shared map beside the same mapping mints
        // its own, ceiling READ, which a protect cannot raise.
        const u64 PA = VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS, NOFD = (u64)(u32)-1;
        s64 qa = viv_mmap_args(p, 0, PAGE_SIZE, R, PA, NOFD, 0);
        s64 qb = viv_mmap_args(p, 0, PAGE_SIZE, R, PA, NOFD, 0);
        s64 qc = viv_mmap_args(p, 0, PAGE_SIZE, R, VIV_MAP_SHARED, (u64)rofd, 0);
        struct Vma *vqa = qa > 0 ? vma_lookup(p, (u64)qa) : NULL;
        struct Vma *vqb = qb > 0 ? vma_lookup(p, (u64)qb) : NULL;
        struct Vma *vqc = qc > 0 ? vma_lookup(p, (u64)qc) : NULL;
        q_merged = vqa && vqb && qb == qa + (s64)PAGE_SIZE && vqa->burrow == vqb->burrow;
        q_own    = vqb && vqc && qc == qb + (s64)PAGE_SIZE && vqc->burrow != vqb->burrow &&
                   vma_prot_max(vqc) == (u32)VMA_PROT_READ;
        q_raise  = qc > 0 ? sys_burrow_protect_for_proc(p, (u64)qc, PAGE_SIZE,
                                                       BURROW_PROT_READ | BURROW_PROT_WRITE, 0) : 0;
    }
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(ok, "handle_alloc");
    TEST_ASSERT(s_rw,  "MAP_SHARED of /dev/zero open for writing: shared anonymous memory");
    TEST_ASSERT(sv_rw, "MAP_SHARED_VALIDATE: the same");
    TEST_ASSERT(fx_rw, "MAP_FIXED: the same, at the address");
    TEST_EXPECT_EQ(ro_w, -(s64)T_E_ACCES, "not open for writing, PROT_WRITE asked: EACCES");
    TEST_ASSERT(ro_priv, "not open for writing, no PROT_WRITE: private, ceiling READ");
    TEST_EXPECT_EQ(raise, -(s64)T_E_ACCES, "and a protect cannot make it writable");
    TEST_ASSERT(priv_rw, "control: a private map of the read-only descriptor may write");
    TEST_EXPECT_EQ(wo_r, -(s64)T_E_ACCES, "write-only, no PROT_WRITE: EACCES (FMODE_READ)");
    TEST_EXPECT_EQ(wo_w, -(s64)T_E_ACCES, "write-only, PROT_WRITE: EACCES");
    TEST_EXPECT_EQ(notype, -(s64)T_E_INVAL, "no map type: EINVAL, before the access mode");
    TEST_EXPECT_EQ(big_w, -(s64)T_E_NOMEM, "the EACCES call past the window: ENOMEM first");
    TEST_EXPECT_EQ(big_t, -(s64)T_E_NOMEM, "the typeless call past the window: ENOMEM first");
    TEST_ASSERT(q_merged, "control: a private R call beside a private R mapping is served from its Burrow");
    TEST_ASSERT(q_own, "the read-only shared map beside the same mapping mints its own, ceiling READ");
    TEST_EXPECT_EQ(q_raise, -(s64)T_E_ACCES, "and a protect cannot make it writable");
}

// The phenotype judges an mmap in Linux's order -- arm64 sys_mmap's offset
// check, fget, ksys_mmap_pgoff's MAP_HUGETLB test, then do_mmap's length,
// window, map type and access mode -- and an anonymous call reads neither fd nor
// offset. Each refusal is paired with a
// call one step later in that order, which answers the next step's errno.
void test_vivarium_mmap_order_is_linux(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t rfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, devnull.attach(""));
    hidx_t wfd = handle_alloc(p, KOBJ_SPOOR, RIGHT_WRITE, devnull.attach(""));
    hidx_t ofd = viv_opath_handle(p, &devnull);
    const u64 none  = (u64)HANDLE_TEST_LIMIT - 1u;
    const u64 fixed = EXEC_USER_BURROW_BASE + 0x200000ull;
    const u64 R     = VIV_PROT_READ;
    const u64 RW    = VIV_PROT_READ | VIV_PROT_WRITE;
    const u64 PRIV  = VIV_MAP_PRIVATE;
    const u64 FIX   = VIV_MAP_PRIVATE | VIV_MAP_FIXED;
    const u64 ANON  = VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS;
    const u32 VRW   = (u32)(VMA_PROT_READ | VMA_PROT_WRITE);
    struct Handle probe;
    bool empty = handle_get(p, (hidx_t)none, &probe) < 0;
    if (!empty) handle_put(&probe);
    bool ok = rfd >= 0 && wfd >= 0 && ofd >= 0 && empty;
    s64 r[23];
    for (int i = 0; i < 23; i++) r[i] = 0;
    bool anon_fd = false, anon_dead = false, anon_canon = false;
    if (ok) {
        r[0]  = viv_mmap_args(p, 0, PAGE_SIZE, R, PRIV, none, 0x10);
        r[1]  = viv_mmap_args(p, 0, PAGE_SIZE, R, ANON, (u64)(u32)-1, 0x10);
        r[2]  = viv_mmap_args(p, 0, 0, R, PRIV, none, 0);
        r[3]  = viv_mmap_args(p, 0, 0, R, PRIV, (u64)rfd, 0);
        r[4]  = sys_mmap_file_for_proc(p, none, 0, false, 0);
        anon_fd    = viv_anon_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW, ANON, (u64)rfd, 0), VRW);
        anon_dead  = viv_anon_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW, ANON, none, PAGE_SIZE), VRW);
        anon_canon = viv_anon_at(p, viv_mmap_args(p, 0, PAGE_SIZE, RW, ANON, (u64)(u32)-1, 0), VRW);
        r[5]  = viv_mmap_args(p, 0, PAGE_SIZE, RW, PRIV, (u64)wfd, 0);
        r[6]  = viv_mmap_args(p, 0, PAGE_SIZE, RW, PRIV, (u64)ofd, 0);
        r[7]  = viv_mmap_args(p, 0, PAGE_SIZE, RW, PRIV, (u64)rfd, 0);
        r[8]  = viv_mmap_args(p, 0, (u64)BURROW_ATTACH_MAX + PAGE_SIZE, R, PRIV, (u64)wfd, 0);
        r[9]  = viv_mmap_args(p, 0, PAGE_SIZE, R, PRIV, (u64)wfd, 0);
        r[10] = viv_mmap_args(p, fixed, BURROW_RESERVE_MAX + PAGE_SIZE, R, FIX, (u64)wfd, 0);
        r[11] = viv_mmap_args(p, fixed, PAGE_SIZE, R, FIX, (u64)wfd, 0);
        r[12] = viv_mmap_args(p, 0, PAGE_SIZE, R, PRIV, (u64)rfd, 0);
        r[13] = viv_mmap_args(p, 0, PAGE_SIZE, R, 0, (u64)wfd, 0);
        r[14] = viv_mmap_args(p, 0, PAGE_SIZE, R, VIV_MAP_SHARED, (u64)wfd, 0);
        r[15] = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, RW, PRIV, (u64)wfd, 0);
        r[16] = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, RW, PRIV, (u64)rfd, 0);
        r[17] = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, R, 0, (u64)wfd, 0);
        r[18] = viv_mmap_args(p, 0, (u64)BURROW_ATTACH_MAX + PAGE_SIZE, RW, PRIV, (u64)wfd, 0);
        r[19] = viv_mmap_args(p, 0, BURROW_RESERVE_MAX, RW, PRIV, (u64)wfd, 0);
        r[20] = viv_mmap_args(p, 0, PAGE_SIZE, R, PRIV | VIV_MAP_HUGETLB, (u64)wfd, 0);
        r[21] = viv_mmap_args(p, 0, BURROW_RESERVE_MAX + PAGE_SIZE, RW, PRIV | VIV_MAP_HUGETLB, (u64)wfd, 0);
        r[22] = viv_mmap_args(p, 0, PAGE_SIZE, R, PRIV | VIV_MAP_HUGETLB, none, 0);
    }
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(ok, "handles, and an empty slot");
    TEST_EXPECT_EQ(r[0], -(s64)T_E_INVAL, "an unaligned offset is refused before the descriptor");
    TEST_EXPECT_EQ(r[1], -(s64)T_E_INVAL, "and on an anonymous call too");
    TEST_EXPECT_EQ(r[2], -(s64)T_E_BADF,  "the descriptor is judged before the length: EBADF");
    TEST_EXPECT_EQ(r[3], -(s64)T_E_INVAL, "control: a live descriptor reaches the length: EINVAL");
    TEST_EXPECT_EQ(r[4], -(s64)T_E_INVAL, "the native door keeps its own order: the length first");
    TEST_ASSERT(anon_fd,    "MAP_ANONYMOUS ignores a live descriptor");
    TEST_ASSERT(anon_dead,  "and a dead one, and a nonzero offset");
    TEST_ASSERT(anon_canon, "control: the canonical anonymous call");
    TEST_EXPECT_EQ(r[5], -(s64)T_E_ACCES, "a shape no arm serves still refuses a write-only descriptor: EACCES");
    TEST_EXPECT_EQ(r[6], -(s64)T_E_BADF,  "and an O_PATH one: EBADF");
    TEST_EXPECT_EQ(r[7], -(s64)T_E_NOSYS, "control: a readable one is declined");
    TEST_EXPECT_EQ(r[8], -(s64)T_E_NOMEM, "the file arm's window is judged before the access mode");
    TEST_EXPECT_EQ(r[9], -(s64)T_E_ACCES, "control: within the window, the access mode: EACCES");
    TEST_EXPECT_EQ(r[10], -(s64)T_E_NOMEM, "the fixed arm's window is judged before the access mode");
    TEST_EXPECT_EQ(r[11], -(s64)T_E_ACCES, "control: within it, EACCES");
    TEST_EXPECT_EQ(r[12], -(s64)T_E_NODEV, "control: a readable descriptor passes to the opt-in floor");
    TEST_EXPECT_EQ(r[13], -(s64)T_E_INVAL, "no map type is EINVAL, before the access mode");
    TEST_EXPECT_EQ(r[14], -(s64)T_E_ACCES, "control: a served type with the same descriptor reaches it: EACCES");
    TEST_EXPECT_EQ(r[15], -(s64)T_E_NOMEM, "a shape no arm serves, past the window: ENOMEM before EACCES (r[5])");
    TEST_EXPECT_EQ(r[16], -(s64)T_E_NOMEM, "and before declining a readable descriptor (r[7])");
    TEST_EXPECT_EQ(r[17], -(s64)T_E_NOMEM, "and before the map type (r[13])");
    TEST_EXPECT_EQ(r[18], -(s64)T_E_ACCES, "the window is not the file arm's bound: past it, still EACCES");
    TEST_EXPECT_EQ(r[19], -(s64)T_E_ACCES, "and a length of exactly the window fits: EACCES");
    TEST_EXPECT_EQ(r[20], -(s64)T_E_INVAL, "MAP_HUGETLB through a file is EINVAL before the access mode (r[9])");
    TEST_EXPECT_EQ(r[21], -(s64)T_E_INVAL, "and before the window (r[15])");
    TEST_EXPECT_EQ(r[22], -(s64)T_E_BADF,  "but after the descriptor: EBADF");
}

// A T2 shell narrows its own words by its own Linux prototype. readlinkat's
// bufsiz is an int: Linux refuses one that is not positive before it reads the
// path, and a high half it never sees cannot widen the copy. getrandom's flags
// is an unsigned int: a high half Linux drops must not reach the native
// handler, which refuses one.
void test_vivarium_t2_shells_narrow_linux_widths(void) {
    const u64 at_fdcwd = (u64)(s64)VIV_AT_FDCWD, bad_path = 0x10;
    s64 neg  = viv_shell_call(VIV_LINUX_READLINKAT, at_fdcwd, bad_path, 0x20, (u64)-1ll);
    s64 zero = viv_shell_call(VIV_LINUX_READLINKAT, at_fdcwd, bad_path, 0x20, 0);
    s64 junk = viv_shell_call(VIV_LINUX_READLINKAT, at_fdcwd, bad_path, 0x20,
                              0xFFFFFFFF00000010ull);
    s64 rnd0 = viv_shell_call(VIV_LINUX_GETRANDOM, 0, 0, 0, 0);
    s64 rndw = viv_shell_call(VIV_LINUX_GETRANDOM, 0, 0, 1ull << 32, 0);
    // writev/readv take the fd as fdget_pos's unsigned int. A zero-count call
    // still looks the fd up (a dead one answers EBADF), so the narrow call is
    // the control and the wide one must answer the same.
    hidx_t rd = -1, wr = -1;
    int pipe_rc = sys_pipe_for_proc(kproc(), &rd, &wr);
    s64 wv  = viv_shell_call(VIV_LINUX_WRITEV, (u64)wr, 0, 0, 0);
    s64 wvw = viv_shell_call(VIV_LINUX_WRITEV, (1ull << 32) | (u64)wr, 0, 0, 0);
    s64 rv  = viv_shell_call(VIV_LINUX_READV, (u64)rd, 0, 0, 0);
    s64 rvw = viv_shell_call(VIV_LINUX_READV, (1ull << 32) | (u64)rd, 0, 0, 0);
    if (pipe_rc == 0) { (void)handle_close(kproc(), rd); (void)handle_close(kproc(), wr); }

    TEST_EXPECT_EQ(neg, -(s64)T_E_INVAL, "readlinkat: a negative bufsiz is refused before the path");
    TEST_EXPECT_EQ(zero, -(s64)T_E_INVAL, "readlinkat: a zero bufsiz is refused");
    TEST_EXPECT_EQ(junk, -(s64)T_E_FAULT,
                   "readlinkat: junk over a positive low half reaches the path read");
    TEST_EXPECT_EQ(rnd0, (s64)0, "getrandom: an empty request answers 0");
    TEST_EXPECT_EQ(rndw, rnd0, "getrandom: a high half in flags is Linux's to drop");
    TEST_ASSERT(pipe_rc == 0, "fixture: a pipe in the dispatching Proc");
    TEST_EXPECT_EQ(wv, (s64)0, "writev: a zero-count call on a live fd answers 0");
    TEST_EXPECT_EQ(wvw, wv, "writev: a high half on the fd is Linux's to drop");
    TEST_EXPECT_EQ(rv, (s64)0, "readv: a zero-count call on a live fd answers 0");
    TEST_EXPECT_EQ(rvw, rv, "readv: a high half on the fd is Linux's to drop");
}

// A renumbered (T1) call hands back every register but x0 as the guest left it,
// as Linux does (ret_to_user restores pt_regs); musl's syscall asm declares x8
// and x1-x5 inputs, so a compiler may reuse them after the svc. Before the
// restore the guest's x8 came back as the native number -- getpid's 72 is
// Linux's pselect6 -- and a narrowed word came back narrowed. And Linux reads
// x8 as an int, so a number with junk above bit 31 is the call its low half
// names. Run in a child Proc that turns itself into a Linux guest, through the
// real dispatch.
#define VIV_REGS_JUNK 0xA5A5000000000000ull
static void viv_t1_regs_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    self->phenotype = PHENO_LINUX;
    u32 bad = 0;

    struct exception_context c;
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = (1ull << 32) | VIV_LINUX_GETPID;
    for (u32 i = 1; i < VIV_NARGS; i++) c.regs[i] = VIV_REGS_JUNK | i;
    TEST_SYSCALL_DISPATCH(&c);
    if (c.regs[0] != (u64)self->pid)                    bad |= 1u << 0;
    if (c.regs[8] != ((1ull << 32) | VIV_LINUX_GETPID)) bad |= 1u << 1;
    for (u32 i = 1; i < VIV_NARGS; i++)
        if (c.regs[i] != (VIV_REGS_JUNK | i))           bad |= 1u << 2;

    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = VIV_LINUX_LSEEK;
    c.regs[0] = 0x7ffff000u;                            // no such fd
    c.regs[1] = 0;
    c.regs[2] = VIV_REGS_JUNK | 0u;                     // SEEK_SET under junk
    TEST_SYSCALL_DISPATCH(&c);
    if (c.regs[0] != (u64)-(s64)T_E_BADF)               bad |= 1u << 3;
    if (c.regs[2] != (VIV_REGS_JUNK | 0u))              bad |= 1u << 4;
    if (c.regs[8] != VIV_LINUX_LSEEK)                   bad |= 1u << 5;

    self->phenotype = PHENO_NATIVE;
    if (bad) {
        uart_puts("    viv_t1_regs_child: failed checks mask ");
        uart_puthex64(bad);
        uart_puts("\n");
    }
    exits(bad ? "fail" : "ok");
}

void test_vivarium_t1_keeps_guest_registers(void) {
    int pid = rfork(RFPROC, viv_t1_regs_child, NULL);
    TEST_ASSERT(pid > 0, "rfork for the Linux-guest child");
    int status = -1;
    int reaped = wait_pid(&status);
    TEST_EXPECT_EQ(reaped, pid, "wait_pid returned the child");
    TEST_EXPECT_EQ(status, 0,
        "a T1 call returns the guest's x1-x5 and x8 untouched, and reads x8 by its low half");
}

// The rejections are DECISIONS, not gaps, so they are asserted by name. If a
// future change promotes one to a table row, this test fails and forces the
// promotion to be deliberate rather than incidental.
void test_vivarium_rejects_are_deliberate(void) {
    // Linux 129-131 share numbers with the native descriptor calls. A TIER2
    // verdict is consumed by viv_linux_dispatch before the native switch;
    // TRANSLATED is the one verdict that would hand the frame to a handle op.
    u64 mutation_args[VIV_NARGS] = {1, 1, 1, 0, 0, 0};
    struct viv_call mutation_out = {0};
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_KILL, mutation_args, &mutation_out),
                   (int)VIV_TIER2, "Linux kill is the kill shell, never HANDLE_FLAGS_GET");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_TKILL, mutation_args, &mutation_out),
                   (int)VIV_TIER2, "Linux tkill is the kill shell, never HANDLE_FLAGS_SET");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_TGKILL, mutation_args, &mutation_out),
                   (int)VIV_TIER2, "Linux tgkill is the kill shell, never HANDLE_DUP_TO");

    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    // openat + fstat are TIER-2 since V-2b: admissible, but not by renumber, so
    // vivarium_translate classifies them and leaves the work to the named
    // translator. `out` must stay untouched -- a T2 verdict is not a dispatch.
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_OPENAT, args, &out),
                   (int)VIV_TIER2, "openat is T2 (path len + O_* + AT_FDCWD)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_FSTAT, args, &out),
                   (int)VIV_TIER2, "fstat is T2 (88B t_stat -> 128B stat)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_NEWFSTATAT, args, &out),
                   (int)VIV_TIER2, "newfstatat is T2 (V-2c; SYS_STAT + the conversion)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // mmap + munmap are TIER-2 since V-2d. V-2a rejected both on facts that
    // still hold; what changed is what FORWARD COSTS -- §4.1 defers V-3, so a
    // decline is now ENOSYS rather than "the supervisor serves it", and mmap is
    // on musl's critical path. The stated argument domain admits the shape musl
    // sends and declines the rest.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_MMAP, args, &out),
                   (int)VIV_TIER2, "mmap is T2 (V-2d; the anon-private domain)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // pipe2 is T2 since #155. Asserted BY NAME next to its siblings for the
    // reason this whole function exists -- and with one extra job here: pipe2 is
    // an fd-CREATING row, which needs no socktab work at all, whereas the
    // fd-FREEING set two tests over must pay a drop of the entry keyed on the
    // number it frees. These two facts are easy to conflate. This assert and
    // that one, read together, say which side of the line each number is on.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_PIPE2, args, &out),
                   (int)VIV_TIER2, "pipe2 is T2 (#155; flags domain + an int[2] copy-out)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // dup3 is T2 since #157 -- the first fd-FREEING row to be served, and the
    // reason the rule two tests over is now "pay the drop in the arm your
    // refusal structure demands" rather than "extend the close hook".
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_DUP3, args, &out),
                   (int)VIV_TIER2, "dup3 is T2 (#157; aarch64 has no dup2 number)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // statx is the reason newfstatat is not the whole stat story: musl-aarch64
    // defines no __NR_fstatat, so its fstatat.c compiles the 79 path out and
    // issues 291 instead. Go and glibc do use 79. Pinned as a deliberate
    // FORWARD so promoting it later is a decision, not a drive-by.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_STATX, args, &out),
                   (int)VIV_FORWARD, "statx forwards (a mask + a 256B struct, not this shape)");

    // The instructive one. munmap's arguments align 1:1 with SYS_BURROW_DETACH,
    // so it looks like a free RENUMBER -- and it is still not one: burrow_detach
    // refuses a partial detach while Linux permits one AND succeeds on an
    // unmapped range. It is T2, not T1, and this assert is the guard against
    // someone "simplifying" it into the renumber table.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_MUNMAP, args, &out),
                   (int)VIV_TIER2,
                   "munmap is T2, never T1 -- burrow_detach is exact-match only");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // mprotect is TIER2 since B-1a: a translated row over SYS_BURROW_PROTECT,
    // the permission ceiling's one mutation (ARCH 6.5). Until then it was the
    // recorded ENOSYS musl tolerated (mallocng/malloc.c:92 checks `errno !=
    // ENOSYS`), because no prot-mutation syscall existed.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_MPROTECT, args, &out),
                   (int)VIV_TIER2, "mprotect is TIER2 -- SYS_BURROW_PROTECT (B-1a)");

    // madvise is TIER2 since B-1b: the release row over SYS_BURROW_DECOMMIT
    // (ARCH 6.5 "Capacity"), so a Linux allocator's MADV_DONTNEED / MADV_FREE
    // returns pages. Until then it FORWARDed -- an ENOSYS glibc and Go ignore.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_MADVISE, args, &out),
                   (int)VIV_TIER2, "madvise is TIER2 -- SYS_BURROW_DECOMMIT (B-1b)");

    // brk is the one honest ENOSYS: there is no break pointer to move at all, and
    // both musl and glibc fall back to mmap when brk reports unavailable.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_BRK, args, &out),
                   (int)VIV_ENOSYS, "brk is ENOSYS -- no counterpart, libc falls back");

    // sigaltstack is ENOSYS -- and that ENOSYS is now LOAD-BEARING for the bug-2
    // handler-escape detector (VIVARIUM.md 6.23 / notes.c
    // thread_note_handler_escaped): it tells a live handler from a siglongjmp'd
    // escape by comparing sp against the pre-handler sp ON THE SAME STACK, sound
    // only while no handler can run on an alternate one. A _Static_assert at the
    // detector pins the NUMBER (132); this pins the DISPOSITION (a table-row
    // value cannot be _Static_asserted). If a future change serves sigaltstack,
    // this fails and forces 6.23 to be revisited before it lands.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_SIGALTSTACK, args, &out),
                   (int)VIV_ENOSYS,
                   "sigaltstack stays ENOSYS -- load-bearing for the 6.23 escape detector");
    // rt_sigsuspend (133) shares its number with the native SYS_UMASK (M8); its
    // TIER2 row (vote 24) is consumed before the native switch, which keeps a Linux
    // Proc's call from reaching the mask (vivarium.c's per-number pin names this test).
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGSUSPEND, args, &out),
                   (int)VIV_TIER2,
                   "rt_sigsuspend stays T2 -- consumed before native 133, SYS_UMASK");
    // rt_sigaction (134) sits at the number held for corona's
    // SYS_SRV_REGISTRY_NEW; rt_sigprocmask (135) and rt_sigpending (136) share
    // theirs with SYS_READLINK and SYS_LSTAT (vote 2026-10-20). Each row is
    // consumed before the native switch (vivarium.c's per-number pins name
    // this test).
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGACTION, args, &out),
                   (int)VIV_TIER2,
                   "rt_sigaction stays T2 -- answered by its shell, never native 134");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGPROCMASK, args, &out),
                   (int)VIV_TIER2,
                   "rt_sigprocmask stays T2 -- consumed before native 135, SYS_READLINK");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGPENDING, args, &out),
                   (int)VIV_TIER2,
                   "rt_sigpending stays T2 -- consumed before native 136, SYS_LSTAT");
    // rt_sigtimedwait (137) shares its number with SYS_FILE_LOCK (votes 34-35);
    // its TIER2 row (vote 24), consumed before the native switch, keeps a Linux
    // Proc's call from taking a lock.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGTIMEDWAIT, args, &out),
                   (int)VIV_TIER2,
                   "rt_sigtimedwait stays T2 -- consumed before native 137, SYS_FILE_LOCK");

    // VIVARIUM 6.29: the sleep rows. Until them both FORWARDed to ENOSYS, and
    // musl's sleep() and usleep() returned at once.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_NANOSLEEP, args, &out),
                   (int)VIV_TIER2, "nanosleep is T2 (6.29)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_CLOCK_NANOSLEEP, args, &out),
                   (int)VIV_TIER2, "clock_nanosleep is T2 (6.29)");

    // V-5c. ppoll carries the whole poll family on aarch64 (no plain poll(2)),
    // so this is what musl's poll() becomes.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_PPOLL, args, &out),
                   (int)VIV_TIER2, "ppoll is T2 (V-5c; the ready-file fd swap)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // pselect6 is the sibling shape -- three fd_sets rather than a pollfd array.
    // V-5c-1 pinned it as a deliberate FORWARD "so promoting it is a decision
    // rather than a drive-by"; V-5c-2 is that decision, and this line changing
    // is what made it one.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_PSELECT6, args, &out),
                   (int)VIV_TIER2, "pselect6 is T2 (V-5c-2; the fd_set reshape)");

    // THE COLLISION RE-CHECK, made executable. These are the first two rows
    // BELOW the highest native syscall number, so the "above the ceiling"
    // argument that discharged every earlier row does not apply -- 72 is
    // SYS_GETPID and 73 is SYS_GETUID. The safety argument does not rest on
    // there being no collision; it rests on a PHENO_LINUX Proc being unable to
    // reach a native number at all (every number it issues is translated, and
    // an unclassified one is ENOSYS). This assert pins the collision as a KNOWN
    // fact, so a future reader finds it stated rather than discovering it.
    TEST_ASSERT(VIV_LINUX_PSELECT6 == SYS_GETPID,
                "pselect6 collides with SYS_GETPID -- known, and reachable by neither");
    TEST_ASSERT(VIV_LINUX_PPOLL == SYS_GETUID,
                "ppoll collides with SYS_GETUID -- known, and reachable by neither");

    // Vote 13 moved SYS_SRV_REGISTRY_NEW to 134, which lifted the ceiling over
    // the signal family's 128..134 (vivarium.c argues each). rt_sigaction is
    // the one that meets a native number. Its soundness is the arm's reach --
    // the caller's own memory and its own sigtab, argued in vivarium.c -- and
    // these asserts pin only the common case: a WELL-FORMED registry call from
    // a native caller mis-declared as Linux arrives with its flags word, 0, as
    // sigsetsize, and the decision refuses that before anything is written.
    // The control one variable away is the same call at the size musl passes,
    // which is also what a malformed flags-8 call gets: translated.
    TEST_ASSERT(VIV_LINUX_RT_SIGACTION == SYS_SRV_REGISTRY_NEW,
                "rt_sigaction collides with SYS_SRV_REGISTRY_NEW -- known, and reachable by neither");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGPIPE, VIV_SIG_DFL, 0, 0) == VIV_FORWARD,
                "a well-formed registry call (flags 0 as sigsetsize 0) is refused first");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGPIPE, VIV_SIG_DFL, 0, 8) == VIV_TRANSLATED,
                "control: the same call at sigsetsize 8 translates");

    // SYS_POSTNOTE_TID at 138 lifted the ceiling over 135..138 (vivarium.c).
    TEST_ASSERT(VIV_LINUX_RT_SIGQUEUEINFO == SYS_POSTNOTE_TID,
                "rt_sigqueueinfo collides with SYS_POSTNOTE_TID -- known, and reachable by neither");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGPROCMASK, args, &out),
                   (int)VIV_TIER2, "rt_sigprocmask (135) is a TIER2 row");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGPENDING, args, &out),
                   (int)VIV_TIER2, "rt_sigpending (136) is a TIER2 row");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGTIMEDWAIT, args, &out),
                   (int)VIV_TIER2, "rt_sigtimedwait (137) is a TIER2 row");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGQUEUEINFO, args, &out),
                   (int)VIV_ENOSYS, "rt_sigqueueinfo (138) is an ENOSYS row");

    // SYS_ACCOUNT lifted the ceiling over setpriority (vivarium.c). The number has no
    // row, so a Linux Proc takes ENOSYS: the account call is out of its reach.
    TEST_EXPECT_EQ((int)vivarium_translate(SYS_ACCOUNT, args, &out),
                   (int)VIV_FORWARD, "the number SYS_ACCOUNT holds has no Linux row");

    // restart_syscall (128) meets SYS_ICACHE_SYNC_SPACE (asserted in
    // vivarium.c); the other four meet an empty gap (syscall.native_gap_
    // unassigned pins it). Each is consumed before the native switch: its
    // verdict, by name. (sigaltstack, 132, is pinned to ENOSYS above for the
    // 6.23 detector.)
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RESTART_SYSCALL, args, &out),
                   (int)VIV_ENOSYS, "restart_syscall (128) is an ENOSYS row");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_KILL, args, &out),
                   (int)VIV_TIER2, "kill (129) is a TIER2 row (vivarium_kill_decide)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_TKILL, args, &out),
                   (int)VIV_TIER2, "tkill (130) is a TIER2 row (vivarium_kill_decide)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_TGKILL, args, &out),
                   (int)VIV_TIER2, "tgkill (131) is a TIER2 row (vivarium_kill_decide)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_RT_SIGSUSPEND, args, &out),
                   (int)VIV_TIER2, "rt_sigsuspend (133) is a TIER2 row (notes_wait_suspend)");
}

void test_vivarium_unknown_forwards(void) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    // An unclassified call must FORWARD, not ENOSYS. Claiming a syscall does not
    // exist when we merely have not reached it is a lie the guest cannot tell
    // apart from a real one -- it would make a libc take a permanent fallback
    // path for a call the supervisor could have served.
    //
    // This example was `178 /* gettid */` until N-3 classified gettid (a NEW row
    // hollows any old test that used its number as the still-unclassified
    // example) -- so it moves to perf_event_open (241), a real aarch64 syscall
    // Thylacine does not translate and has no plan to.
    TEST_EXPECT_EQ((int)vivarium_translate(241 /* perf_event_open */, args, &out),
                   (int)VIV_FORWARD, "an unclassified number forwards, never ENOSYS");
    TEST_EXPECT_EQ((int)vivarium_translate(0, args, &out),
                   (int)VIV_FORWARD, "Linux 0 (io_setup) is unclassified -> forward");
    // gettid IS classified now (N-3) -- the positive half, so the move above is
    // not a silent weakening: 178 is a TIER2 row, not still-unclassified.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETTID, args, &out),
                   (int)VIV_TIER2, "gettid is classified (N-3) -- no longer a forward");
}

void test_vivarium_git_chunk_rows(void) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    // The git-under-VIVARIUM chunk's seven rows all TRANSLATE (T2), never
    // forward. A missing row would send the number to the supervisor (ENOSYS
    // today) and the corresponding git step would die -- the exact failure each
    // was added to remove.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_FACCESSAT, args, &out),
                   (int)VIV_TIER2, "faccessat is T2 (stat + perm_check)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_CHDIR, args, &out),
                   (int)VIV_TIER2, "chdir is T2 (measure len -> SYS_CHDIR)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_FCHMODAT, args, &out),
                   (int)VIV_TIER2, "fchmodat is T2 (open O_PATH -> wstat)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_READLINKAT, args, &out),
                   (int)VIV_TIER2, "readlinkat is T2 (NOFOLLOW stalk -> .readlink)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETEUID, args, &out),
                   (int)VIV_TIER2, "geteuid is T2 (one-principal twin of getuid)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETEGID, args, &out),
                   (int)VIV_TIER2, "getegid is T2 (one-principal twin of getgid)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETRANDOM, args, &out),
                   (int)VIV_TIER2, "getrandom is T2 (-> SYS_GETRANDOM, CAP-gated)");

    // The sub-ceiling rows (48/49/53/78) owe per-number collision paragraphs;
    // their known native collisions, made executable (the pselect6/ppoll
    // precedent). None is reachable by either side: a PHENO_LINUX Proc cannot
    // issue a native number, and a mis-declared native caller is refused by the
    // AT_FDCWD / damage-envelope arguments in vivarium.h.
    TEST_ASSERT(VIV_LINUX_FACCESSAT == SYS_NOTE_MASK,
                "faccessat(48) collides with SYS_NOTE_MASK -- AT_FDCWD gate refuses it");
    TEST_ASSERT(VIV_LINUX_CHDIR == SYS_SPAWN_FULL_ARGV,
                "chdir(49) collides with SYS_SPAWN_FULL_ARGV -- damage-envelope bound");
    TEST_ASSERT(VIV_LINUX_FCHMODAT == SYS_PIVOT_ROOT,
                "fchmodat(53) collides with SYS_PIVOT_ROOT -- AT_FDCWD gate refuses it");
    TEST_ASSERT(VIV_LINUX_READLINKAT == SYS_PCI_INFO,
                "readlinkat(78) collides with SYS_PCI_INFO -- AT_FDCWD gate refuses it");
}

void test_vivarium_faccessat_gate(void) {
    // The shared AT_FDCWD gate (faccessat/fchmodat/readlinkat all route through
    // vivarium_faccessat_decide). It is BOTH the "only the cwd form is
    // translated" contract AND the native-collision defense: a mis-declared
    // native caller at 48/53/78 supplies a dirfd that is a small non-negative
    // index or a sentinel, never AT_FDCWD (-100), so it FORWARDs to ENOSYS.
    TEST_EXPECT_EQ((int)vivarium_faccessat_decide((u64)(s64)VIV_AT_FDCWD),
                   (int)VIV_TRANSLATED, "AT_FDCWD (sign-extended) translates");
    TEST_EXPECT_EQ((int)vivarium_faccessat_decide((u64)(u32)(s32)VIV_AT_FDCWD),
                   (int)VIV_TRANSLATED, "AT_FDCWD (bare u32) translates");
    TEST_EXPECT_EQ((int)vivarium_faccessat_decide(0),
                   (int)VIV_FORWARD, "dirfd 0 forwards (a real fd is not the cwd form)");
    TEST_EXPECT_EQ((int)vivarium_faccessat_decide(5),
                   (int)VIV_FORWARD, "a small non-negative fd forwards");
    TEST_EXPECT_EQ((int)vivarium_faccessat_decide((u64)(s64)-1),
                   (int)VIV_FORWARD, "-1 (the FROM_ROOT sentinel) is not AT_FDCWD -> forward");
}

// G12: utimensat (88). The row translates, its native collision is pinned, the
// mask is Linux's split of the two sentinels, and the decide is do_utimes'
// order: the descriptor form first (no flag allowed), then the flags, the
// null path, AT_EMPTY_PATH, and the AT_FDCWD gate a real dirfd with a name
// forwards on.
void test_vivarium_utimensat(void) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_UTIMENSAT, args, &out),
                   (int)VIV_TIER2, "utimensat is T2 (time mask -> the wstat core)");
    TEST_ASSERT(VIV_LINUX_UTIMENSAT == SYS_STAT,
                "utimensat(88) collides with SYS_STAT -- the damage-envelope bound");

    const u32 A = T_WSTAT_ATIME, M = T_WSTAT_MTIME;
    const u32 AS = T_WSTAT_ATIME_SET, MS = T_WSTAT_MTIME_SET;
    u32 v = 0xdeadbeefu;
    struct t_timespec tv[2];
    TEST_EXPECT_EQ(vivarium_utimens_mask(NULL, &v), 0L, "null times: accepted");
    TEST_EXPECT_EQ((u64)v, (u64)(A | M), "...as the touch (both bits, no _SET)");
    tv[0] = (struct t_timespec){ 9, VIV_UTIME_NOW };
    tv[1] = (struct t_timespec){ 9, VIV_UTIME_NOW };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), 0L, "both UTIME_NOW");
    TEST_EXPECT_EQ((u64)v, (u64)(A | M), "...is the touch too");
    tv[0] = (struct t_timespec){ 1, 2 };
    tv[1] = (struct t_timespec){ 3, 999999999 };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), 0L, "two values");
    TEST_EXPECT_EQ((u64)v, (u64)(A | AS | M | MS), "...each bit with its _SET bit");
    tv[0] = (struct t_timespec){ 1, VIV_UTIME_OMIT };
    tv[1] = (struct t_timespec){ 3, 0 };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), 0L, "omit atime, set mtime");
    TEST_EXPECT_EQ((u64)v, (u64)(M | MS), "...atime out of the mask");
    tv[1] = (struct t_timespec){ 3, VIV_UTIME_NOW };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), 0L, "omit atime, now mtime");
    TEST_EXPECT_EQ((u64)v, (u64)M, "...the mtime bit alone");
    v = 0xdeadbeefu;
    tv[1] = (struct t_timespec){ 3, VIV_UTIME_OMIT };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), 1L, "both UTIME_OMIT: nothing to do");
    TEST_EXPECT_EQ((u64)v, 0xdeadbeefull, "...and no mask written");
    tv[0] = (struct t_timespec){ 1, -1 };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), -(s64)T_E_INVAL, "nsec -1");
    tv[0] = (struct t_timespec){ 1, 1000000000L };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), -(s64)T_E_INVAL, "nsec 1e9");
    tv[0] = (struct t_timespec){ 1, VIV_UTIME_OMIT - 1 };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), -(s64)T_E_INVAL,
                   "a nanosecond just below the sentinels");
    tv[0] = (struct t_timespec){ 1, VIV_UTIME_NOW + 1 };
    TEST_EXPECT_EQ(vivarium_utimens_mask(tv, &v), -(s64)T_E_INVAL,
                   "a nanosecond just above them");
    TEST_EXPECT_EQ(vivarium_utimens_mask(NULL, NULL), -(s64)T_E_INVAL, "no out-param");

    const u64 cwd = (u64)(s64)VIV_AT_FDCWD;
    const u64 nf = VIV_AT_SYMLINK_NOFOLLOW, ep = VIV_AT_EMPTY_PATH;
    const u64 path = 0x400000ull;
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(5, 0, 0, false),
                   (int)VIV_UTIMENS_FD, "null path, real fd: the descriptor form");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide((u64)-1, 0, 0, false),
                   (int)VIV_UTIMENS_FD, "...for any fd but AT_FDCWD (the wstat judges it)");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(5, 0, nf, false),
                   (int)VIV_UTIMENS_EINVAL, "the descriptor form takes no flag");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(5, 0, ep, false),
                   (int)VIV_UTIMENS_EINVAL, "...not even AT_EMPTY_PATH");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, 0, 0, false),
                   (int)VIV_UTIMENS_EFAULT, "AT_FDCWD with a null path: EFAULT");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, 0, 0x40000u, false),
                   (int)VIV_UTIMENS_EINVAL, "...but a bad flag first");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, path, 0, false),
                   (int)VIV_UTIMENS_PATH, "a name under AT_FDCWD");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide((u64)(u32)(s32)VIV_AT_FDCWD, path, nf, false),
                   (int)VIV_UTIMENS_PATH, "...AT_FDCWD zero-extended, NOFOLLOW");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(0xABCD0000FFFFFF9Cull, path, 0, false),
                   (int)VIV_UTIMENS_PATH, "...only dirfd's low 32 bits count");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, path, 0x100000000ull, false),
                   (int)VIV_UTIMENS_PATH, "...and only flags' low 32 bits");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, path, VIV_AT_REMOVEDIR, false),
                   (int)VIV_UTIMENS_EINVAL, "a flag Linux refuses here");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(5, path, 0, false),
                   (int)VIV_UTIMENS_FORWARD, "a name under a real dirfd forwards");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(5, path, ep, true),
                   (int)VIV_UTIMENS_FD, "AT_EMPTY_PATH with \"\": the descriptor itself");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, path, ep | nf, true),
                   (int)VIV_UTIMENS_CWD, "...or the working directory under AT_FDCWD");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, path, ep, false),
                   (int)VIV_UTIMENS_PATH, "AT_EMPTY_PATH with a name changes nothing");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(5, path, ep, false),
                   (int)VIV_UTIMENS_FORWARD, "...under a real dirfd either");
    TEST_EXPECT_EQ((int)vivarium_utimensat_decide(cwd, path, 0, true),
                   (int)VIV_UTIMENS_PATH, "\"\" without AT_EMPTY_PATH is a name (ENOENT later)");
}

void test_vivarium_fails_closed(void) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    out.nr = 0xDEADu;

    // A caller that ignores the verdict must never receive a dispatchable
    // number. NULL in either direction is ENOSYS, and `out` is left untouched.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_READ, NULL, &out),
                   (int)VIV_ENOSYS, "NULL args -> ENOSYS");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "out untouched on the NULL-args path");

    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_READ, args, NULL),
                   (int)VIV_ENOSYS, "NULL out -> ENOSYS");
}

void test_vivarium_no_wide_alias(void) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    // The rows are u16. A 64-bit number whose low 16 bits match a real row must
    // NOT translate -- otherwise x8 = 0x1_0040 would dispatch SYS_WRITE. The
    // guard runs before any narrowing comparison.
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(0x10000u + VIV_LINUX_WRITE, args, &out),
                   (int)VIV_FORWARD, "a >16-bit number cannot alias a table row");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "out untouched on the wide-number path");

    TEST_EXPECT_EQ((int)vivarium_translate(~(u64)0, args, &out),
                   (int)VIV_FORWARD, "UINT64_MAX forwards, never translates");
}

// -----------------------------------------------------------------------------
// TIER 2 (V-2b)
// -----------------------------------------------------------------------------

// AT_FDCWD sign-extended, the way a compiler that widens `int` -1 usually leaves
// x0. The bare-u32 form is exercised separately -- both must be recognised.
#define VIV_T_ATCWD ((u64)(s64)VIV_AT_FDCWD)

static void viv_expect_open_full(u64 dirfd, u64 flags, u32 want_omode,
                                 bool want_cloexec, bool want_dirreq,
                                 const char *what) {
    u64  start_fd = 0xBADu;
    u32  omode    = 0xBADu;
    bool cloexec  = true;   // poison: every case below must OVERWRITE this
    bool dirreq   = true;   // poison, same rule (the getdents64 chunk's output)

    TEST_EXPECT_EQ((int)vivarium_openat_decide(dirfd, flags, &start_fd, &omode,
                                               &cloexec, &dirreq),
                   (int)VIV_TRANSLATED, what);
    TEST_EXPECT_EQ(start_fd, SYS_WALK_OPEN_FROM_ROOT, "AT_FDCWD -> FROM_ROOT");
    TEST_EXPECT_EQ((u64)omode, (u64)want_omode, what);

    // #151: O_CLOEXEC's effect is here, NOT in the omode -- it names a property
    // of the resulting descriptor. Asserting it on every translated case is what
    // keeps a future flag admission from quietly turning the bit on or off.
    TEST_EXPECT_EQ((u64)(cloexec ? 1 : 0), (u64)(want_cloexec ? 1 : 0), what);
    // The same per-case rule for O_DIRECTORY: every translated case pins the
    // requirement bit, so an admission cannot quietly assert (or drop) it.
    TEST_EXPECT_EQ((u64)(dirreq ? 1 : 0), (u64)(want_dirreq ? 1 : 0), what);

    // Whatever the map produces must be an omode SYS_OPEN will actually accept.
    // Asserting this for EVERY translated case (rather than eyeballing the
    // constants) is what makes a future flag admission safe to add.
    TEST_EXPECT_EQ((u64)(omode & ~SYS_WALK_OPEN_OMODE_VALID), (u64)0,
                   "the emitted omode is inside SYS_WALK_OPEN_OMODE_VALID");
}

static void viv_expect_open_cx(u64 dirfd, u64 flags, u32 want_omode,
                               bool want_cloexec, const char *what) {
    viv_expect_open_full(dirfd, flags, want_omode, want_cloexec,
                         /*want_dirreq=*/false, what);
}

static void viv_expect_open(u64 dirfd, u64 flags, u32 want_omode,
                            const char *what) {
    viv_expect_open_cx(dirfd, flags, want_omode, /*want_cloexec=*/false, what);
}

static void viv_expect_open_forwards(u64 flags, const char *what) {
    u64  start_fd = 0xBADu;
    u32  omode    = 0xBADu;
    bool cloexec  = true;
    bool dirreq   = true;

    TEST_EXPECT_EQ((int)vivarium_openat_decide(VIV_T_ATCWD, flags, &start_fd,
                                               &omode, &cloexec, &dirreq),
                   (int)VIV_FORWARD, what);
    // A declined call must leave the outputs alone: a caller that forwards but
    // reads them anyway must not find a plausible-looking omode waiting.
    TEST_EXPECT_EQ(start_fd, (u64)0xBADu, "a forwarded openat leaves start_fd alone");
    TEST_EXPECT_EQ((u64)omode, (u64)0xBADu, "a forwarded openat leaves omode alone");
    TEST_EXPECT_EQ((u64)(cloexec ? 1 : 0), (u64)1,
                   "a forwarded openat leaves cloexec alone");
    TEST_EXPECT_EQ((u64)(dirreq ? 1 : 0), (u64)1,
                   "a forwarded openat leaves dir_required alone");
}

void test_vivarium_openat_domain(void) {
    // The three access modes, and O_TRUNC composing with each.
    viv_expect_open(VIV_T_ATCWD, VIV_O_RDONLY, 0u, "O_RDONLY -> OREAD");
    viv_expect_open(VIV_T_ATCWD, VIV_O_WRONLY, 1u, "O_WRONLY -> OWRITE");
    viv_expect_open(VIV_T_ATCWD, VIV_O_RDWR,   2u, "O_RDWR -> ORDWR");
    viv_expect_open(VIV_T_ATCWD, VIV_O_WRONLY | VIV_O_TRUNC, 1u | 0x10u,
                    "O_WRONLY|O_TRUNC -> OWRITE|OTRUNC");

    // The two remaining no-op admissions. Each is admitted because Thylacine
    // already provides what the flag asks for unconditionally (see vivarium.c),
    // so the resulting omode must be IDENTICAL to the flag's absence.
    viv_expect_open(VIV_T_ATCWD, VIV_O_RDWR | VIV_O_NOCTTY, 2u,
                    "O_NOCTTY is a no-op (ct acquisition is explicit)");
    viv_expect_open(VIV_T_ATCWD, VIV_O_RDONLY | VIV_O_LARGEFILE, 0u,
                    "O_LARGEFILE is a no-op (all offsets are 64-bit)");

    // #151: O_CLOEXEC is NO LONGER a no-op. It was one, on a rationale LINEAGE
    // voided (execve now preserves the handle table), so this case moved from
    // "the omode is unchanged" -- which is still true, and still asserted -- to
    // "and the descriptor flag comes out set".
    viv_expect_open_cx(VIV_T_ATCWD, VIV_O_RDONLY | VIV_O_CLOEXEC, 0u, true,
                       "O_CLOEXEC sets the descriptor flag, not the omode");
    viv_expect_open_cx(VIV_T_ATCWD, VIV_O_RDONLY, 0u, false,
                       "no O_CLOEXEC leaves the descriptor flag clear");

    // O_PATH dominates: the access bits and O_TRUNC are ignored on BOTH sides,
    // so the emitted omode is the bare OPATH rather than OPATH|whatever.
    viv_expect_open(VIV_T_ATCWD, VIV_O_PATH, SYS_WALK_OPEN_OPATH,
                    "O_PATH -> OPATH");
    viv_expect_open(VIV_T_ATCWD, VIV_O_PATH | VIV_O_RDWR | VIV_O_TRUNC,
                    SYS_WALK_OPEN_OPATH,
                    "O_PATH ignores access bits + O_TRUNC, as Linux does");
    // O_PATH does NOT swallow O_CLOEXEC: Linux honours it on an O_PATH open (it
    // is one of the three flags O_PATH does not ignore), and an O_PATH open
    // produces a descriptor like any other.
    viv_expect_open_cx(VIV_T_ATCWD, VIV_O_PATH | VIV_O_CLOEXEC,
                       SYS_WALK_OPEN_OPATH, true,
                       "O_PATH|O_CLOEXEC keeps the descriptor flag");
    // #50 close (SA-1): Linux's O_PATH IGNORES O_CREAT, so the composition
    // TRANSLATES here with the bit stripped (bare OPATH out) -- served
    // exactly, not declined. The stand-alone O_CREAT reject below is
    // unchanged: without O_PATH this decide still forwards it (the create
    // domain belongs to vivarium_openat_create_decide via the shell).
    viv_expect_open(VIV_T_ATCWD, VIV_O_PATH | VIV_O_CREAT,
                    SYS_WALK_OPEN_OPATH,
                    "O_PATH|O_CREAT translates with O_CREAT stripped (Linux "
                    "ignores O_CREAT under O_PATH)");
    viv_expect_open(VIV_T_ATCWD, VIV_O_PATH | VIV_O_CREAT | VIV_O_RDWR,
                    SYS_WALK_OPEN_OPATH,
                    "O_PATH|O_CREAT|access: both stripped, bare OPATH");

    // The rejects. Each of these, if silently ignored, is a WRONG ANSWER rather
    // than a harmless no-op -- that asymmetry is the whole admission rule, so
    // each is pinned by name.
    viv_expect_open_forwards(VIV_O_WRONLY | VIV_O_CREAT,
                             "O_CREAT forwards (SYS_OPEN cannot create)");
    // getdents64 chunk: O_DIRECTORY INVERTED from its V-2b reject (the
    // O_NOFOLLOW precedent -- the blocker was real until the mechanism
    // landed): it now TRANSLATES with dir_required reported for the SHELL's
    // postcondition (ENOTDIR on a non-directory, checked on the minted
    // handle's own qid). The bit itself must NOT reach the omode. musl
    // opendir (O_RDONLY|O_CLOEXEC|O_DIRECTORY) is the forcing caller.
    viv_expect_open_full(VIV_T_ATCWD, VIV_O_RDONLY | VIV_O_DIRECTORY, 0u,
                         /*want_cloexec=*/false, /*want_dirreq=*/true,
                         "O_DIRECTORY translates as the dir_required output");
    viv_expect_open_full(VIV_T_ATCWD,
                         VIV_O_RDONLY | VIV_O_CLOEXEC | VIV_O_DIRECTORY, 0u,
                         /*want_cloexec=*/true, /*want_dirreq=*/true,
                         "the exact musl-opendir flag set translates");
    viv_expect_open_full(VIV_T_ATCWD, VIV_O_PATH | VIV_O_DIRECTORY,
                         SYS_WALK_OPEN_OPATH,
                         /*want_cloexec=*/false, /*want_dirreq=*/true,
                         "O_PATH|O_DIRECTORY keeps the requirement (one of "
                         "the three flags O_PATH does not ignore)");
    // O_APPEND: the V-2b reject INVERTED at the git 6.27 arm -- it now
    // TRANSLATES to SYS_WALK_OPEN_OAPPEND (OWRITE|OAPPEND == 0x41), which dev9p
    // forwards to the 9P Tlopen so Stratum positions each write at EOF
    // server-side (no kernel append mode). Mirrors the OTRUNC translate above.
    viv_expect_open(VIV_T_ATCWD, VIV_O_WRONLY | VIV_O_APPEND,
                    1u | SYS_WALK_OPEN_OAPPEND,
                    "O_WRONLY|O_APPEND -> OWRITE|OAPPEND (git 6.27)");
    // D-1: the V-2b reject INVERTED on the day its own rationale predicted --
    // symlinks landed, so O_NOFOLLOW now TRANSLATES to the resolver's
    // no-follow omode bit (real semantics: ELOOP on a final link; with O_PATH
    // the handle IS the link).
    viv_expect_open(VIV_T_ATCWD, VIV_O_RDONLY | VIV_O_NOFOLLOW,
                    0u | SYS_WALK_OPEN_NOFOLLOW,
                    "O_NOFOLLOW translates to the no-follow omode bit (D-1)");
    viv_expect_open(VIV_T_ATCWD, VIV_O_PATH | VIV_O_NOFOLLOW,
                    SYS_WALK_OPEN_OPATH | SYS_WALK_OPEN_NOFOLLOW,
                    "O_PATH|O_NOFOLLOW keeps the flag (the lstat-fd idiom; "
                    "one of the three flags O_PATH does not ignore)");
    viv_expect_open_forwards(VIV_O_RDONLY | VIV_O_NONBLOCK,
                             "O_NONBLOCK forwards");
    viv_expect_open_forwards(VIV_O_WRONLY | VIV_O_EXCL, "O_EXCL forwards");

    // (flags & O_ACCMODE) == 3 is EINVAL on Linux. We forward rather than mint
    // the error ourselves -- section 4 forbids the table inventing error semantics.
    viv_expect_open_forwards(VIV_O_ACCMODE,
                             "accmode 3 forwards (Linux EINVAL; not ours to mint)");

    // Fail toward the supervisor on a bad call site, never toward a dispatch.
    // Each output is nulled in turn, not just all four at once: a guard that
    // checked only the first three would pass an all-NULL test and then write
    // through a NULL dir_required_out for a caller that supplied the others.
    u64  s = 0; u32 o = 0; bool cx = false, dr = false;
    TEST_EXPECT_EQ((int)vivarium_openat_decide(VIV_T_ATCWD, 0, NULL, NULL, NULL,
                                               NULL),
                   (int)VIV_FORWARD, "NULL outputs -> FORWARD, never TRANSLATED");
    TEST_EXPECT_EQ((int)vivarium_openat_decide(VIV_T_ATCWD, 0, NULL, &o, &cx, &dr),
                   (int)VIV_FORWARD, "NULL start_fd_out alone -> FORWARD");
    TEST_EXPECT_EQ((int)vivarium_openat_decide(VIV_T_ATCWD, 0, &s, NULL, &cx, &dr),
                   (int)VIV_FORWARD, "NULL omode_out alone -> FORWARD");
    TEST_EXPECT_EQ((int)vivarium_openat_decide(VIV_T_ATCWD, 0, &s, &o, NULL, &dr),
                   (int)VIV_FORWARD, "NULL cloexec_out alone -> FORWARD");
    TEST_EXPECT_EQ((int)vivarium_openat_decide(VIV_T_ATCWD, 0, &s, &o, &cx, NULL),
                   (int)VIV_FORWARD, "NULL dir_required_out alone -> FORWARD");
}

void test_vivarium_openat_at_fdcwd(void) {
    // AT_FDCWD is `int` -100. Depending on how the caller widened it, x0 holds
    // either the sign-extended or the merely zero-extended value. BOTH mean
    // AT_FDCWD; recognising only one would work on some toolchains and silently
    // forward every open() on others.
    viv_expect_open((u64)(s64)-100, VIV_O_RDONLY, 0u,
                    "AT_FDCWD sign-extended is recognised");
    viv_expect_open((u64)0xFFFFFF9Cu, VIV_O_RDONLY, 0u,
                    "AT_FDCWD zero-extended is recognised");

    // A real dirfd is out of domain, permanently rather than pending: a Linux
    // dirfd is a NORMALLY-OPENED handle, and 9P forbids Twalk from an opened fid
    // (syscall.h:2370), so it is not a usable SYS_OPEN start_fd -- and telling it
    // apart from an O_PATH one means reading handle state this function may not
    // touch. (V-2b filed this as "revisit once the path is measured"; V-2c found
    // that would not have helped.)
    u64  start_fd = 0xBADu;
    u32  omode    = 0xBADu;
    bool cloexec  = false;
    bool dirreq   = false;
    TEST_EXPECT_EQ((int)vivarium_openat_decide(3, VIV_O_RDONLY, &start_fd, &omode,
                                               &cloexec, &dirreq),
                   (int)VIV_FORWARD, "a real dirfd forwards (handle state, not a gap)");

    // Only the LOW 32 BITS are significant -- `dirfd` is an `int`. A high-half
    // value that is not AT_FDCWD in its low word must not be mistaken for one.
    TEST_EXPECT_EQ((int)vivarium_openat_decide(0x1234567800000003ull, VIV_O_RDONLY,
                                               &start_fd, &omode, &cloexec, &dirreq),
                   (int)VIV_FORWARD, "the high half of dirfd is not consulted");
}

void test_vivarium_openat_build(void) {
    struct viv_call out;

    out.nr = 0xDEADu;
    for (u32 i = 0; i < VIV_NARGS; i++) out.args[i] = 0xBADu;

    vivarium_openat_build(SYS_WALK_OPEN_FROM_ROOT, 0x4000, 11, 2u, &out);

    // SYS_OPEN's argument order (syscall.h:1337-1342) stated in exactly one
    // place, and checked here so a reshuffle cannot pass silently.
    TEST_EXPECT_EQ(out.nr,      (u64)SYS_OPEN,             "build -> SYS_OPEN");
    TEST_EXPECT_EQ(out.args[0], SYS_WALK_OPEN_FROM_ROOT,   "arg0 = start_fd");
    TEST_EXPECT_EQ(out.args[1], (u64)0x4000,               "arg1 = path_va");
    TEST_EXPECT_EQ(out.args[2], (u64)11,                   "arg2 = path_len");
    TEST_EXPECT_EQ(out.args[3], (u64)2,                    "arg3 = omode");

    // The unused words are ZEROED, not left as the caller's poison: SYS_OPEN
    // ignores them today, but handing a dispatcher a vector with stale words in
    // it is how a later 5-argument reader picks up garbage.
    TEST_EXPECT_EQ(out.args[4], (u64)0, "unused arg4 zeroed, not left poisoned");
    TEST_EXPECT_EQ(out.args[5], (u64)0, "unused arg5 zeroed, not left poisoned");
}

void test_vivarium_stat_to_linux(void) {
    struct t_stat in;
    struct viv_linux_stat out;

    // The kernel links no memset, so byte-zero by hand (dev9p.c:701's idiom).
    for (u64 i = 0; i < (u64)sizeof(in); i++)  ((u8 *)&in)[i]  = 0;
    // Poison the OUTPUT so "zeroed by the conversion" cannot be confused with
    // "happened to already be zero" -- that is the I-13 leak check below.
    for (u64 i = 0; i < (u64)sizeof(out); i++) ((u8 *)&out)[i] = 0xA5;

    // Distinct, recognisable values so a swapped pair is visible.
    in.size      = 0x1111;
    in.qid_path  = 0x2222;
    in.atime_sec = 0x3333;
    in.mtime_sec = 0x4444;
    in.ctime_sec = 0x5555;
    in.mode      = 0100644u;
    in.nlink     = 7;
    in.blksize   = 4096;
    in.blocks    = 9;
    in.uid       = 1001;
    in.gid       = 1002;
    in.devno     = (1ull << 32) + 42u;   // above 2^32: the whole 64-bit devno

    vivarium_stat_to_linux(&in, &out);

    // (devno, qid.path) IS Thylacine's file identity (#100) and is already the
    // pair userspace maps onto (st_dev, st_ino) -- pouch patch 0010 does exactly
    // this. The correspondence is inherited, not invented here.
    TEST_EXPECT_EQ(out.st_dev, (1ull << 32) + 42u, "st_dev <- all 64 bits of t_stat.devno");
    TEST_EXPECT_EQ(out.st_ino, (u64)0x2222, "st_ino <- t_stat.qid_path");

    TEST_EXPECT_EQ((u64)out.st_mode,  (u64)0100644u, "st_mode carries");
    TEST_EXPECT_EQ((u64)out.st_nlink, (u64)7,        "st_nlink carries");
    TEST_EXPECT_EQ((u64)out.st_uid,   (u64)1001,     "st_uid carries");
    TEST_EXPECT_EQ((u64)out.st_gid,   (u64)1002,     "st_gid carries");

    TEST_EXPECT_EQ((u64)out.st_size,    (u64)0x1111, "st_size carries");
    TEST_EXPECT_EQ((u64)out.st_blksize, (u64)4096,   "st_blksize carries");
    TEST_EXPECT_EQ((u64)out.st_blocks,  (u64)9,      "st_blocks carries");

    TEST_EXPECT_EQ((u64)out.st_atime_sec, (u64)0x3333, "st_atim.tv_sec carries");
    TEST_EXPECT_EQ((u64)out.st_mtime_sec, (u64)0x4444, "st_mtim.tv_sec carries");
    TEST_EXPECT_EQ((u64)out.st_ctime_sec, (u64)0x5555, "st_ctim.tv_sec carries");

    // t_stat has no sub-second resolution, so the nsec words are an honest zero
    // -- and, being zero over POISON, they prove the conversion writes them.
    TEST_EXPECT_EQ(out.st_atime_nsec, (u64)0, "atim.tv_nsec zeroed (no sub-second source)");
    TEST_EXPECT_EQ(out.st_mtime_nsec, (u64)0, "mtim.tv_nsec zeroed");
    TEST_EXPECT_EQ(out.st_ctime_nsec, (u64)0, "ctim.tv_nsec zeroed");

    // I-13: this buffer is copied to a guest, so EVERY reserved word must be
    // written. Over 0xA5 poison, a surviving byte is a kernel-stack leak.
    TEST_EXPECT_EQ(out.st_rdev,          (u64)0, "st_rdev zeroed (no dev_t to fabricate)");
    TEST_EXPECT_EQ(out.__pad1,           (u64)0, "__pad1 zeroed -- no kernel stack leaks");
    TEST_EXPECT_EQ((u64)out.__pad2,      (u64)0, "__pad2 zeroed");
    TEST_EXPECT_EQ((u64)out.__unused4,   (u64)0, "__unused4 zeroed");
    TEST_EXPECT_EQ((u64)out.__unused5,   (u64)0, "__unused5 zeroed");

    // Belt-and-braces on the same property: not one byte of the 128 may still
    // hold poison. This catches a field ADDED later and left unassigned, which
    // the per-field asserts above would not.
    int poisoned = 0;
    for (u64 i = 0; i < (u64)sizeof(out); i++)
        if (((const u8 *)&out)[i] == 0xA5) poisoned++;
    TEST_EXPECT_EQ((u64)poisoned, (u64)0, "no byte of the 128 survives unwritten");

    // Fail closed on a bad call site: NULL must be a no-op, not a fault.
    vivarium_stat_to_linux(NULL, &out);
    vivarium_stat_to_linux(&in, NULL);
    TEST_EXPECT_EQ(out.st_ino, (u64)0x2222, "NULL in/out is a no-op, not a scribble");
}

// -----------------------------------------------------------------------------
// TIER 2 (V-2c) -- newfstatat
// -----------------------------------------------------------------------------

static void viv_expect_statat(u64 dirfd, u64 flags, const char *what) {
    u32 sf = 0xFFu;   // poison: a translate must WRITE it (0 or the lstat mark)
    TEST_EXPECT_EQ((int)vivarium_fstatat_decide(dirfd, flags, &sf),
                   (int)VIV_TRANSLATED, what);
}

static void viv_expect_statat_forwards(u64 flags, const char *what) {
    u32 sf = 0;
    TEST_EXPECT_EQ((int)vivarium_fstatat_decide(VIV_T_ATCWD, flags, &sf),
                   (int)VIV_FORWARD, what);
}

void test_vivarium_fstatat_domain(void) {
    // Plain stat() -- flags 0. This is the row that carries the value: on
    // aarch64, stat() compiles to newfstatat, not to a stat(2) of its own.
    viv_expect_statat(VIV_T_ATCWD, 0, "flags 0 (plain stat) translates");
    {
        u32 sf = 0xFFu;
        TEST_EXPECT_EQ((int)vivarium_fstatat_decide(VIV_T_ATCWD, 0, &sf),
                       (int)VIV_TRANSLATED, "plain stat translates (sf probe)");
        TEST_EXPECT_EQ((u64)sf, (u64)0, "plain stat follows (sf == 0)");
    }

    // The one no-op admission. A Thylacine namespace is composed explicitly, so
    // nothing mounts as a side effect of traversal -- the flag asks for what we
    // do unconditionally, and by construction of the model rather than by a
    // feature being unbuilt.
    viv_expect_statat(VIV_T_ATCWD, VIV_AT_NO_AUTOMOUNT,
                      "AT_NO_AUTOMOUNT is a no-op (nothing mounts on traversal)");

    // D-1: the V-2c reject INVERTED, on the day its own comment predicted
    // ("the day symlinks land there is nothing ... that would fail" -- this
    // leg is the something). lstat now TRANSLATES, with the out-param marking
    // the no-follow shape for sys_stat_for_proc.
    {
        u32 sf = 0;
        TEST_EXPECT_EQ((int)vivarium_fstatat_decide(VIV_T_ATCWD,
                                                    VIV_AT_SYMLINK_NOFOLLOW, &sf),
                       (int)VIV_TRANSLATED,
                       "AT_SYMLINK_NOFOLLOW translates (lstat; D-1)");
        TEST_EXPECT_EQ((u64)(sf != 0), (u64)1, "lstat marks the no-follow shape");
    }
    {
        // Both admitted bits together translate (the pre-D-1 leg asserted the
        // combination FORWARDED; the mask grew, the whole-word check stands).
        u32 sf = 0;
        TEST_EXPECT_EQ((int)vivarium_fstatat_decide(
                           VIV_T_ATCWD,
                           VIV_AT_NO_AUTOMOUNT | VIV_AT_SYMLINK_NOFOLLOW, &sf),
                       (int)VIV_TRANSLATED,
                       "NO_AUTOMOUNT + SYMLINK_NOFOLLOW both admitted");
        TEST_EXPECT_EQ((u64)(sf != 0), (u64)1, "the combination keeps the lstat mark");
    }

    // Fail toward the decline on a bad call site (the openat shape).
    TEST_EXPECT_EQ((int)vivarium_fstatat_decide(VIV_T_ATCWD, 0, NULL),
                   (int)VIV_FORWARD, "NULL out-param forwards, never dispatches");

    // Serving this would mean synthesising a "." the caller never passed.
    viv_expect_statat_forwards(VIV_AT_EMPTY_PATH,
                               "AT_EMPTY_PATH forwards (SYS_STAT needs a real path)");

    // Not valid on fstatat at all -- Linux answers EINVAL. Forwarded rather than
    // rejected here: minting errors is not the table's job (openat's accmode-3
    // decision, applied consistently).
    viv_expect_statat_forwards(VIV_AT_REMOVEDIR,
                               "AT_REMOVEDIR forwards (unlinkat's flag; Linux EINVAL)");
    viv_expect_statat_forwards(VIV_AT_SYMLINK_FOLLOW,
                               "AT_SYMLINK_FOLLOW forwards (linkat's flag; Linux EINVAL)");

    // An unadmitted bit forwards even in combination with an admitted one --
    // the check is a whole-word mask, not a scan for known flags.
    viv_expect_statat_forwards(VIV_AT_EMPTY_PATH | VIV_AT_SYMLINK_NOFOLLOW,
                               "a rejected bit forwards even beside an admitted one");
    viv_expect_statat_forwards(0x80000000u, "an unknown high bit forwards");

    // Both AT_FDCWD encodings, for the openat sign-extension reason.
    viv_expect_statat((u64)(s64)-100, 0, "AT_FDCWD sign-extended is recognised");
    viv_expect_statat((u64)0xFFFFFF9Cu, 0, "AT_FDCWD zero-extended is recognised");

    // A real dirfd forwards -- and here that is STRUCTURAL, not a v1.0 limit:
    // SYS_STAT takes (path, len, out) and has no base argument at all, so there
    // is nowhere for a dirfd to go. Contrast openat, which at least HAS a
    // start_fd it could carry.
    {
        u32 sf = 0;
        TEST_EXPECT_EQ((int)vivarium_fstatat_decide(3, 0, &sf), (int)VIV_FORWARD,
                       "a real dirfd forwards (SYS_STAT has no base argument)");

        // Only the low 32 bits of dirfd are significant.
        TEST_EXPECT_EQ((int)vivarium_fstatat_decide(0x1234567800000003ull, 0, &sf),
                       (int)VIV_FORWARD, "the high half of dirfd is not consulted");
    }
}

// The mmap argument domain (V-2d). Each admitted argument and each decline is
// asserted BY NAME, because the domain is the whole safety argument for this
// row: a widening that admits a flag we cannot honour is precisely the failure
// mode the tier exists to prevent.
void test_vivarium_mmap_domain(void) {
    const u64 ok_flags = (u64)(VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS);
    const u64 rw       = (u64)(VIV_PROT_READ | VIV_PROT_WRITE);

    // The shape musl actually sends -- mallocng malloc.c:249/310 and
    // pthread_create.c:303, all of them (addr 0, RW, PRIVATE|ANON, fd -1, 0).
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw, ok_flags, (u64)-1, 0),
                   (int)VIV_TRANSLATED, "anon-private RW is the admitted shape");

    // PROT_NONE is admitted, and it is the DOMINANT anonymous shape in musl --
    // the thread guard page (pthread_create.c:295) and mallocng's meta areas
    // (malloc.c:82). Declining it would mean malloc never initialises. It
    // yields a WRITABLE mapping: a stated fidelity degradation (VIVARIUM.md §9),
    // sanctioned by musl's own ENOSYS-tolerant mprotect.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, (u64)VIV_PROT_NONE, ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_TRANSLATED, "PROT_NONE admitted (guard pages / meta areas)");
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, (u64)VIV_PROT_READ, ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_TRANSLATED, "PROT_READ admitted (yields RW -- degraded, §9)");

    // PROT_EXEC is the hard line: an executable anonymous mapping is CAP_JIT /
    // I-42 territory and W^X (I-12) forbids the RW-and-X region the naive
    // translation would produce. This is the single most important decline here.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw | (u64)VIV_PROT_EXEC, ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "PROT_EXEC declines -- I-12 W^X / I-42 CAP_JIT");
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, (u64)VIV_PROT_EXEC, ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "PROT_EXEC alone declines too");

    // The allow-list is two bits, NOT "everything except PROT_EXEC" -- these
    // three would all have slipped through a deny-list.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw | (u64)VIV_PROT_BTI, ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "PROT_BTI declines (aarch64; not honourable)");
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw | (u64)VIV_PROT_MTE, ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "PROT_MTE declines (aarch64; real semantics)");
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw | (u64)VIV_PROT_GROWSDOWN,
                                             ok_flags, (u64)-1, 0),
                   (int)VIV_FORWARD, "PROT_GROWSDOWN declines (mapping growth)");

    // MAP_FIXED / MAP_FIXED_NOREPLACE are where `addr` stops being a hint and
    // becomes a REQUIREMENT -- and the target picks the address, so they cannot
    // be honoured. Both spellings.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0x40000000ull, rw,
                                             ok_flags | (u64)VIV_MAP_FIXED,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "MAP_FIXED declines -- addr is a requirement");
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0x40000000ull, rw,
                                             ok_flags | (u64)VIV_MAP_FIXED_NOREPLACE,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "MAP_FIXED_NOREPLACE declines too");

    // ... but a non-NULL addr WITHOUT MAP_FIXED is admitted and ignored: Linux
    // specifies it as a hint the kernel may disregard, and the caller reads the
    // real address from the return. Ignoring it is conforming, not a compromise.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0x40000000ull, rw, ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_TRANSLATED, "a bare addr hint is admitted and ignored");

    // MAP_SHARED is the shared arm's (votes 117 + 119), never this one's.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw,
                                             (u64)(VIV_MAP_SHARED | VIV_MAP_ANONYMOUS),
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "MAP_SHARED declines on the private arm");

    // Exact flags equality, not a mask test. MAP_STACK and MAP_NORESERVE are
    // arguably honourable, but MEASURED musl sends neither -- admitting a flag
    // no caller sends would be speculation dressed as generosity.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw, ok_flags | (u64)VIV_MAP_STACK,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "MAP_STACK declines (unmeasured, so unadmitted)");
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw, ok_flags | (u64)VIV_MAP_NORESERVE,
                                             (u64)-1, 0),
                   (int)VIV_FORWARD, "MAP_NORESERVE declines (unmeasured)");

    // File-backed mmap is out: the row's whole target is anonymous memory.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw, ok_flags, 3, 0),
                   (int)VIV_FORWARD, "a real fd declines -- no file-backed mapping");
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw, ok_flags, (u64)-1, 4096),
                   (int)VIV_FORWARD, "a nonzero offset declines");

    // `fd` is an int: a caller may leave x4 sign-extended or merely
    // zero-extended, and BOTH spellings of -1 must be recognised -- the same
    // trap AT_FDCWD carries in vivarium_openat_decide.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, rw, ok_flags, 0xFFFFFFFFull, 0),
                   (int)VIV_TRANSLATED, "zero-extended -1 fd is recognised");

    // The high halves of prot/flags/fd are NOT significant (all `int` in the
    // Linux ABI), so garbage there must not flip a verdict.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(0, 0xDEADBEEF00000000ull | rw,
                                             0xCAFE000000000000ull | ok_flags,
                                             (u64)-1, 0),
                   (int)VIV_TRANSLATED, "the high half of prot/flags is unread");

    // No length judgement here: `len` is a SEMANTIC question the shell answers
    // (EINVAL for 0, ENOMEM for too-large), so it is not a decide parameter at
    // all -- this asserts the signature has not grown one by accident.
}

// The FILE mmap argument domain (DISTRO D-3). Measured off musl's map_library,
// so the admitted case is asserted as THE CALL STOCK LDSO MAKES rather than as a
// shape we thought reasonable -- and each decline is named, because this arm
// hands a guest a mapping of a FILE and a widening here is an I-36 question, not
// a fidelity one.
void test_vivarium_mmap_file_domain(void) {
    const u64 priv = (u64)VIV_MAP_PRIVATE;
    const u64 rx   = (u64)(VIV_PROT_READ | VIV_PROT_EXEC);
    const u64 fd   = 3;

    // THE MEASURED CALL. dynlink.c:809 `mmap(addr_min, map_len, prot,
    // MAP_PRIVATE, fd, off_start)`, read against the shipped Alpine libc whose
    // lowest PT_LOAD is R+X at file offset 0: this exact tuple is what opening
    // /lib/ld-musl-aarch64.so.1 produces.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx, priv, fd, 0),
                   (int)VIV_TRANSLATED, "R+X private fd-backed is the measured shape");

    // R-only: the same call against a library whose lowest PT_LOAD is R-only
    // (a -z separate-code layout). Not hypothetical -- it is the OTHER shape the
    // same line emits, decided by the linker rather than by the caller.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide((u64)VIV_PROT_READ, priv, fd, 0),
                   (int)VIV_TRANSLATED, "R-only private fd-backed admitted too");

    // PROT_WRITE is THE refusal that keeps I-36 intact: this arm's Burrow is
    // shared and has no write-back path, so a writable file mapping would either
    // lose the writes or leak them into every other Proc sharing the Image.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(
                       (u64)(VIV_PROT_READ | VIV_PROT_WRITE), priv, fd, 0),
                   (int)VIV_FORWARD, "PROT_WRITE declines -- I-36 has no write-back");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(
                       (u64)(VIV_PROT_READ | VIV_PROT_WRITE | VIV_PROT_EXEC),
                       priv, fd, 0),
                   (int)VIV_FORWARD, "W+X declines (I-12 too, two independent gates)");

    // PROT_NONE declines HERE while the anon arm admits it -- the asymmetry is
    // deliberate and is asserted so a future "make the arms consistent" tidy-up
    // has to argue with a test. There is no degradation available: serving a
    // PROT_NONE file map readably would hand over bytes the caller declined.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide((u64)VIV_PROT_NONE, priv, fd, 0),
                   (int)VIV_FORWARD, "PROT_NONE declines on the FILE arm");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide((u64)VIV_PROT_EXEC, priv, fd, 0),
                   (int)VIV_FORWARD, "X-without-R declines (no readable page to exec)");

    // An allow-list, so the aarch64 extras fall out without being enumerated.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx | (u64)VIV_PROT_BTI, priv, fd, 0),
                   (int)VIV_FORWARD, "PROT_BTI declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx | (u64)VIV_PROT_MTE, priv, fd, 0),
                   (int)VIV_FORWARD, "PROT_MTE declines");

    // MAP_SHARED is the write-back semantics arriving by a second door, and
    // MAP_FIXED is the caller-chosen address D-3a does not serve (D-3b does,
    // through its own arm). Exact equality refuses both without naming them.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx, (u64)VIV_MAP_SHARED, fd, 0),
                   (int)VIV_FORWARD, "MAP_SHARED declines -- write-back by another name");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(
                       rx, priv | (u64)VIV_MAP_FIXED, fd, 0),
                   (int)VIV_FORWARD, "MAP_FIXED declines on this arm");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(
                       rx, priv | (u64)VIV_MAP_FIXED_NOREPLACE, fd, 0),
                   (int)VIV_FORWARD, "MAP_FIXED_NOREPLACE declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(
                       rx, priv | (u64)VIV_MAP_ANONYMOUS, fd, 0),
                   (int)VIV_FORWARD, "MAP_ANONYMOUS declines -- that is the other arm");

    // BOTH spellings of -1, the AT_FDCWD trap again: a caller may leave x4
    // sign-extended or merely zero-extended, and neither is a real descriptor.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx, priv, (u64)-1, 0),
                   (int)VIV_FORWARD, "sign-extended -1 fd declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx, priv, 0xFFFFFFFFull, 0),
                   (int)VIV_FORWARD, "zero-extended -1 fd declines");

    // A page-aligned offset is STRUCTURE, not fidelity: the FILE fault arm reads
    // each page at file_offset + page-floored burrow offset, an identity that
    // only holds when the Burrow's offset 0 is the mapping's start.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx, priv, fd, 0x1000),
                   (int)VIV_TRANSLATED, "a page-aligned non-zero offset is admitted");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx, priv, fd, 1),
                   (int)VIV_FORWARD, "a misaligned offset declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(rx, priv, fd, 0xFFF),
                   (int)VIV_FORWARD, "one byte short of a page declines");

    // prot/flags/fd are `int` in the Linux ABI, so their high halves are noise.
    TEST_EXPECT_EQ((int)vivarium_mmap_file_decide(0xDEADBEEF00000000ull | rx,
                                                  0xCAFE000000000000ull | priv,
                                                  0x1234567800000003ull, 0),
                   (int)VIV_TRANSLATED, "the high half of prot/flags/fd is unread");
}

// The two MAP_FIXED argument domains (DISTRO D-3b). Measured off map_library's
// overlay calls, so each admitted case is asserted as THE CALL STOCK LDSO MAKES.
void test_vivarium_mmap_fixed_domain(void) {
    const u64 pf   = (u64)(VIV_MAP_PRIVATE | VIV_MAP_FIXED);
    const u64 pfa  = (u64)(VIV_MAP_PRIVATE | VIV_MAP_FIXED | VIV_MAP_ANONYMOUS);
    const u64 rw   = (u64)(VIV_PROT_READ | VIV_PROT_WRITE);
    const u64 rx   = (u64)(VIV_PROT_READ | VIV_PROT_EXEC);
    const u64 addr = 0x100001000ull;                 // a real page, in the burrow window
    const u64 fd   = 3;

    // ---- arm 2 (dynlink.c:842) -----------------------------------------------

    // THE MEASURED CALL. All 18 ELFs in the stock Alpine rootfs are `R-X` then
    // `RW-`, so the ONE arm-2 request any of them makes is this: the writable
    // data segment, page-aligned file offset, MAP_PRIVATE|MAP_FIXED.
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(addr, rw, pf, fd, 0x1000),
                   (int)VIV_TRANSLATED, "RW private fixed fd-backed is the measured shape");

    // R+X and R-only arm-2 requests. NO PRODUCER on this rootfs -- they need a
    // `-z separate-code` four-segment layout. Admitted because the ELF format
    // permits them and a Debian/Fedora toolchain emits them; asserted HERE
    // because the in-guest gate cannot reach them, so this is their only cover.
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(addr, rx, pf, fd, 0),
                   (int)VIV_TRANSLATED, "R+X fixed fd-backed admitted (separate-code layout)");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(addr, (u64)VIV_PROT_READ,
                                                        pf, fd, 0),
                   (int)VIV_TRANSLATED, "R-only fixed fd-backed admitted");

    // W+X declines at the domain edge. vma_alloc would reject it too, but I-12
    // is worth failing closed on before anything has to argue about it.
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(
                       addr, (u64)(VIV_PROT_READ | VIV_PROT_WRITE | VIV_PROT_EXEC),
                       pf, fd, 0),
                   (int)VIV_FORWARD, "W+X declines -- I-12 fails closed here too");

    // PROT_NONE is a pure reservation; there is no honourable service for it.
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(addr, 0, pf, fd, 0),
                   (int)VIV_FORWARD, "PROT_NONE declines");

    // addr is a REQUIREMENT under MAP_FIXED, not the hint it is on the non-fixed
    // arms. Zero and misaligned are separate mistakes and both must decline.
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(0, rw, pf, fd, 0),
                   (int)VIV_FORWARD, "a fixed map at NULL declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(addr + 1, rw, pf, fd, 0),
                   (int)VIV_FORWARD, "a misaligned fixed addr declines");
    // B-1a': below the burrow window declines -- a fixed mapping there could
    // never be unmapped (the munmap row is window-confined), so it is declined
    // honestly rather than half-served (pheno-probe L21 leaked one every boot).
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(0x40001000ull, rw, pf, fd, 0),
                   (int)VIV_FORWARD, "a fixed map below the burrow window declines");

    // MAP_SHARED is the write-back semantics this whole arc refuses, arriving by
    // another door. Exact flag equality is what excludes it.
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(
                       addr, rw, (u64)(VIV_MAP_SHARED | VIV_MAP_FIXED), fd, 0),
                   (int)VIV_FORWARD, "MAP_SHARED declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(
                       addr, rw, pf | (u64)VIV_MAP_ANONYMOUS, fd, 0),
                   (int)VIV_FORWARD, "MAP_ANONYMOUS is the OTHER arm, not this one");

    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(addr, rw, pf, (u64)-1, 0),
                   (int)VIV_FORWARD, "fd == -1 declines on the fd-backed arm");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_file_decide(addr, rw, pf, fd, 1),
                   (int)VIV_FORWARD, "a misaligned offset declines");

    // ---- arm 3 (dynlink.c:851) -----------------------------------------------

    // THE MEASURED CALL: the bss tail, gated in musl on memsz > filesz && PF_W,
    // so its prot always carries R|W and its offset is always 0.
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_anon_decide(addr, rw, pfa, (u64)-1, 0),
                   (int)VIV_TRANSLATED, "RW private fixed anon is the measured shape");

    // PROT_NONE is admitted on BOTH anon arms since B-1a, and minted exactly
    // (none under an RW ceiling): a fixed PROT_NONE over an existing mapping is
    // a guard, and a guard that faults is what it now gets. Until the raise
    // existed the fixed arm declined -- a writable page where a guard was asked
    // for would have been a hole, not a degradation.
    TEST_EXPECT_EQ((int)vivarium_mmap_decide(addr, 0, (u64)(VIV_MAP_PRIVATE |
                                                            VIV_MAP_ANONYMOUS),
                                             (u64)-1, 0),
                   (int)VIV_TRANSLATED, "the NON-fixed anon arm admits PROT_NONE");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_anon_decide(addr, 0, pfa, (u64)-1, 0),
                   (int)VIV_TRANSLATED, "and so does the FIXED anon arm -- a real guard (B-1a)");

    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_anon_decide(addr, rx, pfa, (u64)-1, 0),
                   (int)VIV_FORWARD, "PROT_EXEC declines on the anon arm (I-42/CAP_JIT)");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_anon_decide(addr, rw, pfa, 3, 0),
                   (int)VIV_FORWARD, "a real fd declines on the anonymous arm");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_anon_decide(addr, rw, pfa, (u64)-1, 0x1000),
                   (int)VIV_FORWARD, "a nonzero offset declines on the anonymous arm");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_anon_decide(0, rw, pfa, (u64)-1, 0),
                   (int)VIV_FORWARD, "a fixed anon map at NULL declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_anon_decide(0x40001000ull, rw, pfa, (u64)-1, 0),
                   (int)VIV_FORWARD, "a fixed anon map below the burrow window declines (B-1a')");
}

// The FOUR mmap arms are pairwise DISJOINT. Every decider's comment claims it;
// without this they would only agree with each other. The dispatch site relies
// on it to make its try-order free rather than load-bearing -- if some tuple
// were admitted by two arms, the order would silently decide which semantics a
// guest receives, and D-3b's arms differ in whether the guest gets shared
// demand-paged file bytes or a private eager copy.
void test_vivarium_mmap_arms_disjoint(void) {
    // Sweep the cross product of every prot/flag/fd/offset value either arm
    // reasons about. Cheap and exhaustive over the interesting space -- far more
    // convincing than a handful of hand-picked tuples, and it is the shape that
    // would catch a FUTURE widening of either arm colliding with the other.
    const u64 prots[] = {
        0, VIV_PROT_READ, VIV_PROT_WRITE, VIV_PROT_EXEC,
        VIV_PROT_READ | VIV_PROT_WRITE, VIV_PROT_READ | VIV_PROT_EXEC,
        VIV_PROT_WRITE | VIV_PROT_EXEC,
        VIV_PROT_READ | VIV_PROT_WRITE | VIV_PROT_EXEC,
        VIV_PROT_BTI, VIV_PROT_MTE,
    };
    const u64 flags[] = {
        0, VIV_MAP_SHARED, VIV_MAP_PRIVATE, VIV_MAP_FIXED, VIV_MAP_ANONYMOUS,
        VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS,
        VIV_MAP_PRIVATE | VIV_MAP_FIXED,
        VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS | VIV_MAP_FIXED,
        VIV_MAP_PRIVATE | VIV_MAP_FIXED_NOREPLACE,
        VIV_MAP_SHARED | VIV_MAP_ANONYMOUS,
        VIV_MAP_SHARED | VIV_MAP_ANONYMOUS | VIV_MAP_FIXED,
        VIV_MAP_SHARED_VALIDATE | VIV_MAP_ANONYMOUS,
    };
    const u64 fds[]  = { 0, 3, (u64)-1, 0xFFFFFFFFull };
    const u64 offs[] = { 0, 1, 0x1000 };
    // The FIXED arms judge `addr`, so it joins the sweep: 0, a misaligned value
    // and a page below the burrow window (B-1a': the fixed arms are confined to
    // it) must reach the decliners, and a real page inside the window must
    // reach admission.
    const u64 addrs[] = { 0, 0x1000, 0x1001, 0x40000000ull, 0x100001000ull };

    int adm_file = 0, adm_anon = 0, adm_fixed_file = 0, adm_fixed_anon = 0;
    int adm_shared = 0, adm_fixed_shared = 0;
    for (unsigned ai = 0; ai < sizeof(addrs) / sizeof(addrs[0]); ai++)
    for (unsigned pi = 0; pi < sizeof(prots) / sizeof(prots[0]); pi++)
    for (unsigned fi = 0; fi < sizeof(flags) / sizeof(flags[0]); fi++)
    for (unsigned di = 0; di < sizeof(fds)   / sizeof(fds[0]);   di++)
    for (unsigned oi = 0; oi < sizeof(offs)  / sizeof(offs[0]);  oi++) {
        u64 a = addrs[ai], pr = prots[pi], fl = flags[fi];
        u64 fd = fds[di],  off = offs[oi];
        TEST_ASSERT(vivarium_mmap_arms_disjoint(a, pr, fl, fd, off),
                    "no tuple may be admitted by more than ONE mmap arm");
        if (vivarium_mmap_file_decide(pr, fl, fd, off) == VIV_TRANSLATED)
            adm_file++;
        if (vivarium_mmap_decide(a, pr, fl, fd, off) == VIV_TRANSLATED)
            adm_anon++;
        if (vivarium_mmap_fixed_file_decide(a, pr, fl, fd, off) == VIV_TRANSLATED)
            adm_fixed_file++;
        if (vivarium_mmap_fixed_anon_decide(a, pr, fl, fd, off) == VIV_TRANSLATED)
            adm_fixed_anon++;
        if (vivarium_mmap_shared_anon_decide(a, pr, fl, fd, off) == VIV_TRANSLATED)
            adm_shared++;
        if (vivarium_mmap_fixed_shared_anon_decide(a, pr, fl, fd, off) == VIV_TRANSLATED)
            adm_fixed_shared++;
    }

    // Disjointness is satisfiable by admitting NOTHING, so the sweep proves
    // nothing until EVERY arm is shown to admit something inside it. These are
    // the checks that keep the loop above from passing vacuously -- and they are
    // per-arm rather than a total, because a total is satisfied by one arm
    // admitting everything while another admits nothing at all.
    TEST_ASSERT(adm_file       > 0, "the sweep must reach the FILE arm's domain");
    TEST_ASSERT(adm_anon       > 0, "the sweep must reach the anon arm's domain");
    TEST_ASSERT(adm_fixed_file > 0, "the sweep must reach the FIXED FILE domain");
    TEST_ASSERT(adm_fixed_anon > 0, "the sweep must reach the FIXED anon domain");
    TEST_ASSERT(adm_shared       > 0, "the sweep must reach the shared anon domain");
    TEST_ASSERT(adm_fixed_shared > 0, "the sweep must reach the FIXED shared anon domain");
}

// Votes 117 + 119: the shared anonymous arms' domains -- the private anon arms'
// with MAP_SHARED for MAP_PRIVATE. Each decline is asserted beside the admitted
// call one variable away.
void test_vivarium_mmap_shared_domain(void) {
    const u64 rw = VIV_PROT_READ | VIV_PROT_WRITE, m1 = (u64)-1;
    const u64 sh = VIV_MAP_SHARED | VIV_MAP_ANONYMOUS;
    const u64 at = EXEC_USER_BURROW_BASE + 0x1000ull;
    TEST_EXPECT_EQ((int)vivarium_mmap_shared_anon_decide(0, rw, sh, m1, 0),
                   (int)VIV_TRANSLATED, "MAP_SHARED|MAP_ANONYMOUS RW is admitted");
    TEST_EXPECT_EQ((int)vivarium_mmap_shared_anon_decide(0, 0, sh, m1, 0),
                   (int)VIV_TRANSLATED, "and PROT_NONE");
    TEST_EXPECT_EQ((int)vivarium_mmap_shared_anon_decide(0, rw | VIV_PROT_EXEC, sh, m1, 0),
                   (int)VIV_FORWARD, "PROT_EXEC declines (I-42)");
    TEST_EXPECT_EQ((int)vivarium_mmap_shared_anon_decide(0, rw, VIV_MAP_SHARED, m1, 0),
                   (int)VIV_FORWARD, "MAP_SHARED without MAP_ANONYMOUS declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_shared_anon_decide(0, rw,
                                                         VIV_MAP_PRIVATE | VIV_MAP_ANONYMOUS, m1, 0),
                   (int)VIV_FORWARD, "the private call is the private arm's");
    TEST_EXPECT_EQ((int)vivarium_mmap_shared_anon_decide(0, rw, sh | VIV_MAP_FIXED, m1, 0),
                   (int)VIV_FORWARD, "MAP_FIXED is the fixed arm's");
    TEST_EXPECT_EQ((int)vivarium_mmap_shared_anon_decide(0, rw, sh, 3, 0),
                   (int)VIV_FORWARD, "an unnormalized descriptor declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_shared_anon_decide(at, rw, sh | VIV_MAP_FIXED, m1, 0),
                   (int)VIV_TRANSLATED, "the fixed shared call inside the window is admitted");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_shared_anon_decide(0, rw, sh | VIV_MAP_FIXED, m1, 0),
                   (int)VIV_FORWARD, "at NULL it declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_shared_anon_decide(at + 1, rw, sh | VIV_MAP_FIXED, m1, 0),
                   (int)VIV_FORWARD, "misaligned it declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_shared_anon_decide(0x40000000ull, rw,
                                                               sh | VIV_MAP_FIXED, m1, 0),
                   (int)VIV_FORWARD, "below the burrow window it declines");
    TEST_EXPECT_EQ((int)vivarium_mmap_fixed_shared_anon_decide(at, rw, sh, m1, 0),
                   (int)VIV_FORWARD, "without MAP_FIXED it is the other arm's");
}

// The clone argument domain (LINEAGE L-3d). This row hands a guest a second
// PROCESS, so every decline is asserted by NAME and by REASON -- three distinct
// classes of widening are being refused here and a mask test would admit all of
// them at once.
void test_vivarium_clone_domain(void) {
    // A plausible stack: nonzero, 16-aligned, in the user half. The decide does
    // not check alignment or range (SYS_RFORK's own gate does, and re-stating
    // it here would be a second copy of a rule that must not drift), so this is
    // just "a stack a caller might pass".
    const u64 sp = 0x0000004000010000ull;

    // POISONED between uses. `mode` is only meaningful on VIV_TRANSLATED, so
    // seeding it with the WRONG mode before each admitted call is what makes the
    // assertions below real rather than a reading of a leftover.
    enum viv_clone_mode m;

    // The shape musl's posix_spawn sends. posix_spawn.c:198 --
    //   __clone(child, stack+sizeof stack, CLONE_VM|CLONE_VFORK|SIGCHLD, &args)
    const u64 ok = (u64)(VIV_CLONE_VM | VIV_CLONE_VFORK | VIV_CLONE_SIGCHLD);
    m = VIV_CLONE_MODE_FORK;
    TEST_EXPECT_EQ((int)vivarium_clone_decide(ok, sp, &m),
                   (int)VIV_TRANSLATED, "CLONE_VM|CLONE_VFORK|SIGCHLD is the admitted shape");
    TEST_ASSERT(m == VIV_CLONE_MODE_VFORK, "the vfork shape SHARES the address space (RFMEM)");

    // THE FORK SHAPE (L-6a). musl's fork() -> _Fork() emits exactly
    // clone(SIGCHLD, 0), and L-4/L-5 built the private copy-on-write address
    // space its child needs. Two separate claims, because a widening that got
    // the second one wrong would hand a fork child a SHARED address space and
    // suspend its parent -- and the verdict alone cannot tell those apart.
    const u64 forkw = (u64)VIV_CLONE_FLAGS_FORK;
    m = VIV_CLONE_MODE_VFORK;
    TEST_EXPECT_EQ((int)vivarium_clone_decide(forkw, 0, &m),
                   (int)VIV_TRANSLATED, "clone(SIGCHLD, 0) is fork() -- admitted since L-6a");
    TEST_ASSERT(m == VIV_CLONE_MODE_FORK, "the fork shape COPIES the address space (RFPROC alone)");

    // The `stack` rule INVERTS between the shapes, so both arms are pinned:
    // zero is REQUIRED to decline under RFMEM (below) and REQUIRED to be served
    // here, because under RFPROC alone zero means INHERIT and that is what
    // fork() means. A single shared rule would have to be wrong for one of them.
    m = VIV_CLONE_MODE_VFORK;
    TEST_EXPECT_EQ((int)vivarium_clone_decide(forkw, sp, &m),
                   (int)VIV_TRANSLATED, "fork with an explicit stack is still fork");
    TEST_ASSERT(m == VIV_CLONE_MODE_FORK, "an explicit stack does not make it a vfork");

    // THE DECISION THIS CHUNK HAD TO MAKE, and the reason it is not the same as
    // L-3c-2's. A caller that sets CLONE_VM and CLEARS CLONE_VFORK has said "do
    // not suspend me" in the only vocabulary Linux gives it. Serving it anyway
    // -- which the kernel primitive would happily do, since the suspend is keyed
    // on RFMEM -- turns a working program into a deadlock the moment the child
    // neither execs nor exits promptly. So it declines, and the guest gets an
    // answer it can act on instead of a hang with our name on it.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       (u64)(VIV_CLONE_VM | VIV_CLONE_SIGCHLD), sp, &m),
                   (int)VIV_FORWARD,
                   "CLONE_VM without CLONE_VFORK declines -- never a suspend unasked");

    // N-3: THE PTHREAD WORD is served now, as VIV_CLONE_MODE_THREAD. This is the
    // exact word musl's pthread_create emits. Both the verdict AND the mode are
    // pinned: a widening that returned FORK/VFORK here would route a thread
    // through sys_rfork_core (a new Proc, a new pid) instead of a Thread in the
    // caller's Proc, and the verdict alone cannot tell those apart.
    m = VIV_CLONE_MODE_FORK;
    TEST_EXPECT_EQ((int)vivarium_clone_decide((u64)VIV_CLONE_FLAGS_THREAD, sp, &m),
                   (int)VIV_TRANSLATED, "the pthread word 0x007D0F00 is served (N-3)");
    TEST_ASSERT(m == VIV_CLONE_MODE_THREAD, "the pthread word is a THREAD, not a fork/vfork");
    TEST_ASSERT((u64)VIV_CLONE_FLAGS_THREAD == 0x007D0F00ull,
                "and the word under test IS musl's clone flag word");

    // A thread MUST carry its own stack -- two threads on one stack corrupt each
    // other (the RFMEM child_sp invariant). A zero-stack thread word declines, so
    // the crux never links a Thread with a null SP_EL0.
    TEST_EXPECT_EQ((int)vivarium_clone_decide((u64)VIV_CLONE_FLAGS_THREAD, 0, &m),
                   (int)VIV_FORWARD, "a thread with no stack declines -- SP_EL0 is mandatory");

    // The thread word is EXACT too: one extra bit is a shape nobody has reasoned
    // about. CLONE_CHILD_SETTID (which musl's word does NOT set) on top declines
    // rather than riding along.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       (u64)VIV_CLONE_FLAGS_THREAD | (u64)VIV_CLONE_CHILD_SETTID, sp, &m),
                   (int)VIV_FORWARD, "thread|CHILD_SETTID declines -- the thread word is exact");

    // A stray CLONE_THREAD bit on the VFORK word is NOT the thread word (it lacks
    // FS/FILES/SIGHAND/SYSVSEM/SETTLS/PARENT_SETTID/CHILD_CLEARTID/DETACHED), so
    // it declines by exact-equality -- a fork-with-a-concurrency-bit is a shape
    // nobody emits. This is why THREAD is a separate exact word, not a bit
    // admitted into the fork/vfork words.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       ok | (u64)VIV_CLONE_THREAD, sp, &m),
                   (int)VIV_FORWARD, "vfork-word|CLONE_THREAD declines -- not the exact thread word");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       ok | (u64)VIV_CLONE_FILES, sp, &m),
                   (int)VIV_FORWARD, "CLONE_FILES on the vfork word declines -- the table is COPIED");

    // The fork word is EXACT too -- L-6a widened the domain by one word, not
    // into a mask. CLONE_FILES on top of it would share the handle table, which
    // is a different Plan 9 flag (RFFDG) and still refused.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       forkw | (u64)VIV_CLONE_FILES, 0, &m),
                   (int)VIV_FORWARD, "fork|CLONE_FILES declines -- the fork word is exact");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       forkw | (u64)VIV_CLONE_SETTLS, 0, &m),
                   (int)VIV_FORWARD, "fork|CLONE_SETTLS declines -- x3 is not read either");

    // THE GARBAGE-REGISTER GUARD, asserted from the domain side, and scoped to
    // the FORK/VFORK arms. Each of these bits makes one of x2/x3/x4 MEANINGFUL,
    // and those arms' safety argument is that they never read them: a literal 0
    // for child_tls, parent_tid/child_tid ignored. Adding one to the VFORK word
    // must decline -- musl's __clone leaves all three registers holding
    // posix_spawn's caller garbage. (The THREAD word carries SETTLS +
    // PARENT_SETTID + CHILD_CLEARTID DELIBERATELY and is the separate exact arm,
    // served above, that DOES read them; keeping the words separate is exactly
    // what makes this fork-arm claim literally true.)
    TEST_EXPECT_EQ((int)vivarium_clone_decide(ok | (u64)VIV_CLONE_SETTLS, sp, &m),
                   (int)VIV_FORWARD, "vfork|CLONE_SETTLS declines -- x3 not read on this arm");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(ok | (u64)VIV_CLONE_PARENT_SETTID, sp, &m),
                   (int)VIV_FORWARD, "vfork|CLONE_PARENT_SETTID declines -- x2 not read on this arm");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(ok | (u64)VIV_CLONE_CHILD_SETTID, sp, &m),
                   (int)VIV_FORWARD, "vfork|CLONE_CHILD_SETTID declines -- x4 not read on this arm");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(ok | (u64)VIV_CLONE_CHILD_CLEARTID, sp, &m),
                   (int)VIV_FORWARD, "vfork|CLONE_CHILD_CLEARTID declines -- x4 not read on this arm");

    // The exit signal is the LOW BYTE, not a flag, and only SIGCHLD is
    // admitted: `exits()` posts `child_exit` unconditionally (I-19), so any
    // other request -- including 0, "no signal", which is what a detached child
    // asks for -- would get a note it did not ask for.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       (u64)(VIV_CLONE_VM | VIV_CLONE_VFORK), sp, &m),
                   (int)VIV_FORWARD, "exit signal 0 declines -- child_exit posts regardless");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       (u64)(VIV_CLONE_VM | VIV_CLONE_VFORK | 15u), sp, &m),
                   (int)VIV_FORWARD, "a non-SIGCHLD exit signal declines");
    // The same rule on the fork word. clone(0, 0) is a detached child asking
    // for no exit signal at all, and `exits()` posts child_exit regardless.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(0, 0, &m),
                   (int)VIV_FORWARD, "a bare clone(0) declines -- no exit signal is unservable");

    // A ZERO stack is `vfork()` proper, and option B SERVES it AS A FORK
    // (2026-08-31; LINEAGE.md 3.1). Plan 9 has no two-Procs-one-stack shape, so
    // rather than weaken SYS_RFORK's child_sp rule (option A, anti-lineage) the
    // null-stack vfork maps to a private copy-on-write child -- conformant,
    // since POSIX makes anything but _exit/exec after vfork undefined. The
    // verdict AND mode are both pinned: a widening that returned VFORK here
    // would hand a null child_sp to SYS_RFORK's RFMEM gate (which refuses it)
    // OR, worse, share the parent's stack -- the exact hazard the fork mapping
    // avoids. mode MUST be FORK, i.e. the SAME shape clone(SIGCHLD,0) yields two
    // assertions above.
    m = VIV_CLONE_MODE_VFORK;
    TEST_EXPECT_EQ((int)vivarium_clone_decide(ok, 0, &m),
                   (int)VIV_TRANSLATED, "stack==0 vfork is SERVED (option B) -- not declined");
    TEST_ASSERT(m == VIV_CLONE_MODE_FORK, "null-stack vfork forks (private COW), never RFMEM");

    // THE HIGH HALF IS READ, unlike every other decide in this file -- and that
    // asymmetry is the point. mmap/openat narrow to 32 bits because their Linux
    // parameters ARE `int`; clone's is an `unsigned long`, so narrowing would be
    // an assumption about Linux's own source rather than about its ABI. Under
    // that uncertainty the stricter reading wins, and it costs nothing: musl's
    // clone.s zero-extends (`uxtw x0,w2`), so the high half is always 0 from the
    // real consumer. Reverting to a `(u32)` cast fails HERE.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(0xDEADBEEF00000000ull | ok, sp, &m),
                   (int)VIV_FORWARD,
                   "a high-half bit declines -- clone's flags word is 64-bit");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(0xDEADBEEF00000000ull | forkw, 0, &m),
                   (int)VIV_FORWARD,
                   "the fork word is full-width too -- a high-half bit declines");
    TEST_EXPECT_EQ((int)vivarium_clone_decide(
                       0xDEADBEEF00000000ull | (u64)VIV_CLONE_FLAGS_THREAD, sp, &m),
                   (int)VIV_FORWARD,
                   "the thread word is full-width too -- a high-half bit declines");

    // FAIL CLOSED on a NULL out-param. The shell cannot then read an
    // uninitialised `mode` and choose the wrong shape by accident.
    TEST_EXPECT_EQ((int)vivarium_clone_decide(ok, sp, NULL),
                   (int)VIV_FORWARD, "a NULL mode_out declines");

    // clone is a TIER-2 row -- it needs the exception frame, so it can never be
    // a renumber. Pinned here so a future edit cannot demote it to T1, which
    // would copy all six argument words verbatim into SYS_RFORK and hand the
    // child musl's garbage x2 as its TPIDR_EL0. execve is TIER2 for the same
    // structural reason (L-6a): it rewrites the frame rather than filling it.
    {
        u64 args[VIV_NARGS];
        struct viv_call out;
        viv_fill_args(args);
        TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_CLONE, args, &out),
                       (int)VIV_TIER2, "clone is TIER2 -- never a renumber");
        TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_EXECVE, args, &out),
                       (int)VIV_TIER2, "execve is TIER2 -- never a renumber");
    }
}

// vivarium.futex_decide -- the op classifier (N-3). musl's default pthread path
// emits exactly WAIT/WAKE/REQUEUE; every other op forwards to a clean ENOSYS.
// Dropping REQUEUE is the one that ships a green single-waiter demo and then
// deadlocks pthread_cond_broadcast (>=2 waiters on a default mutex), so it is
// pinned SERVED here -- a regression to ENOSYS on op 3 fails this test.
void test_vivarium_futex_decide(void) {
    enum viv_futex_op op;

    // The three served ops. Poisoned between uses (the mode is only meaningful
    // on VIV_TRANSLATED), so each assertion reads a fresh classification.
    op = VIV_FUTEX_OP_REQUEUE;
    TEST_EXPECT_EQ((int)vivarium_futex_decide(0, &op), (int)VIV_TRANSLATED, "op 0 is served");
    TEST_ASSERT(op == VIV_FUTEX_OP_WAIT, "op 0 is FUTEX_WAIT");
    op = VIV_FUTEX_OP_WAIT;
    TEST_EXPECT_EQ((int)vivarium_futex_decide(1, &op), (int)VIV_TRANSLATED, "op 1 is served");
    TEST_ASSERT(op == VIV_FUTEX_OP_WAKE, "op 1 is FUTEX_WAKE");
    op = VIV_FUTEX_OP_WAIT;
    TEST_EXPECT_EQ((int)vivarium_futex_decide(3, &op), (int)VIV_TRANSLATED, "op 3 is served");
    TEST_ASSERT(op == VIV_FUTEX_OP_REQUEUE, "op 3 is FUTEX_REQUEUE -- broadcast needs it");

    // The flag bits are STRIPPED: PRIVATE (0x80), CLOCK_REALTIME (0x100). musl's
    // private mutex/cond set PRIVATE, so the base op must survive the mask.
    op = VIV_FUTEX_OP_REQUEUE;
    TEST_EXPECT_EQ((int)vivarium_futex_decide(0 | VIV_FUTEX_PRIVATE_FLAG, &op),
                   (int)VIV_TRANSLATED, "WAIT|PRIVATE is served");
    TEST_ASSERT(op == VIV_FUTEX_OP_WAIT, "the PRIVATE bit is stripped, not classified");
    op = VIV_FUTEX_OP_WAIT;
    TEST_EXPECT_EQ((int)vivarium_futex_decide(
                       1 | VIV_FUTEX_PRIVATE_FLAG | VIV_FUTEX_CLOCK_REALTIME, &op),
                   (int)VIV_TRANSLATED, "WAKE|PRIVATE|CLOCK_REALTIME is served");
    TEST_ASSERT(op == VIV_FUTEX_OP_WAKE, "both flag bits are stripped");

    // The opt-in robust/PI ops FORWARD (a clean ENOSYS), never a wrong translate.
    TEST_EXPECT_EQ((int)vivarium_futex_decide(2 /* FD, deprecated */, &op),
                   (int)VIV_FORWARD, "op 2 (FD) forwards");
    TEST_EXPECT_EQ((int)vivarium_futex_decide(4 /* CMP_REQUEUE */, &op),
                   (int)VIV_FORWARD, "CMP_REQUEUE forwards -- musl uses plain REQUEUE");
    TEST_EXPECT_EQ((int)vivarium_futex_decide(5 /* WAKE_OP */, &op),
                   (int)VIV_FORWARD, "WAKE_OP forwards");
    TEST_EXPECT_EQ((int)vivarium_futex_decide(6 /* LOCK_PI */, &op),
                   (int)VIV_FORWARD, "LOCK_PI forwards -- PI is opt-in");
    TEST_EXPECT_EQ((int)vivarium_futex_decide(9 /* WAIT_BITSET */, &op),
                   (int)VIV_FORWARD, "WAIT_BITSET forwards");

    // Fail closed on a NULL out-param.
    TEST_EXPECT_EQ((int)vivarium_futex_decide(0, NULL),
                   (int)VIV_FORWARD, "a NULL op_out forwards");

    // The row is wired: 98 is TIER2. Sub-ceiling (98 == native TTY_CONT) but
    // reached only through the phenotype dispatch, so the native twin is never
    // dispatched for a phenotype caller.
    {
        u64 args[VIV_NARGS];
        struct viv_call out;
        viv_fill_args(args);
        TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_FUTEX, args, &out),
                       (int)VIV_TIER2, "futex is a TIER2 row (N-3)");
    }
}

// vivarium.futex_wait_time -- torpor waits an hour at most, and a FUTEX_WAIT may ask
// for more. The numbers are written out: a limit that moved would move both sides of
// a comparison with the constant.
void test_vivarium_futex_wait_time(void) {
    const s64 hour_us = 3600000000ll;
    const s64 top     = 0x7FFFFFFFFFFFFFFFll;
    static const struct { s64 sec, nsec, us; bool cut; } ok[] = {
        { 0, 0, 0, false },                          // a look, not a wait
        { 0, 1, 1, false },                          // a wait, not a look
        { 0, 1000, 1, false },
        { 0, 1001, 2, false },
        { 1, 999999999, 2000000, false },
        { 3599, 999999000, 3599999999ll, false },
        { 3599, 999999999, 3600000000ll, false },    // rounded up to the hour: not cut
        { 3600, 0, 3600000000ll, false },
    };
    for (u32 i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        s64 us = -7;
        bool cut = !ok[i].cut;
        TEST_ASSERT(vivarium_futex_wait_us(ok[i].sec, ok[i].nsec, &us, &cut), "a valid time");
        TEST_EXPECT_EQ(us, ok[i].us, "the time in microseconds, rounded up");
        TEST_EXPECT_EQ(cut, ok[i].cut, "a time of an hour at most is not cut");
    }

    static const struct { s64 sec, nsec; } longer[] = {
        { 3600, 1 }, { 3601, 0 }, { 7200, 0 },
        { 0x7FFFFFFFFFFFFFFFll / 1000000, 0 },       // the last that fits as microseconds
        { 0x7FFFFFFFFFFFFFFFll / 1000000 + 1, 0 },
        { 0x7FFFFFFFFFFFFFFFll, 999999999 },         // "for ever"
    };
    for (u32 i = 0; i < sizeof(longer) / sizeof(longer[0]); i++) {
        s64 us = -7;
        bool cut = false;
        TEST_ASSERT(vivarium_futex_wait_us(longer[i].sec, longer[i].nsec, &us, &cut),
                    "a time longer than an hour is valid");
        TEST_EXPECT_EQ(us, hour_us, "it is cut to an hour");
        TEST_ASSERT(cut, "and the cut is told");
    }

    s64 us = -7;
    bool cut = false;
    TEST_ASSERT(!vivarium_futex_wait_us(-1, 0, &us, &cut), "negative seconds are refused");
    TEST_ASSERT(!vivarium_futex_wait_us(-top - 1, 0, &us, &cut), "the least number too");
    TEST_ASSERT(!vivarium_futex_wait_us(0, -1, &us, &cut), "negative nanoseconds are refused");
    TEST_ASSERT(!vivarium_futex_wait_us(0, 1000000000, &us, &cut), "a whole second of them too");
    TEST_ASSERT(!vivarium_futex_wait_us(7200, 1000000000, &us, &cut), "also behind a long time");
    TEST_ASSERT(us == -7 && !cut, "a refusal writes nothing");
    TEST_ASSERT(!vivarium_futex_wait_us(1, 0, NULL, &cut), "a NULL time is refused");
    TEST_ASSERT(!vivarium_futex_wait_us(1, 0, &us, NULL), "a NULL cut is refused");

    // -110 is what the caller reads as "your time is over".
    TEST_EXPECT_EQ(vivarium_futex_wait_answer(-110, false), -110ll, "a whole wait ran out");
    TEST_EXPECT_EQ(vivarium_futex_wait_answer(-110, true), 0ll, "a cut wait ran out: go on");
    static const s64 through[] = { 0, -4, -14, -22 };   // a wake, EINTR, EFAULT, EINVAL
    for (u32 i = 0; i < sizeof(through) / sizeof(through[0]); i++) {
        TEST_EXPECT_EQ(vivarium_futex_wait_answer(through[i], false), through[i], "as it is");
        TEST_EXPECT_EQ(vivarium_futex_wait_answer(through[i], true), through[i], "cut or not");
    }
}

// vivarium.futex_wait_cut -- the call itself, with an "hour" of 5 ms. A wait that asked for
// more ends as a wake, and one that asked for less has had its time.
static struct { u64 va; long rc[2]; u64 took_ns[2]; volatile bool over; } g_fc;

static long fc_waits(void *arg) {
    (void)arg;
    const u32 word = 1;
    const s64 time[2][2] = { { 3600, 0 }, { 0, 3000000 } };
    for (u32 i = 0; i < 2; i++) {
        struct exception_context x;
        for (int r = 0; r < 31; r++) x.regs[r] = 0;
        if (uaccess_copy_out(g_fc.va, &word, sizeof(word)) != 0 ||
            uaccess_copy_out(g_fc.va + 64u, time[i], sizeof(time[i])) != 0) break;
        x.regs[8] = VIV_LINUX_FUTEX; x.regs[0] = g_fc.va; x.regs[1] = VIV_FUTEX_PRIVATE_FLAG;
        x.regs[2] = word;            x.regs[3] = g_fc.va + 64u;
        const u64 t0 = timer_now_ns();
        TEST_SYSCALL_DISPATCH(&x);
        g_fc.took_ns[i] = timer_now_ns() - t0;
        g_fc.rc[i] = (long)x.regs[0];
    }
    __atomic_store_n(&g_fc.over, true, __ATOMIC_RELEASE);
    return 0;
}

// No note is posted before both waits are over.
static bool fc_until_over(void *arg) {
    (void)arg;
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_fc.over, __ATOMIC_ACQUIRE) && test_limit_left(&dl)) sched();
    return false;
}

void test_vivarium_futex_wait_cut(void) {
    struct Proc *p = test_caught_proc(/*linux_pheno=*/true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    g_fc.over  = false;
    g_fc.rc[0] = g_fc.rc[1] = 0x7fffffff;
    g_fc.took_ns[0] = g_fc.took_ns[1] = 0;
    g_fc.va    = test_user_pages(p, PAGE_SIZE);
    const s64 hour = g_viv_futex_longest_us;
    g_viv_futex_longest_us = 5000;
    struct test_caught_leg leg = test_caught_run(g_fc.va ? p : NULL, fc_waits, fc_until_over, NULL, NULL, false);
    g_viv_futex_longest_us = hour;
    test_caught_proc_free(p, &leg);
    TEST_ASSERT(leg.joined && g_fc.over, "both waits came to an end");
    TEST_EXPECT_EQ(g_fc.rc[0], 0L, "a cut wait that ran out is a wake");
    TEST_EXPECT_EQ(g_fc.rc[1], -(long)T_E_TIMEDOUT, "a whole one that ran out is over");
    // Whoever asks again after a wake would otherwise do so without a pause.
    TEST_ASSERT(g_fc.took_ns[0] >= 4990000u, "the cut wait slept until the cut");
    TEST_ASSERT(g_fc.took_ns[1] >= 2990000u, "the whole one for its time");
}

// -----------------------------------------------------------------------------
// vivarium.wait4_domain — the option-word map (LINEAGE L-6b, §5.5).
//
// The row that lets a guest reap what L-6a let it create. Its risk is entirely
// NUMERIC: Linux's option bits and Thylacine's WAIT_* bits agree on two values
// and disagree on the third, with Linux's WEXITED sitting exactly on
// WAIT_CONTINUED. So the assertions below are about VALUES, not just verdicts.
// -----------------------------------------------------------------------------
void test_vivarium_wait4_domain(void) {
    // POISONED before every admitted call, in the clone_domain discipline: the
    // fields are only meaningful on VIV_TRANSLATED, so seeding them WRONG is
    // what makes the reads below real rather than a leftover.
    struct viv_wait_opts o;

    // THE COLLISION, stated as an executable fact rather than a comment. This
    // is the whole reason wait4 is a translator: two of the three bits are the
    // identity by coincidence, and the third is not -- and the value it would
    // collide with is occupied by a DIFFERENT Linux flag.
    TEST_ASSERT((u32)VIV_WNOHANG   == (u32)WAIT_WNOHANG,
                "WNOHANG is the identity (1) -- by coincidence, not by design");
    TEST_ASSERT((u32)VIV_WUNTRACED == (u32)WAIT_UNTRACED,
                "WUNTRACED is the identity (2) -- likewise");
    TEST_ASSERT((u32)VIV_WCONTINUED != (u32)WAIT_CONTINUED,
                "WCONTINUED is NOT the identity: Linux 8 vs Thylacine 4");
    TEST_ASSERT((u32)VIV_WEXITED == (u32)WAIT_CONTINUED,
                "and the gap is OCCUPIED -- Linux WEXITED is numerically "
                "WAIT_CONTINUED, so a passthrough would silently opt a guest "
                "into continue-reports AND the packed status encoding");

    // The plain shape: `wait(&st)` -> waitpid(-1, &st, 0) -> wait4(-1, &st, 0, 0).
    o.nohang = o.untraced = o.continued = true;
    TEST_EXPECT_EQ((int)vivarium_wait4_decide(0, 0, &o),
                   (int)VIV_TRANSLATED, "options 0 is the plain blocking wait");
    TEST_ASSERT(!o.nohang && !o.untraced && !o.continued,
                "options 0 asks for nothing -- every field clear");

    // Each admitted bit ALONE, so a map that happened to set the right field
    // for the wrong bit cannot pass by accident.
    o.nohang = false; o.untraced = true; o.continued = true;
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WNOHANG, 0, &o),
                   (int)VIV_TRANSLATED, "WNOHANG is admitted");
    TEST_ASSERT(o.nohang && !o.untraced && !o.continued, "WNOHANG sets ONLY nohang");

    o.nohang = true; o.untraced = false; o.continued = true;
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WUNTRACED, 0, &o),
                   (int)VIV_TRANSLATED, "WUNTRACED is admitted");
    TEST_ASSERT(!o.nohang && o.untraced && !o.continued, "WUNTRACED sets ONLY untraced");

    // THE LOAD-BEARING ONE. Linux bit 8 must reach `.continued`; the shell then
    // turns that into WAIT_CONTINUED (bit 4). A passthrough would instead set a
    // bit the native handler rejects as unknown, so the guest's WCONTINUED wait
    // would fail outright.
    o.nohang = true; o.untraced = true; o.continued = false;
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WCONTINUED, 0, &o),
                   (int)VIV_TRANSLATED, "WCONTINUED is admitted");
    TEST_ASSERT(!o.nohang && !o.untraced && o.continued,
                "Linux bit 8 sets ONLY continued -- the non-identity map");

    // Options COMPOSE, which is why the admitted word is a MASK here and an
    // EXACT value in the clone/mmap rows: every subset of these three is a
    // meaningful request, whereas musl emits exactly one mmap flags word.
    o.nohang = o.untraced = o.continued = false;
    TEST_EXPECT_EQ((int)vivarium_wait4_decide(
                       (u64)(VIV_WNOHANG | VIV_WUNTRACED | VIV_WCONTINUED), 0, &o),
                   (int)VIV_TRANSLATED, "the three admitted bits compose");
    TEST_ASSERT(o.nohang && o.untraced && o.continued, "all three carry together");

    // THE DANGEROUS INPUT. WEXITED belongs to waitid, not wait4 -- but musl
    // defines it in the same header a guest includes, so a confused caller
    // reaches it, and its VALUE is WAIT_CONTINUED. Declining is what keeps the
    // mistranslation from being expressible at all.
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WEXITED, 0, &o),
                   (int)VIV_FORWARD,
                   "WEXITED declines -- it is waitid's, and it sits on WAIT_CONTINUED");
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WNOWAIT, 0, &o),
                   (int)VIV_FORWARD, "WNOWAIT declines -- also waitid's");

    // The Linux-only trio. Excluded as a DOMAIN matter, not an oversight: all
    // three discriminate thread-children from process-children, and Thylacine's
    // process table does not draw that line (a Thread is not a child). There is
    // nothing to approximate them with.
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WALL, 0, &o),
                   (int)VIV_FORWARD, "__WALL declines -- no thread/process child split");
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WCLONE, 0, &o),
                   (int)VIV_FORWARD, "__WCLONE declines -- likewise");
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WNOTHREAD, 0, &o),
                   (int)VIV_FORWARD, "__WNOTHREAD declines -- likewise");

    // A valid bit alongside an invalid one declines the WHOLE word. Masking the
    // known bits out and proceeding would serve a request the caller did not
    // make, which is the failure mode an allow-list exists to prevent.
    TEST_EXPECT_EQ((int)vivarium_wait4_decide(
                       (u64)(VIV_WNOHANG | VIV_WEXITED), 0, &o),
                   (int)VIV_FORWARD, "one bad bit declines the whole word");

    // rusage. musl's waitpid and wait pass a literal 0 (src/process/waitpid.c),
    // so this only turns away a deliberate wait4(..., &ru) -- and it turns it
    // away rather than zeroing the struct, which would be a stored lie about a
    // child that used no CPU.
    TEST_EXPECT_EQ((int)vivarium_wait4_decide(0, 0x40000000ull, &o),
                   (int)VIV_FORWARD, "a non-NULL rusage declines");
    TEST_EXPECT_EQ((int)vivarium_wait4_decide((u64)VIV_WNOHANG, 1, &o),
                   (int)VIV_FORWARD, "even an unaligned junk rusage declines");

    // NARROWED TO 32 BITS, the OPPOSITE of clone_domain's full-width read -- and
    // the asymmetry is the ABI, not a preference. Linux declares wait4's
    // `options` as `int`, so a caller that leaves x2 sign-extended must be read
    // identically to one that zero-extends. clone's `flags` is an unsigned long,
    // which is why THAT comparison keeps the high half.
    o.nohang = o.untraced = o.continued = true;
    TEST_EXPECT_EQ((int)vivarium_wait4_decide(0xDEADBEEF00000000ull, 0, &o),
                   (int)VIV_TRANSLATED, "the high half is not part of an `int` options word");
    TEST_ASSERT(!o.nohang && !o.untraced && !o.continued,
                "a high-half-only word still asks for nothing");

    // FAIL CLOSED on a NULL out-param, so a shell that ignores the verdict
    // cannot read an uninitialised struct and compose flags from garbage.
    TEST_EXPECT_EQ((int)vivarium_wait4_decide(0, 0, NULL),
                   (int)VIV_FORWARD, "a NULL out declines");

    // wait4 is TIER-2, never a renumber: the option map, the conditional status
    // pack, and the ECHILD mapping all live in the shell. A demotion to T1 would
    // copy the option word verbatim into SYS_WAIT_PID, where the unknown-bit
    // gate would reject WCONTINUED outright and WEXITED would sail through as
    // WAIT_CONTINUED.
    {
        u64 args[VIV_NARGS];
        struct viv_call out;
        viv_fill_args(args);
        out.nr = 0xDEADu;
        TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_WAIT4, args, &out),
                       (int)VIV_TIER2, "wait4 is TIER2 -- never a renumber");
        TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");
    }
}

// -----------------------------------------------------------------------------
// vivarium.signal_map — the signal<->note decode (V-6, §6.22).
//
// Asserts each mapped signal by NAME rather than sweeping a range, so a future
// edit that silently re-points SIGPIPE at the wrong note fails here. The
// UNMAPPED set is asserted just as explicitly: those are decisions (no note
// carries them), not gaps, and collapsing them into "default" would lose that.
// -----------------------------------------------------------------------------
void test_vivarium_signal_map(void) {
    // Every mapped row, checked individually.
    TEST_ASSERT(viv_signal_note(VIV_SIGINT)   == VIV_SIGNOTE_INTERRUPT,
                "SIGINT -> interrupt");
    TEST_ASSERT(viv_signal_note(VIV_SIGTERM)  == VIV_SIGNOTE_TERM,
                "SIGTERM -> term: its own note, so a per-signal disposition "
                "stays representable (V-6b) and a death reads back as SIGTERM");
    TEST_ASSERT(viv_signal_note(VIV_SIGKILL)  == VIV_SIGNOTE_KILL,
                "SIGKILL -> kill");
    TEST_ASSERT(viv_signal_note(VIV_SIGPIPE)  == VIV_SIGNOTE_PIPE,
                "SIGPIPE -> pipe");
    TEST_ASSERT(viv_signal_note(VIV_SIGCHLD)  == VIV_SIGNOTE_CHILD_EXIT,
                "SIGCHLD -> child_exit");
    TEST_ASSERT(viv_signal_note(VIV_SIGSEGV)  == VIV_SIGNOTE_SNARE_SEGV,
                "SIGSEGV -> snare:segv");
    TEST_ASSERT(viv_signal_note(VIV_SIGBUS)   == VIV_SIGNOTE_SNARE_BUS,
                "SIGBUS -> snare:bus");
    TEST_ASSERT(viv_signal_note(VIV_SIGILL)   == VIV_SIGNOTE_SNARE_ILL,
                "SIGILL -> snare:ill");
    TEST_ASSERT(viv_signal_note(VIV_SIGFPE)   == VIV_SIGNOTE_SNARE_FPE,
                "SIGFPE -> snare:fpe");
    TEST_ASSERT(viv_signal_note(VIV_SIGHUP)   == VIV_SIGNOTE_TTY_HUP,
                "SIGHUP -> tty:hup");
    TEST_ASSERT(viv_signal_note(VIV_SIGQUIT)  == VIV_SIGNOTE_TTY_QUIT,
                "SIGQUIT -> tty:quit");
    TEST_ASSERT(viv_signal_note(VIV_SIGWINCH) == VIV_SIGNOTE_TTY_WINCH,
                "SIGWINCH -> tty:winch");
    TEST_ASSERT(viv_signal_note(VIV_SIGTSTP)  == VIV_SIGNOTE_TTY_SUSP,
                "SIGTSTP -> tty:susp");
    TEST_ASSERT(viv_signal_note(VIV_SIGTTIN)  == VIV_SIGNOTE_TTY_TTIN,
                "SIGTTIN -> tty:ttin");
    TEST_ASSERT(viv_signal_note(VIV_SIGCONT)  == VIV_SIGNOTE_TTY_CONT,
                "SIGCONT -> tty:cont");

    // The UNMAPPED set, asserted by name. Each is a decision with a reason
    // recorded at the mapper's default arm; a future "fix" that invents a
    // delivery for one of these must come here and say why.
    TEST_ASSERT(viv_signal_note(14) == VIV_SIGNOTE_NONE, "SIGALRM: no timer note");
    TEST_ASSERT(viv_signal_note(VIV_SIGUSR1) == VIV_SIGNOTE_USR1, "SIGUSR1 -> usr1");
    TEST_ASSERT(viv_signal_note(VIV_SIGUSR2) == VIV_SIGNOTE_USR2, "SIGUSR2 -> usr2");
    TEST_ASSERT(viv_signal_note(VIV_SIGABRT) == VIV_SIGNOTE_SNARE_ABORT,
                "SIGABRT -> snare:abort: a self-directed raise() dies of it");
    TEST_ASSERT(viv_signal_note(VIV_SIGSTOP) == VIV_SIGNOTE_NONE,
                "SIGSTOP: uncatchable, no note");
    TEST_ASSERT(viv_signal_note(34) == VIV_SIGNOTE_NONE,
                "realtime range needs queued siginfo (Tier 2)");

    // Out of range both ways -- 0 is not a signal, 65 is past _NSIG-1.
    TEST_ASSERT(viv_signal_note(0)  == VIV_SIGNOTE_NONE, "0 is not a signal");
    TEST_ASSERT(viv_signal_note(65) == VIV_SIGNOTE_NONE, "65 is past the range");
}

// -----------------------------------------------------------------------------
// vivarium.sigaction_domain — the rt_sigaction argument domain (V-6, §6.22).
// -----------------------------------------------------------------------------
void test_vivarium_sigaction_domain(void) {
    const u64 H = 0x400000;   // a plausible handler VA
    const u64 R = VIV_SA_RESTORER;

    // V-6b pinned this as VIV_FORWARD ("a real handler declines until V-6c can
    // deliver to it") and said the assertion would INVERT when the frame landed.
    // It has: the Tier-1 frame exists, so a handler with a restorer installs.
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGINT, H, R, 8) == VIV_TRANSLATED,
                "V-6c: a real handler with SA_RESTORER now installs");

    // SIG_DFL / SIG_IGN need no trampoline -- nothing returns from them. This
    // is the load-bearing case: signal(SIGPIPE, SIG_IGN) is the single most
    // common signal call in real programs and it must work with no handler
    // machinery at all.
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGPIPE, VIV_SIG_IGN, 0, 8)
                    == VIV_TRANSLATED,
                "SIG_IGN admitted without SA_RESTORER");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGPIPE, VIV_SIG_DFL, 0, 8)
                    == VIV_TRANSLATED,
                "SIG_DFL admitted without SA_RESTORER");

    // THE ARGUMENT DOMAIN: a real handler WITHOUT a restorer declines. We will
    // not synthesise one -- the only alternative is an executable vDSO page,
    // and the vDSO is deliberately RO+XN (I-12/I-13).
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGINT, H, 0, 8) == VIV_FORWARD,
                "handler without SA_RESTORER declines");

    // Uncatchable by POSIX; Linux answers EINVAL for both. Recording a
    // disposition for SIGKILL would be a stored lie -- I-19's N-4 makes the
    // `kill` note non-catchable on the Thylacine side too.
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGKILL, H, R, 8) == VIV_FORWARD,
                "SIGKILL declines");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGSTOP, H, R, 8) == VIV_FORWARD,
                "SIGSTOP declines");

    // SIG_ERR is POSIX-invalid. Without this check the recorded handler is -1
    // and a later delivery jumps there (the pouch layer's F11 audit close).
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGINT, VIV_SIG_ERR, R, 8)
                    == VIV_FORWARD,
                "SIG_ERR declines");

    // No note carries it -> a disposition we could record but never act on.
    TEST_ASSERT(vivarium_sigaction_decide(14, H, R, 8) == VIV_FORWARD,
                "SIGALRM declines: no note carries it");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGTERM, VIV_SIG_IGN, 0, 8)
                    == VIV_TRANSLATED,
                "SIGTERM may be ignored: `term` is its own note");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGABRT, VIV_SIG_IGN, 0, 8)
                    == VIV_FORWARD,
                "SIGABRT cannot be ignored: a snare:* death is never queued");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGABRT, VIV_SIG_DFL, 0, 8)
                    == VIV_TRANSLATED,
                "SIGABRT at SIG_DFL is already true (musl's abort() asks it)");

    // UNDELIVERABLE notes take SIG_DFL and nothing else. An EL0 fault runs
    // proc_fault_terminate -> exits() without ever calling notes_post, so there
    // is no queue entry to catch or ignore -- but SIG_DFL is exactly what
    // already happens, so admitting it stores no lie.
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGSEGV, VIV_SIG_DFL, 0, 8)
                    == VIV_TRANSLATED,
                "SIGSEGV + SIG_DFL admitted: terminate is what already happens");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGSEGV, VIV_SIG_IGN, 0, 8)
                    == VIV_FORWARD,
                "SIGSEGV + SIG_IGN declines: nothing to ignore, the fault "
                "terminates before any queue is consulted");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGBUS, H, R, 8) == VIV_FORWARD,
                "a SIGBUS handler declines: it could never be called");

    // SIGCHLD + SIG_IGN is Linux's AUTO-REAP, not "ignore". Thylacine reaps
    // only through wait_pid, so honouring the surface meaning would leave a
    // guest with zombies it believes are gone.
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGCHLD, VIV_SIG_IGN, 0, 8)
                    == VIV_FORWARD,
                "SIGCHLD + SIG_IGN declines: it means auto-reap on Linux");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGCHLD, VIV_SIG_DFL, 0, 8)
                    == VIV_TRANSLATED,
                "SIGCHLD + SIG_DFL is still fine");

    // Range and sigsetsize.
    TEST_ASSERT(vivarium_sigaction_decide(0,  H, R, 8) == VIV_FORWARD, "sig 0");
    TEST_ASSERT(vivarium_sigaction_decide(65, H, R, 8) == VIV_FORWARD, "sig 65");
    TEST_ASSERT(vivarium_sigaction_decide(VIV_SIGINT, H, R, 16) == VIV_FORWARD,
                "sigsetsize must be 8");
}

// -----------------------------------------------------------------------------
// vivarium.sigset_to_notemask — the mask decode (V-6, §6.22).
// -----------------------------------------------------------------------------
void test_vivarium_sigset_to_notemask(void) {
    // The real NOTE_BIT_* numbering, passed in so vivarium.c stays free of
    // kernel headers. These values are notes.h's.
    const struct viv_notebit_map m = {
        .interrupt = 0, .kill = 1, .pipe = 2, .child_exit = 3,
        .snare = 4, .tty = 5, .term = 7, .usr1 = 8, .usr2 = 9,
    };

    // One signal -> one bit.
    TEST_ASSERT(viv_sigset_to_notemask(1ULL << (VIV_SIGPIPE - 1), &m) == (1ULL << 2),
                "SIGPIPE -> NOTE_BIT_PIPE");
    TEST_ASSERT(viv_sigset_to_notemask(1ULL << (VIV_SIGUSR1 - 1), &m) == (1ULL << 8),
                "SIGUSR1 -> NOTE_BIT_USR1");
    TEST_ASSERT(viv_sigset_to_notemask(1ULL << (VIV_SIGUSR2 - 1), &m) == (1ULL << 9),
                "SIGUSR2 -> NOTE_BIT_USR2");
    TEST_ASSERT(viv_sigset_to_notemask(1ULL << (VIV_SIGCHLD - 1), &m) == (1ULL << 3),
                "SIGCHLD -> NOTE_BIT_CHILD_EXIT");

    // SIGINT owns `interrupt` and SIGTERM owns `term`: two bits, so blocking
    // one leaves the other deliverable. Before V-6b the union was one bit by a
    // collapse; between V-6b and S-2, SIGTERM contributed nothing.
    u64 both = (1ULL << (VIV_SIGINT - 1)) | (1ULL << (VIV_SIGTERM - 1));
    TEST_ASSERT(viv_sigset_to_notemask(both, &m) == ((1ULL << 0) | (1ULL << 7)),
                "SIGINT|SIGTERM -> the interrupt bit and the term bit");
    TEST_ASSERT(viv_sigset_to_notemask(1ULL << (VIV_SIGTERM - 1), &m) == (1ULL << 7),
                "SIGTERM alone -> the term bit only");

    // The whole snare family folds onto ONE bit, because notes.h has a single
    // NOTE_BIT_SNARE covering the fault family.
    u64 faults = (1ULL << (VIV_SIGSEGV - 1)) | (1ULL << (VIV_SIGBUS - 1)) |
                 (1ULL << (VIV_SIGILL - 1))  | (1ULL << (VIV_SIGFPE - 1)) |
                 (1ULL << (VIV_SIGABRT - 1));
    TEST_ASSERT(viv_sigset_to_notemask(faults, &m) == (1ULL << 4),
                "the snare family folds onto one bit");

    // SIGKILL is DROPPED, not translated. This is what makes musl's
    // __block_all_sigs (which sets every bit, SIGKILL included) translatable
    // at all -- and it agrees with both sides: POSIX says SIGKILL is unmaskable
    // and I-19's N-4 says the `kill` note bypasses the mask.
    TEST_ASSERT(viv_sigset_to_notemask(1ULL << (VIV_SIGKILL - 1), &m) == 0,
                "SIGKILL is never maskable");

    // Unmapped signals are dropped rather than declining the whole call.
    TEST_ASSERT(viv_sigset_to_notemask(1ULL << 13 /* SIGALRM */, &m) == 0,
                "SIGALRM drops: nothing can deliver it either");

    // The wide mask musl actually sends: every bit set. Everything mappable
    // appears, SIGKILL does not.
    u64 all = viv_sigset_to_notemask(~0ULL, &m);
    TEST_ASSERT((all & (1ULL << 1)) == 0, "block-all still excludes kill");
    TEST_ASSERT(all == ((1ULL << 0) | (1ULL << 2) | (1ULL << 3) |
                        (1ULL << 4) | (1ULL << 5) | (1ULL << 7) |
                        (1ULL << 8) | (1ULL << 9)),
                "block-all covers exactly the eight maskable notes");

    // Fail closed on a NULL map rather than dereferencing it.
    TEST_ASSERT(viv_sigset_to_notemask(~0ULL, NULL) == 0, "NULL map -> 0");

    // The `how`/sigsetsize domain.
    TEST_ASSERT(vivarium_sigprocmask_decide(VIV_SIG_BLOCK, 8) == VIV_TRANSLATED,
                "SIG_BLOCK admitted");
    TEST_ASSERT(vivarium_sigprocmask_decide(VIV_SIG_SETMASK, 8) == VIV_TRANSLATED,
                "SIG_SETMASK admitted");
    TEST_ASSERT(vivarium_sigprocmask_decide(3, 8) == VIV_FORWARD, "bad how");
    TEST_ASSERT(vivarium_sigprocmask_decide(VIV_SIG_BLOCK, 16) == VIV_FORWARD,
                "sigsetsize must be 8");
}

// -----------------------------------------------------------------------------
// vivarium.handler_mask — the mask a handler runs under (Linux
// signal_delivered: blocked |= sa_mask; blocked |= sig unless SA_NODEFER).
// The delivery path stores this in note_mask for the handler's duration and
// rt_sigreturn puts the pre-handler mask back (notes.phenotype_sigreturn_
// restores_mask covers that half; the probe's L237-L244 the wiring).
// -----------------------------------------------------------------------------
void test_vivarium_handler_mask(void) {
    const struct viv_notebit_map m = {
        .interrupt = 0, .kill = 1, .pipe = 2, .child_exit = 3,
        .snare = 4, .tty = 5, .term = 7, .usr1 = 8, .usr2 = 9,
    };
    const u64 CHILD = 1ULL << 3, INTR = 1ULL << 0, PIPE = 1ULL << 2,
              TTY = 1ULL << 5;

    // mask | sa_mask | sig: the pre-handler mask is KEPT, sa_mask added, the
    // delivered signal added.
    u64 hm = vivarium_handler_mask(CHILD, 1ULL << (VIV_SIGINT - 1), 0,
                                   VIV_SIGPIPE, &m);
    TEST_ASSERT(hm == (CHILD | INTR | PIPE), "mask | sa_mask | sig");

    // SA_NODEFER: sa_mask still applied, the signal itself NOT added.
    hm = vivarium_handler_mask(CHILD, 1ULL << (VIV_SIGINT - 1), VIV_SA_NODEFER,
                               VIV_SIGPIPE, &m);
    TEST_ASSERT(hm == (CHILD | INTR), "SA_NODEFER omits the delivered signal");

    // Both additions go through the forward translation: a tty-family sa_mask
    // entry blocks the FAMILY bit (the coarseness the mask row reports), and
    // SIGKILL in sa_mask is dropped, never a bit.
    hm = vivarium_handler_mask(0, (1ULL << (VIV_SIGWINCH - 1)) |
                                  (1ULL << (VIV_SIGKILL - 1)), 0,
                               VIV_SIGINT, &m);
    TEST_ASSERT(hm == (TTY | INTR), "sa_mask via the same coarse translation; SIGKILL dropped");

    // An empty sa_mask still blocks the delivered signal (musl's plain signal()
    // installs with sa_mask = 0): the common case.
    hm = vivarium_handler_mask(0, 0, 0, VIV_SIGCHLD, &m);
    TEST_ASSERT(hm == CHILD, "empty sa_mask: exactly the delivered signal");

    // A signal with no note adds no bit (SIGALRM = 14); an out-of-range signum
    // adds nothing rather than shifting by 64+.
    hm = vivarium_handler_mask(0, 0, 0, 14, &m);
    TEST_ASSERT(hm == 0, "a note-less signal adds no bit");
    hm = vivarium_handler_mask(INTR, 0, 0, 0, &m);
    TEST_ASSERT(hm == INTR, "signum 0 adds nothing (no shift by -1)");
    hm = vivarium_handler_mask(INTR, 0, 0, 65, &m);
    TEST_ASSERT(hm == INTR, "signum > VIV_NSIG adds nothing");
}

// -----------------------------------------------------------------------------
// vivarium.signal_exclusivity — the domain rule that makes a per-signal
// disposition representable at all (V-6b, §6.22).
// -----------------------------------------------------------------------------
//
// A disposition is per-SIGNAL; a note carries no signal identity. So a signal
// may only carry one if it is the ONLY signal mapped to its note -- otherwise
// honouring the request silences a second signal the guest said nothing about.
// This is also what makes the REVERSE direction (note -> signal) well-defined,
// which is what the notes_post discard needs.
void test_vivarium_signal_exclusivity(void) {
    // Every mapped signal owns its note outright. V-6b made this universal by
    // evicting SIGTERM from `interrupt`; before that, SIGINT failed here -- and
    // SIGINT is precisely the signal a shell ignores.
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGINT),
                "SIGINT owns `interrupt` alone (the V-6b eviction)");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGPIPE),  "SIGPIPE");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGCHLD),  "SIGCHLD");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGKILL),  "SIGKILL");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGHUP),   "SIGHUP");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGQUIT),  "SIGQUIT");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGWINCH), "SIGWINCH");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGTSTP),  "SIGTSTP");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGTTIN),  "SIGTTIN");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGCONT),  "SIGCONT");

    // The tty family shares ONE MASK BIT but five distinct NAMES, so each still
    // owns its own note. That distinction is the whole reason the reverse map
    // takes a name rather than a bit.
    TEST_ASSERT(viv_signal_note(VIV_SIGHUP) != viv_signal_note(VIV_SIGQUIT),
                "tty:hup and tty:quit are different notes despite one mask bit");

    // Each fault signal owns its own snare note too -- they are separate notes
    // that merely share NOTE_BIT_SNARE.
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGSEGV), "SIGSEGV");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGBUS),  "SIGBUS");

    // An unmapped signal owns nothing -- there is no note to own.
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGTERM), "SIGTERM owns term");
    TEST_ASSERT(viv_signal_owns_note_exclusively(VIV_SIGABRT), "SIGABRT owns snare:abort");
    TEST_ASSERT(!viv_signal_owns_note_exclusively(14), "SIGALRM owns nothing");
    TEST_ASSERT(!viv_signal_owns_note_exclusively(0),  "0 is not a signal");
    TEST_ASSERT(!viv_signal_owns_note_exclusively(65), "65 is past the range");
}

// -----------------------------------------------------------------------------
// vivarium.signote_deliverable — which notes can actually reach a queue.
// -----------------------------------------------------------------------------
//
// MEASURED against notes.c, not assumed: g_known_notes holds interrupt / kill /
// pipe / child_exit / tty:*, and NOT snare:*. proc_fault_terminate calls
// exits(name) directly, so a fault never reaches notes_post at all.
void test_vivarium_signote_deliverable(void) {
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_INTERRUPT),  "interrupt");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_TERM),       "term");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_USR1),       "usr1");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_USR2),       "usr2");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_KILL),       "kill");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_PIPE),       "pipe");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_CHILD_EXIT), "child_exit");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_TTY_HUP),    "tty:hup");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_TTY_QUIT),   "tty:quit");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_TTY_WINCH),  "tty:winch");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_TTY_SUSP),   "tty:susp");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_TTY_TTIN),   "tty:ttin");
    TEST_ASSERT(viv_signote_is_deliverable(VIV_SIGNOTE_TTY_CONT),   "tty:cont");

    // The snare family is NOT in g_known_notes. A SIGSEGV handler could never
    // be called, so the domain refuses to store one.
    TEST_ASSERT(!viv_signote_is_deliverable(VIV_SIGNOTE_SNARE_SEGV), "snare:segv");
    TEST_ASSERT(!viv_signote_is_deliverable(VIV_SIGNOTE_SNARE_BUS),  "snare:bus");
    TEST_ASSERT(!viv_signote_is_deliverable(VIV_SIGNOTE_SNARE_ILL),  "snare:ill");
    TEST_ASSERT(!viv_signote_is_deliverable(VIV_SIGNOTE_SNARE_FPE),  "snare:fpe");
    TEST_ASSERT(!viv_signote_is_deliverable(VIV_SIGNOTE_SNARE_ABORT), "snare:abort");
    TEST_ASSERT(!viv_signote_is_deliverable(VIV_SIGNOTE_NONE),       "NONE");
}

// The kill family's pure verdict (the signal chunk's S-2): which signals post a
// note through the gate, which only end the caller, and which are refused.
static bool kd_is(u64 sig, enum viv_kill_kind want, const char *name) {
    const char *got = (const char *)1;
    enum viv_kill_kind k = vivarium_kill_decide(sig, &got);
    if (k != want) return false;
    if (!name) return got == NULL;
    if (!got) return false;
    for (u32 i = 0; ; i++) {
        if (got[i] != name[i]) return false;
        if (!name[i]) return true;
    }
}

void test_vivarium_kill_decide(void) {
    TEST_ASSERT(kd_is(0, VIV_KILL_PROBE, NULL), "signal 0 probes");
    TEST_ASSERT(kd_is(VIV_SIGINT,  VIV_KILL_POST, NOTE_NAME_INTERRUPT), "SIGINT posts interrupt");
    TEST_ASSERT(kd_is(VIV_SIGTERM, VIV_KILL_POST, NOTE_NAME_TERM),      "SIGTERM posts term");
    TEST_ASSERT(kd_is(VIV_SIGKILL, VIV_KILL_POST, NOTE_NAME_KILL),      "SIGKILL posts kill");
    TEST_ASSERT(kd_is(VIV_SIGPIPE, VIV_KILL_POST, NOTE_NAME_PIPE),      "SIGPIPE posts pipe");
    TEST_ASSERT(kd_is(VIV_SIGCHLD, VIV_KILL_POST, NOTE_NAME_CHILD_EXIT), "SIGCHLD posts child_exit");
    TEST_ASSERT(kd_is(VIV_SIGABRT, VIV_KILL_SELF_DEATH, NOTE_NAME_SNARE_ABORT), "SIGABRT: snare:abort");
    TEST_ASSERT(kd_is(VIV_SIGSEGV, VIV_KILL_SELF_DEATH, NOTE_NAME_SNARE_SEGV),  "SIGSEGV: snare:segv");
    TEST_ASSERT(kd_is(VIV_SIGBUS,  VIV_KILL_SELF_DEATH, NOTE_NAME_SNARE_BUS),   "SIGBUS: snare:bus");
    TEST_ASSERT(kd_is(VIV_SIGILL,  VIV_KILL_SELF_DEATH, NOTE_NAME_SNARE_ILL),   "SIGILL: snare:ill");
    TEST_ASSERT(kd_is(VIV_SIGFPE,  VIV_KILL_SELF_DEATH, NOTE_NAME_SNARE_FPE),   "SIGFPE: snare:fpe");
    // tty:* is the line discipline's alone; no note carries the rest.
    TEST_ASSERT(kd_is(VIV_SIGHUP,   VIV_KILL_REFUSE, NULL), "SIGHUP refused");
    TEST_ASSERT(kd_is(VIV_SIGQUIT,  VIV_KILL_REFUSE, NULL), "SIGQUIT refused");
    TEST_ASSERT(kd_is(VIV_SIGWINCH, VIV_KILL_REFUSE, NULL), "SIGWINCH refused");
    TEST_ASSERT(kd_is(VIV_SIGTSTP,  VIV_KILL_REFUSE, NULL), "SIGTSTP refused");
    TEST_ASSERT(kd_is(VIV_SIGTTIN,  VIV_KILL_REFUSE, NULL), "SIGTTIN refused");
    TEST_ASSERT(kd_is(VIV_SIGCONT,  VIV_KILL_REFUSE, NULL), "SIGCONT refused");
    TEST_ASSERT(kd_is(VIV_SIGSTOP,  VIV_KILL_REFUSE, NULL), "SIGSTOP refused");
    TEST_ASSERT(kd_is(14,           VIV_KILL_REFUSE, NULL), "SIGALRM refused");
    TEST_ASSERT(kd_is(VIV_SIGUSR1,  VIV_KILL_POST, NOTE_NAME_USR1), "SIGUSR1 posts usr1");
    TEST_ASSERT(kd_is(VIV_SIGUSR2,  VIV_KILL_POST, NOTE_NAME_USR2), "SIGUSR2 posts usr2");
    TEST_ASSERT(kd_is(VIV_NSIG + 1, VIV_KILL_REFUSE, NULL), "past the last signal");
    TEST_ASSERT(vivarium_kill_decide(VIV_SIGTERM, NULL) == VIV_KILL_REFUSE,
                "a NULL out-pointer fails closed");
}

// -----------------------------------------------------------------------------
// vivarium.sigtab — the disposition table + the note-name reverse map (V-6b).
// -----------------------------------------------------------------------------
void test_vivarium_sigtab(void) {
    // The reverse map ROUND-TRIPS against the forward one for every deliverable
    // signal. Driving it from the forward map means a future edit to either
    // direction alone fails here rather than drifting silently.
    struct { u64 sig; const char *name; } rt[] = {
        { VIV_SIGINT,   NOTE_NAME_INTERRUPT  },
        { VIV_SIGKILL,  NOTE_NAME_KILL       },
        { VIV_SIGPIPE,  NOTE_NAME_PIPE       },
        { VIV_SIGCHLD,  NOTE_NAME_CHILD_EXIT },
        { VIV_SIGHUP,   NOTE_NAME_TTY_HUP    },
        { VIV_SIGQUIT,  NOTE_NAME_TTY_QUIT   },
        { VIV_SIGWINCH, NOTE_NAME_TTY_WINCH  },
        { VIV_SIGTSTP,  NOTE_NAME_TTY_SUSP   },
        { VIV_SIGTTIN,  NOTE_NAME_TTY_TTIN   },
        { VIV_SIGCONT,  NOTE_NAME_TTY_CONT   },
    };
    for (u32 i = 0; i < sizeof(rt) / sizeof(rt[0]); i++) {
        TEST_ASSERT(viv_signote_from_note_name(rt[i].name)
                        == viv_signal_note(rt[i].sig),
                    "note name round-trips to the signal's own note");
    }

    // Anything not in the supported set decodes to NONE -- never to a signal.
    TEST_ASSERT(viv_signote_from_note_name("snare:segv") == VIV_SIGNOTE_NONE,
                "snare:* is not postable, so it decodes to nothing");
    TEST_ASSERT(viv_signote_from_note_name("nonesuch") == VIV_SIGNOTE_NONE,
                "an unknown name is never treated as a signal");
    TEST_ASSERT(viv_signote_from_note_name(NULL) == VIV_SIGNOTE_NONE, "NULL");

    // The table itself. A Proc with no table ignores nothing -- which is why a
    // NULL-safe read matters: it is the state every native Proc is in forever.
    struct viv_ksigaction ign = { .handler = VIV_SIG_IGN };
    struct viv_ksigaction dfl = { .handler = VIV_SIG_DFL };
    struct viv_ksigaction hnd = { .handler = 0x400000, .flags = VIV_SA_RESTORER,
                                  .restorer = 0x400100, .mask = 0 };
    struct viv_ksigaction got;

    TEST_ASSERT(!viv_sigtab_note_ignored(NULL, VIV_SIGNOTE_PIPE),
                "no table -> nothing ignored");
    TEST_ASSERT(!viv_sigtab_set(NULL, VIV_SIGNOTE_PIPE, &ign),
                "setting through a NULL table fails rather than faulting");
    viv_sigtab_reset(NULL);   // #243: advertised NULL-safe; the battery's fourth arm
    TEST_ASSERT(!viv_sigtab_note_handler(NULL, VIV_SIGNOTE_PIPE, &got),
                "no table -> no handler");

    struct viv_sigtab tab;
    for (u32 i = 0; i < (u32)sizeof(tab); i++) ((u8 *)&tab)[i] = 0;

    // A ZEROED table reads as all-SIG_DFL. That is what lets the lazy
    // allocation in viv_sigtab_of skip an initialiser -- kzalloc IS the init.
    TEST_ASSERT(!viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_PIPE),
                "fresh table ignores nothing");
    TEST_ASSERT(!viv_sigtab_note_handler(&tab, VIV_SIGNOTE_PIPE, &got),
                "fresh table has no handler -- zero IS SIG_DFL");

    TEST_ASSERT(viv_sigtab_set(&tab, VIV_SIGNOTE_PIPE, &ign), "set IGN");
    TEST_ASSERT(viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_PIPE), "pipe ignored");
    TEST_ASSERT(!viv_sigtab_note_handler(&tab, VIV_SIGNOTE_PIPE, &got),
                "SIG_IGN is not a handler -- delivery must never jump to 1");

    // Entries are INDEPENDENT: ignoring one note must not ignore its neighbours.
    // With the tty family sharing a mask bit but not a note, this is the
    // property that lets a guest ignore SIGWINCH while SIGHUP still kills it.
    TEST_ASSERT(!viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_INTERRUPT),
                "ignoring pipe did not touch interrupt");
    TEST_ASSERT(viv_sigtab_set(&tab, VIV_SIGNOTE_TTY_WINCH, &ign), "winch");
    TEST_ASSERT(viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_TTY_WINCH), "winch set");
    TEST_ASSERT(!viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_TTY_HUP),
                "tty:hup stays deliverable though it shares a MASK bit");

    // V-6c: a REAL handler round-trips whole. The restorer is the part that
    // matters most -- it is the guest's own trampoline and the only way back
    // out of the handler.
    TEST_ASSERT(viv_sigtab_set(&tab, VIV_SIGNOTE_INTERRUPT, &hnd), "set handler");
    TEST_ASSERT(viv_sigtab_note_handler(&tab, VIV_SIGNOTE_INTERRUPT, &got),
                "handler reported");
    TEST_ASSERT(got.handler == 0x400000 && got.restorer == 0x400100 &&
                got.flags == VIV_SA_RESTORER,
                "the whole k_sigaction survives, restorer included");
    TEST_ASSERT(!viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_INTERRUPT),
                "a handler is not 'ignored'");

    // Clearing is a real operation, not just a set -- SIG_DFL after SIG_IGN.
    TEST_ASSERT(viv_sigtab_set(&tab, VIV_SIGNOTE_PIPE, &dfl), "clear");
    TEST_ASSERT(!viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_PIPE), "pipe restored");

    // Out of range is refused rather than writing past the array.
    TEST_ASSERT(!viv_sigtab_set(&tab, (enum viv_signote)VIV_SIGNOTE_COUNT, &ign),
                "out-of-range note refused");
    TEST_ASSERT(!viv_sigtab_note_ignored(&tab, (enum viv_signote)VIV_SIGNOTE_COUNT),
                "out-of-range read refused");
    TEST_ASSERT(!viv_sigtab_note_handler(&tab, (enum viv_signote)VIV_SIGNOTE_COUNT,
                                         &got),
                "out-of-range handler read refused");
    TEST_ASSERT(!viv_sigtab_note_handler(&tab, VIV_SIGNOTE_INTERRUPT, NULL),
                "a NULL out-pointer is refused rather than written through");

    // #102 F4: the SENTINEL is not an index. VIV_SIGNOTE_NONE == 0, so the old
    // `>= COUNT` gate admitted it and read act[0].
    //
    // Poisoning act[0] BY HAND is what makes this non-vacuous. Through the API
    // the slot is unwritable, and a zeroed slot answers "no handler / not
    // ignored" either way -- so a test that only called the accessors would
    // pass identically with the fix reverted. Writing the field directly is the
    // only way to ask the question the guard actually answers: when slot 0
    // holds something, does a NONE lookup find it?
    tab.act[0].handler  = 0x400000;
    tab.act[0].flags    = VIV_SA_RESTORER;
    tab.act[0].restorer = 0x400100;
    TEST_ASSERT(!viv_sigtab_note_handler(&tab, VIV_SIGNOTE_NONE, &got),
                "the sentinel resolves to no handler even when act[0] is set");
    tab.act[0].handler = VIV_SIG_IGN;
    TEST_ASSERT(!viv_sigtab_note_ignored(&tab, VIV_SIGNOTE_NONE),
                "the sentinel is not 'ignored' even when act[0] says SIG_IGN");

    // ...and it stays unwritable, which is what keeps the read guard's job
    // small: no API path can put a disposition in slot 0 to be found.
    TEST_ASSERT(!viv_sigtab_set(&tab, VIV_SIGNOTE_NONE, &hnd),
                "the sentinel cannot be written");
    TEST_ASSERT(tab.act[0].handler == VIV_SIG_IGN,
                "the refused set left act[0] untouched");
}

// -----------------------------------------------------------------------------
// vivarium.notemask_to_sigset — reporting a mask back honestly (V-6b).
// -----------------------------------------------------------------------------
void test_vivarium_notemask_to_sigset(void) {
    const struct viv_notebit_map m = {
        .interrupt = 0, .kill = 1, .pipe = 2, .child_exit = 3,
        .snare = 4, .tty = 5, .term = 7, .usr1 = 8, .usr2 = 9,
    };

    TEST_ASSERT(viv_notemask_to_sigset(1ULL << 2, &m)
                    == (1ULL << (VIV_SIGPIPE - 1)),
                "the pipe bit reports exactly SIGPIPE");
    TEST_ASSERT(viv_notemask_to_sigset(1ULL << 8, &m) == (1ULL << (VIV_SIGUSR1 - 1)),
                "the usr1 bit reports exactly SIGUSR1");
    TEST_ASSERT(viv_notemask_to_sigset(1ULL << 9, &m) == (1ULL << (VIV_SIGUSR2 - 1)),
                "the usr2 bit reports exactly SIGUSR2");

    // THE HONEST OVER-REPORT. One tty bit blocks six signals, so reading the
    // mask back names all six. Showing the guest the tidy answer it asked for
    // while blocking wider is the lie this avoids.
    u64 tty = viv_notemask_to_sigset(1ULL << 5, &m);
    TEST_ASSERT(tty & (1ULL << (VIV_SIGWINCH - 1)), "SIGWINCH reported");
    TEST_ASSERT(tty & (1ULL << (VIV_SIGHUP - 1)),
                "SIGHUP reported too -- blocking SIGWINCH really does block it");
    TEST_ASSERT(tty & (1ULL << (VIV_SIGQUIT - 1)), "SIGQUIT reported");
    TEST_ASSERT(tty & (1ULL << (VIV_SIGTSTP - 1)), "SIGTSTP reported");
    TEST_ASSERT(tty & (1ULL << (VIV_SIGTTIN - 1)), "SIGTTIN reported");
    TEST_ASSERT(tty & (1ULL << (VIV_SIGCONT - 1)), "SIGCONT reported");
    TEST_ASSERT((tty & (1ULL << (VIV_SIGPIPE - 1))) == 0,
                "and nothing outside the family");

    // SIGKILL is never blocked, so it is never reported blocked -- the mirror
    // of the forward direction dropping it.
    TEST_ASSERT((viv_notemask_to_sigset(~0ULL, &m) & (1ULL << (VIV_SIGKILL - 1)))
                    == 0,
                "block-everything still never reports SIGKILL");

    // A signal with no note is never reported blocked: nothing can deliver it,
    // so "blocked" would describe a state that does not exist.
    TEST_ASSERT((viv_notemask_to_sigset(~0ULL, &m) & (1ULL << 13 /* SIGALRM */))
                    == 0,
                "SIGALRM is never reported blocked -- it has no note");
    TEST_ASSERT(viv_notemask_to_sigset(1ULL << 7, &m) == (1ULL << (VIV_SIGTERM - 1)),
                "the term bit reports exactly SIGTERM");

    // Round-trip on the shape musl sends: block-all, read back, and every
    // signal that CAN be blocked appears.
    u64 notes = viv_sigset_to_notemask(~0ULL, &m);
    u64 back  = viv_notemask_to_sigset(notes, &m);
    TEST_ASSERT(back & (1ULL << (VIV_SIGINT - 1)),  "SIGINT survives the round trip");
    TEST_ASSERT(back & (1ULL << (VIV_SIGCHLD - 1)), "SIGCHLD survives");
    TEST_ASSERT(back & (1ULL << (VIV_SIGSEGV - 1)), "SIGSEGV survives");

    TEST_ASSERT(viv_notemask_to_sigset(~0ULL, NULL) == 0, "NULL map -> 0");
}

// -----------------------------------------------------------------------------
// vivarium.signote_reverse — note -> signal, and the Linux default table (V-6c).
//
// The reverse direction is what delivery uses to fill si_signo and x0, so it is
// the point where the V-6b exclusivity rule stops being tidiness and becomes
// load-bearing: without it there would be no single answer to give.
// -----------------------------------------------------------------------------
void test_vivarium_signote_reverse(void) {
    // Every signal that owns its note exclusively must round-trip through both
    // directions. Driven from viv_signal_note itself so a future row cannot be
    // added to one direction and forgotten in the other.
    for (u64 sig = 1; sig <= VIV_NSIG; sig++) {
        enum viv_signote n = viv_signal_note(sig);
        if (n == VIV_SIGNOTE_NONE) continue;
        if (!viv_signal_owns_note_exclusively(sig)) continue;
        TEST_ASSERT(viv_signote_to_signal(n) == sig,
                    "an exclusively-owned note maps back to its own signal");
    }

    TEST_ASSERT(viv_signote_to_signal(VIV_SIGNOTE_NONE) == 0,
                "NONE maps to no signal");
    TEST_ASSERT(viv_signote_to_signal(VIV_SIGNOTE_INTERRUPT) == VIV_SIGINT,
                "interrupt is SIGINT's alone since V-6b evicted SIGTERM");
    TEST_ASSERT(viv_signote_to_signal(VIV_SIGNOTE_TERM) == VIV_SIGTERM,
                "term is SIGTERM's");
    TEST_ASSERT(viv_signote_to_signal(VIV_SIGNOTE_USR1) == VIV_SIGUSR1, "usr1 is SIGUSR1's");
    TEST_ASSERT(viv_signote_to_signal(VIV_SIGNOTE_USR2) == VIV_SIGUSR2, "usr2 is SIGUSR2's");

    // The Linux default-action table. Of the signals, only these three do nothing by default;
    // getting the set wrong either drops a signal that should kill (too many)
    // or lets a queue fill with notes nothing consumes (too few).
    TEST_ASSERT(viv_signote_default_is_ignore(VIV_SIGNOTE_CHILD_EXIT), "SIGCHLD");
    TEST_ASSERT(viv_signote_default_is_ignore(VIV_SIGNOTE_TTY_WINCH), "SIGWINCH");
    TEST_ASSERT(viv_signote_default_is_ignore(VIV_SIGNOTE_TTY_CONT), "SIGCONT");
    TEST_ASSERT(viv_signote_default_is_ignore(VIV_SIGNOTE_THREADINT) &&
                viv_signote_to_signal(VIV_SIGNOTE_THREADINT) == 0, "threadint, which is no signal's");

    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_INTERRUPT), "SIGINT kills");
    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_TTY_HUP), "SIGHUP kills");
    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_TTY_QUIT), "SIGQUIT kills");
    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_PIPE), "SIGPIPE kills");
    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_KILL), "SIGKILL kills");
    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_NONE), "NONE");

    // SIGTSTP's default is STOP, not ignore. Reporting "ignore" would silently
    // discard a job-control signal; the kernel NDFLT-stop arm is task #15.
    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_TTY_SUSP),
                "SIGTSTP defaults to STOP, which is not 'ignore'");
    TEST_ASSERT(!viv_signote_default_is_ignore(VIV_SIGNOTE_TTY_TTIN), "nor is SIGTTIN's");
}

// -----------------------------------------------------------------------------
// vivarium.sigframe — the Tier-1 frame the guest reads (V-6c).
// -----------------------------------------------------------------------------
void test_vivarium_sigframe(void) {
    // The layout constants ARE the ABI. These are the numbers the aarch64
    // target compiler produces for musl's own declarations; the host compiler
    // gives 2328/2496 instead, because macOS `long double` is 8 bytes where
    // aarch64's is 16. Measuring on the wrong target is how that goes wrong.
    TEST_ASSERT(VIV_SIGINFO_SIZE == 128, "siginfo_t 128");
    TEST_ASSERT(VIV_UCONTEXT_SIZE == 4560, "ucontext_t 4560");
    TEST_ASSERT(VIV_SIGFRAME_SIZE == 4688, "rt_sigframe 4688");
    TEST_ASSERT((VIV_SIGFRAME_SIZE % 16u) == 0,
                "the frame size must be a multiple of 16 or the handler's sp "
                "loses its AAPCS64 alignment");
    TEST_ASSERT((VIV_SIGFRAME_TOTAL % 16u) == 0, "total 16-aligned");

    // Poison the buffer first: the builder must overwrite EVERY byte, pads
    // included, or a kernel stack frame reaches the guest (I-13).
    struct viv_sigframe_head f;
    for (u32 i = 0; i < (u32)sizeof(f); i++) ((u8 *)&f)[i] = 0xA5;

    u64 regs[31];
    for (u32 i = 0; i < 31; i++) regs[i] = 0x1000 + i;

    vivarium_build_sigframe(&f, VIV_SIGINT, 0x5ULL, regs,
                            0x7ff00000ull, 0x400abcull, 0x60000000ull);

    TEST_ASSERT(f.info.si_signo == (s32)VIV_SIGINT, "si_signo");
    TEST_ASSERT(f.info.si_errno == 0, "si_errno");
    TEST_ASSERT(f.info.si_code == VIV_SI_KERNEL, "si_code = SI_KERNEL");

    // The union must be ZERO, not poison: SI_KERNEL says "no further fields",
    // and leaking 0xA5 there would be a kernel-memory disclosure that a guest
    // could read as si_pid.
    for (u32 i = 0; i < (u32)sizeof(f.info.__pad1); i++)
        TEST_ASSERT(f.info.__pad1[i] == 0, "siginfo union zeroed, not poisoned");
    TEST_ASSERT(f.info.__pad0 == 0, "siginfo pad zeroed");

    TEST_ASSERT(f.uc.uc_flags == 0 && f.uc.uc_link == 0, "ucontext header");
    TEST_ASSERT(f.uc.ss_flags == 2 && f.uc.ss_sp == 0 && f.uc.ss_size == 0,
                "SS_DISABLE: sigaltstack is an ENOSYS row, so there is never "
                "an alternate stack to describe");
    TEST_ASSERT(f.uc.uc_sigmask[0] == 0x5ULL, "the saved mask is reported");
    for (u32 i = 1; i < 16; i++)
        TEST_ASSERT(f.uc.uc_sigmask[i] == 0, "sigset words 1..15 zeroed");
    for (u32 i = 0; i < (u32)sizeof(f.uc.__pad_mctx); i++)
        TEST_ASSERT(f.uc.__pad_mctx[i] == 0, "the mcontext alignment pad zeroed");

    // The interrupted context, which is the whole reason the frame is worth
    // writing: a crash reporter reading uc_mcontext.pc gets the real PC.
    for (u32 i = 0; i < 31; i++)
        TEST_ASSERT(f.uc.uc_mcontext.regs[i] == 0x1000 + i, "regs mirrored");
    TEST_ASSERT(f.uc.uc_mcontext.sp == 0x7ff00000ull, "sp");
    TEST_ASSERT(f.uc.uc_mcontext.pc == 0x400abcull, "pc");
    TEST_ASSERT(f.uc.uc_mcontext.pstate == 0x60000000ull, "pstate");
    TEST_ASSERT(f.uc.uc_mcontext.fault_address == 0,
                "no deliverable note is fault-generated -- snare:* never "
                "reaches a queue, so there is no faulting address to report");

    // The _aarch64_ctx chain terminator. A guest walking uc_mcontext.__reserved
    // must stop at once rather than following whatever was on the stack.
    TEST_ASSERT(f.uc.uc_mcontext.end_magic == 0 && f.uc.uc_mcontext.end_size == 0,
                "the record chain is terminated immediately -- no FPSIMD record "
                "is claimed, because note delivery does not save V regs (#96)");

    // NULL is refused rather than dereferenced.
    vivarium_build_sigframe(NULL, VIV_SIGINT, 0, regs, 0, 0, 0);

    // A NULL regs pointer leaves the register block zero rather than faulting.
    struct viv_sigframe_head g;
    vivarium_build_sigframe(&g, VIV_SIGPIPE, 0, NULL, 1, 2, 3);
    TEST_ASSERT(g.uc.uc_mcontext.regs[0] == 0 && g.uc.uc_mcontext.regs[30] == 0,
                "NULL regs -> zeroed register block, no fault");
    TEST_ASSERT(g.info.si_signo == (s32)VIV_SIGPIPE, "second build is clean");
}

// =============================================================================
// SOCKETS (V-5). The pure half: the argument domain, the address parse, the
// command builder, the connection-number parse, and the table.
// =============================================================================

void test_vivarium_socket_domain(void) {
    enum viv_net_proto proto = (enum viv_net_proto)0xff;
    s32 err = 0;

    // The two admitted shapes.
    TEST_ASSERT(vivarium_socket_decide(2, 1, 0, &proto, &err) && proto == VIV_NET_TCP,
                "AF_INET + SOCK_STREAM -> tcp");
    TEST_ASSERT(vivarium_socket_decide(2, 2, 0, &proto, &err) && proto == VIV_NET_UDP,
                "AF_INET + SOCK_DGRAM -> udp");
    // The family default protocol number is the same call.
    TEST_ASSERT(vivarium_socket_decide(2, 1, 6, &proto, &err) && proto == VIV_NET_TCP,
                "IPPROTO_TCP is the STREAM default, not a different socket");
    TEST_ASSERT(vivarium_socket_decide(2, 2, 17, &proto, &err) && proto == VIV_NET_UDP,
                "IPPROTO_UDP is the DGRAM default");

    // AF_INET6 declines with the errno a guest can act on -- NOT EINVAL, which
    // would make it retry the same address.
    TEST_ASSERT(!vivarium_socket_decide(10, 1, 0, &proto, &err), "AF_INET6 declines");
    TEST_ASSERT(err == T_E_AFNOSUPPORT, "AF_INET6 -> EAFNOSUPPORT, not EINVAL");
    TEST_ASSERT(!vivarium_socket_decide(1, 1, 0, &proto, &err), "AF_UNIX declines here");
    TEST_ASSERT(err == T_E_AFNOSUPPORT, "AF_UNIX -> EAFNOSUPPORT (the /srv path is pouch's)");

    // N-1a: the SOCK_NONBLOCK/SOCK_CLOEXEC type-word flags are ADMITTED now
    // (masked off before the base-type switch; the shell applies them to the ctl
    // fd). musl's DNS socket -- socket(DGRAM|CLOEXEC|NONBLOCK) -- is the consumer
    // that needs them; refusing them hung the resolver's recvmsg drain loop.
    TEST_ASSERT(vivarium_socket_decide(2, 1 | 04000, 0, &proto, &err)
                && proto == VIV_NET_TCP,
                "SOCK_STREAM|SOCK_NONBLOCK is admitted (flag masked, base recognised)");
    TEST_ASSERT(vivarium_socket_decide(2, 2 | 02000000 | 04000, 0, &proto, &err)
                && proto == VIV_NET_UDP,
                "SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK (the DNS socket) is admitted");
    // An UNKNOWN high bit is still refused -- no honest translation exists.
    TEST_ASSERT(!vivarium_socket_decide(2, 1 | 0x40000000, 0, &proto, &err),
                "an unknown type-word flag is refused");
    TEST_ASSERT(err == T_E_INVAL, "unknown type flag -> EINVAL");

    // No /net analogue.
    TEST_ASSERT(!vivarium_socket_decide(2, 5, 0, &proto, &err), "SOCK_SEQPACKET declines");
    TEST_ASSERT(err == T_E_PROTONOSUPPORT, "SOCK_SEQPACKET -> EPROTONOSUPPORT");
    TEST_ASSERT(!vivarium_socket_decide(2, 3, 0, &proto, &err), "SOCK_RAW declines");
    // A protocol number that contradicts the type.
    TEST_ASSERT(!vivarium_socket_decide(2, 1, 17, &proto, &err),
                "SOCK_STREAM + IPPROTO_UDP is not a socket netd can serve");

    // Fail closed on NULL outputs.
    TEST_ASSERT(!vivarium_socket_decide(2, 1, 0, NULL, &err), "NULL proto -> false");
    TEST_ASSERT(!vivarium_socket_decide(2, 1, 0, &proto, NULL), "NULL err -> false");

    TEST_ASSERT(vivarium_net_proto_dir(VIV_NET_TCP)[0] == 't', "tcp dir");
    TEST_ASSERT(vivarium_net_proto_dir(VIV_NET_UDP)[0] == 'u', "udp dir");
}

void test_vivarium_getsockopt_domain(void) {
    s32 err = -1;

    // The one admitted point.
    TEST_ASSERT(vivarium_getsockopt_decide(1, 4, &err) && err == 0,
                "(SOL_SOCKET, SO_ERROR) is the served point");

    // Every other option DECLINES to T_E_NOSYS -- the T2 "declined these
    // arguments" path -- so the guest's fallback behaves exactly as it did
    // under the blanket ENOSYS row. SO_REUSEADDR is the option a server
    // actually issues; TCP_NODELAY (level 6) is the tuning knob curl issues.
    TEST_ASSERT(!vivarium_getsockopt_decide(1, 2, &err), "SO_REUSEADDR declines");
    TEST_ASSERT(err == T_E_NOSYS, "the decline errno is ENOSYS, not EINVAL");
    TEST_ASSERT(!vivarium_getsockopt_decide(6, 1, &err), "IPPROTO_TCP level declines");
    TEST_ASSERT(!vivarium_getsockopt_decide(0, 4, &err), "level 0 declines");

    // Narrowed to 32 bits: both are C ints in the Linux ABI, so high-half
    // garbage in the registers must not change the verdict (the openat
    // narrowing precedent, not clone's full-width one).
    TEST_ASSERT(vivarium_getsockopt_decide(0x100000001ull, 0xdead00000004ull, &err),
                "high-half garbage is outside the int ABI and ignored");

    // Fail closed on the NULL output.
    TEST_ASSERT(!vivarium_getsockopt_decide(1, 4, NULL), "NULL err -> false");
}

void test_vivarium_sendrecv_domain(void) {
    s32 err = -1;
    const u8 CONN = 2;   // VIV_SOCK_CONNECTED
    const u8 FRESH = 1;  // VIV_SOCK_FRESH

    const enum viv_net_proto TCP = VIV_NET_TCP;
    const enum viv_net_proto UDP = VIV_NET_UDP;

    // The served connected send() shape: NULL addr, flags 0 or MSG_NOSIGNAL.
    TEST_ASSERT(vivarium_sendto_decide(TCP, CONN, 0, 0, 0, &err) && err == 0,
                "connected send(flags=0) is the served point");
    TEST_ASSERT(vivarium_sendto_decide(TCP, CONN, 0x4000, 0, 0, &err) && err == 0,
                "MSG_NOSIGNAL is admitted (truthful no-op -- no SIGPIPE exists here)");

    // N-2a: the UDP datagram sendto -- FRESH socket, non-NULL addr, MSG_NOSIGNAL
    // -- is SERVED (this is the DNS path). The shell dials the addr on ctl.
    TEST_ASSERT(vivarium_sendto_decide(UDP, FRESH, 0x4000, 0x1000, 16, &err) && err == 0,
                "UDP sendto-with-address (the DNS datagram shape) is served");
    // TCP has no connectionless send -> ENOSYS (census-visible unbuilt).
    TEST_ASSERT(!vivarium_sendto_decide(TCP, FRESH, 0, 0x1000, 16, &err) && err == T_E_NOSYS,
                "TCP sendto-with-address declines -> ENOSYS");
    // A datagram send on an already-swapped fd has no ctl left to dial.
    TEST_ASSERT(!vivarium_sendto_decide(UDP, CONN, 0, 0x1000, 16, &err) && err == T_E_ISCONN,
                "UDP sendto-with-address on a CONNECTED fd -> EISCONN");
    // Any non-NOSIGNAL flag would lie (checked before the address shape).
    TEST_ASSERT(!vivarium_sendto_decide(UDP, FRESH, 0x40, 0x1000, 16, &err) && err == T_E_NOSYS,
                "MSG_DONTWAIT declines -> ENOSYS");
    // An unconnected send with NO addr is unbuilt -> ENOSYS, NOT a fabricated
    // ENOTCONN (R2-F1: ENOTCONN mismatched Linux and hid the gap).
    TEST_ASSERT(!vivarium_sendto_decide(UDP, FRESH, 0, 0, 0, &err) && err == T_E_NOSYS,
                "send with no addr on an unconnected socket -> ENOSYS");

    // recvfrom (unchanged): connected, NULL src-addr, flags 0.
    TEST_ASSERT(vivarium_recvfrom_decide(CONN, 0, 0, &err) && err == 0,
                "connected recv(flags=0) is the served point");
    TEST_ASSERT(!vivarium_recvfrom_decide(CONN, 2, 0, &err),
                "MSG_PEEK declines (no non-consuming 9P read)");
    TEST_ASSERT(!vivarium_recvfrom_decide(CONN, 0, 0x1000, &err),
                "a source-address out-pointer declines (recvmsg carries it, not recvfrom)");
    TEST_ASSERT(!vivarium_recvfrom_decide(FRESH, 0, 0, &err) && err == T_E_NOSYS,
                "recv on an unconnected socket -> ENOSYS");

    // N-2b: recvmsg. Served for CONNECTED, or a FRESH socket with a recorded
    // remote (a prior unconnected sendto -- the DNS path). flags must be 0.
    TEST_ASSERT(vivarium_recvmsg_decide(CONN, 0, false, &err) && err == 0,
                "recvmsg on a CONNECTED socket is served");
    TEST_ASSERT(vivarium_recvmsg_decide(FRESH, 0, true, &err) && err == 0,
                "recvmsg on a FRESH socket that was sendto'd (has_remote) is served");
    TEST_ASSERT(!vivarium_recvmsg_decide(FRESH, 0, false, &err) && err == T_E_NOSYS,
                "recvmsg on a never-sent FRESH socket -> ENOSYS (nothing to receive)");
    TEST_ASSERT(!vivarium_recvmsg_decide(CONN, 2, false, &err) && err == T_E_NOSYS,
                "recvmsg MSG_PEEK declines -> ENOSYS");

    // CONNECTING (a connect() a signal interrupted, or one still waiting on
    // another thread): the fd is still ctl, but it is no longer free to re-point,
    // and it moves no bytes until the handshake completes -- and although the row
    // carries the dialed peer, it is not a datagram source.
    const u8 CONNECTING = VIV_SOCK_CONNECTING;
    TEST_ASSERT(!vivarium_sendto_decide(UDP, CONNECTING, 0, 0x1000, 16, &err) &&
                err == T_E_ISCONN,
                "UDP sendto-with-address on a CONNECTING fd -> EISCONN, not a re-point");
    TEST_ASSERT(!vivarium_sendto_decide(TCP, CONNECTING, 0, 0, 0, &err) && err == T_E_NOSYS,
                "send on a CONNECTING socket -> ENOSYS (no data fd yet)");
    TEST_ASSERT(!vivarium_recvfrom_decide(CONNECTING, 0, 0, &err) && err == T_E_NOSYS,
                "recv on a CONNECTING socket -> ENOSYS");
    TEST_ASSERT(!vivarium_recvmsg_decide(CONNECTING, 0, true, &err) && err == T_E_NOSYS,
                "recvmsg on a CONNECTING socket with its dialed peer -> ENOSYS, "
                "never the datagram path");

    // Fail closed on the NULL output.
    TEST_ASSERT(!vivarium_sendto_decide(TCP, CONN, 0, 0, 0, NULL), "NULL err -> false");
    TEST_ASSERT(!vivarium_recvfrom_decide(CONN, 0, 0, NULL), "NULL err -> false");
    TEST_ASSERT(!vivarium_recvmsg_decide(CONN, 0, false, NULL), "NULL err -> false");
}

void test_vivarium_sockaddr(void) {
    u8  ip[4];
    u16 port = 0;

    // AF_INET 10.0.2.2:80. family little-endian, port NETWORK order (hi,lo).
    u8 sa[16] = { 2, 0, 0, 80, 10, 0, 2, 2 };
    TEST_ASSERT(vivarium_sockaddr_in_parse(sa, sizeof(sa), ip, &port), "parses");
    TEST_ASSERT(ip[0] == 10 && ip[1] == 0 && ip[2] == 2 && ip[3] == 2, "octets in order");
    TEST_ASSERT(port == 80, "port is network order (hi byte first)");

    // A port above 255 exercises both bytes -- 0x1F90 == 8080.
    sa[2] = 0x1F; sa[3] = 0x90;
    TEST_ASSERT(vivarium_sockaddr_in_parse(sa, sizeof(sa), ip, &port) && port == 8080,
                "two-byte port assembles correctly");

    // Refusals: wrong family, short buffer, port 0.
    sa[0] = 10;
    TEST_ASSERT(!vivarium_sockaddr_in_parse(sa, sizeof(sa), ip, &port), "AF_INET6 refused");
    sa[0] = 2;
    TEST_ASSERT(!vivarium_sockaddr_in_parse(sa, 7, ip, &port), "short sockaddr refused");
    sa[2] = 0; sa[3] = 0;
    TEST_ASSERT(!vivarium_sockaddr_in_parse(sa, sizeof(sa), ip, &port),
                "port 0 refused -- netd's dial parser rejects it");
    TEST_ASSERT(!vivarium_sockaddr_in_parse(NULL, 16, ip, &port), "NULL refused");
}

void test_vivarium_net_cmd(void) {
    char buf[48];
    u8   ip[4] = { 10, 0, 2, 2 };

    u32 n = vivarium_net_cmd_ipport(buf, sizeof(buf), "connect", ip, 80);
    // Compare against the literal rather than a hand-counted length -- a
    // hardcoded count is a second thing to get wrong, and it would be checking
    // my arithmetic rather than the builder.
    const char *want = "connect 10.0.2.2!80";
    u32 wl = 0; while (want[wl]) wl++;
    TEST_ASSERT(n == wl, "length matches the literal");
    for (u32 i = 0; i < wl; i++) TEST_ASSERT(buf[i] == want[i], "byte matches");

    // A 0.0.0.0 address still renders every octet.
    u8 z[4] = { 0, 0, 0, 0 };
    u32 zn = vivarium_net_cmd_ipport(buf, sizeof(buf), "connect", z, 1);
    TEST_ASSERT(zn == 17 && buf[8] == '0' && buf[9] == '.', "zero octets render as 0");

    // Overflow returns 0 rather than a truncated command -- a short write to
    // netd's ctl would be a DIFFERENT dial, which is the whole hazard.
    TEST_ASSERT(vivarium_net_cmd_ipport(buf, 8, "connect", ip, 80) == 0,
                "no room -> 0, never a truncated verb");
    TEST_ASSERT(vivarium_net_cmd_ipport(NULL, 48, "connect", ip, 80) == 0, "NULL -> 0");

    // The address header a datagram goes out under, byte for byte (NET-DESIGN
    // 3.5: what netd's own codec reads).
    u8  hdr[52], back[4] = { 0 };
    u16 port = 0;
    for (u32 i = 0; i < sizeof(hdr); i++) hdr[i] = 0xaa;
    vivarium_dgram_header_put(hdr, ip, 0x1234);
    for (u32 i = 0; i < sizeof(hdr); i++) {
        u8 b = (i == 10 || i == 11) ? 0xff : (i >= 12 && i < 16) ? ip[i - 12]
             : i == 48 ? 0x12 : i == 49 ? 0x34 : 0;
        TEST_ASSERT(hdr[i] == b, "header byte");
    }
    TEST_ASSERT(vivarium_dgram_header_get(hdr, back, &port), "its own form reads back");
    TEST_ASSERT(port == 0x1234 && back[0] == 10 && back[1] == 0 && back[2] == 2 &&
                back[3] == 2, "the sender it named");
    hdr[0] = 0x20;
    TEST_ASSERT(!vivarium_dgram_header_get(hdr, back, &port), "an IPv6 sender is refused");
}

void test_vivarium_conn_n(void) {
    u32 n = 0xffffffffu;
    TEST_ASSERT(vivarium_parse_conn_n("0", 1, &n) && n == 0, "connection 0 is valid");
    TEST_ASSERT(vivarium_parse_conn_n("7", 1, &n) && n == 7, "single digit");
    TEST_ASSERT(vivarium_parse_conn_n("123", 3, &n) && n == 123, "multi digit");
    // netd may pad the line; stop at the first terminator rather than failing.
    TEST_ASSERT(vivarium_parse_conn_n("42\n", 3, &n) && n == 42, "newline terminates");
    TEST_ASSERT(vivarium_parse_conn_n("42 ", 3, &n) && n == 42, "space terminates");
    TEST_ASSERT(vivarium_parse_conn_n("9\0abc", 5, &n) && n == 9, "NUL terminates");

    // Refusals -- each would otherwise yield connection 0 and dial a stranger.
    TEST_ASSERT(!vivarium_parse_conn_n("", 0, &n), "empty refused");
    TEST_ASSERT(!vivarium_parse_conn_n("\n", 1, &n), "terminator-only refused");
    TEST_ASSERT(!vivarium_parse_conn_n("x", 1, &n), "non-decimal refused");
    TEST_ASSERT(!vivarium_parse_conn_n("1x", 2, &n), "trailing garbage refused");
    TEST_ASSERT(!vivarium_parse_conn_n("99999999999", 11, &n), "u32 overflow refused");
    TEST_ASSERT(!vivarium_parse_conn_n(NULL, 1, &n), "NULL refused");
}

// The socktab is thread-safe since N-3 (peer threads share Proc.socktab). Its
// API is snapshot-read (get) + identity-guarded keyed writes -- a returned entry
// pointer no longer exists -- so these drive it through that surface.
void test_vivarium_socktab(void) {
    struct viv_socktab *const tab = test_scratch(sizeof *tab);
    if (!tab) return;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        tab->s[i].fd = -1; tab->s[i].state = VIV_SOCK_FREE;
        tab->s[i].proto = 0; tab->s[i].n = 0;
    }

    struct viv_sock e;
    TEST_ASSERT(!viv_socktab_get(tab, 0, &e), "fd 0 does not match a free entry");
    TEST_ASSERT(!viv_socktab_get(NULL, 3, &e), "NULL table is safe");

    TEST_ASSERT(viv_socktab_claim(tab, 0, VIV_NET_TCP, 5, VIV_SOCK_FRESH, NULL),
                "fd 0 is a claimable socket");
    TEST_ASSERT(viv_socktab_get(tab, 0, &e) && e.fd == 0 && e.n == 5, "found by fd");
    TEST_ASSERT(e.state == VIV_SOCK_FRESH, "a new socket is FRESH, not CONNECTED");
    TEST_ASSERT(!viv_socktab_get(tab, 1, NULL), "a different fd does not match");

    TEST_ASSERT(viv_socktab_claim(tab, 9, VIV_NET_UDP, 2, VIV_SOCK_FRESH, NULL),
                "second, distinct");
    TEST_ASSERT(viv_socktab_get(tab, 9, &e) && e.proto == VIV_NET_UDP,
                "the second is a distinct UDP entry");

    // Drop clears the WHOLE entry: a later claim must not inherit stale state.
    viv_socktab_drop(tab, 0);
    TEST_ASSERT(!viv_socktab_get(tab, 0, NULL), "dropped");
    TEST_ASSERT(viv_socktab_get(tab, 9, &e) && e.n == 2,
                "the sibling survives the drop");
    viv_socktab_drop(tab, 0);              // idempotent
    viv_socktab_drop(tab, 12345);          // an fd that was never a socket
    viv_socktab_drop(NULL, 9);              // NULL-safe

    TEST_ASSERT(viv_socktab_claim(tab, 0, VIV_NET_TCP, 77, VIV_SOCK_FRESH, NULL),
                "reclaim fd 0");
    TEST_ASSERT(viv_socktab_get(tab, 0, &e) && e.n == 77 && e.state == VIV_SOCK_FRESH,
                "a reused slot carries no stale (proto, N) -- the close-hook "
                "bug this table exists to prevent would show up here");

    // Exhaustion is EMFILE-shaped (false), not a wrap or an overwrite.
    u32 claimed = 2;   // fds 0 and 9 are live
    for (s32 fd = 100; claimed < VIV_SOCK_MAX; fd++) {
        if (!viv_socktab_claim(tab, fd, VIV_NET_TCP, 1, VIV_SOCK_FRESH, NULL)) break;
        claimed++;
    }
    TEST_ASSERT(claimed == VIV_SOCK_MAX, "the table fills to exactly VIV_SOCK_MAX");
    TEST_ASSERT(!viv_socktab_claim(tab, 9999, VIV_NET_TCP, 1, VIV_SOCK_FRESH, NULL),
                "a full table refuses rather than overwriting");
}

// Design D audit F2 (the constructed-states sweep): a Linux->native execve
// leaves the socktab behind and native close() never drops a row, so the
// native arm RESETS the table and a claim REPLACES any row already keyed on
// its fd (the fd table is the truth). Both halves witnessed here, each with a
// control one variable away: a sibling row survives the replace; the epoch
// stays monotonic across the reset so a keyed write from before it lands
// nowhere.
void test_vivarium_socktab_reset(void) {
    struct viv_socktab *const tab = test_scratch(sizeof *tab);
    if (!tab) return;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        tab->s[i].fd = -1; tab->s[i].state = VIV_SOCK_FREE;
        tab->s[i].proto = 0; tab->s[i].n = 0; tab->s[i].epoch = 0;
    }
    tab->next_epoch = 0;
    struct viv_sock e;

    // Replace-on-claim: fd 5 claimed twice ends up as ONE row, the second.
    TEST_ASSERT(viv_socktab_claim(tab, 5, VIV_NET_TCP, 7, VIV_SOCK_FRESH, NULL), "claim fd 5 (tcp,7)");
    TEST_ASSERT(viv_socktab_claim(tab, 6, VIV_NET_TCP, 8, VIV_SOCK_FRESH, NULL), "claim fd 6 (sibling)");
    TEST_ASSERT(viv_socktab_get(tab, 5, &e) && e.proto == VIV_NET_TCP && e.n == 7,
                "pre: fd 5 is (tcp,7)");
    u64 stale_epoch = e.epoch;
    TEST_ASSERT(viv_socktab_claim(tab, 5, VIV_NET_UDP, 9, VIV_SOCK_FRESH, NULL), "re-claim fd 5 (udp,9)");
    u32 rows = 0, rows_fd5 = 0;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        if (tab->s[i].state != VIV_SOCK_FREE) { rows++; if (tab->s[i].fd == 5) rows_fd5++; }
    }
    TEST_ASSERT(viv_socktab_get(tab, 5, &e) && e.proto == VIV_NET_UDP && e.n == 9,
                "F2: the re-claim REPLACES the stale row (fd 5 reads (udp,9))");
    TEST_EXPECT_EQ((u64)rows_fd5, 1ull, "exactly one row keyed on fd 5");
    TEST_EXPECT_EQ((u64)rows, 2ull, "CONTROL: the sibling row survives the replace");
    TEST_ASSERT(!viv_socktab_set_state(tab, 5, stale_epoch, VIV_SOCK_CONNECTED),
                "a keyed write with the replaced row's epoch lands nowhere");
    TEST_ASSERT(viv_socktab_get(tab, 5, &e) && e.state == VIV_SOCK_FRESH,
                "...and the new row is untouched");

    // Reset: every row gone, the object usable, the epoch still monotonic.
    u64 epoch_before_reset = e.epoch;
    viv_socktab_reset(tab);
    TEST_ASSERT(!viv_socktab_get(tab, 5, NULL) && !viv_socktab_get(tab, 6, NULL),
                "F2: reset drops every row");
    rows = 0;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) if (tab->s[i].state != VIV_SOCK_FREE) rows++;
    TEST_EXPECT_EQ((u64)rows, 0ull, "no slot left claimed");
    TEST_ASSERT(viv_socktab_has_room(tab), "the table is usable after the reset");
    TEST_ASSERT(viv_socktab_claim(tab, 5, VIV_NET_TCP, 1, VIV_SOCK_FRESH, NULL), "re-claim after the reset");
    TEST_ASSERT(viv_socktab_get(tab, 5, &e) && e.epoch > epoch_before_reset,
                "the epoch stays monotonic across a reset");
    TEST_ASSERT(!viv_socktab_set_state(tab, 5, epoch_before_reset, VIV_SOCK_CONNECTED),
                "a keyed write from before the reset lands nowhere");
    viv_socktab_reset(NULL);   // NULL-safe (a Proc that was never Linux)
    viv_socktab_reset(tab);   // idempotent
    TEST_ASSERT(!viv_socktab_get(tab, 5, NULL), "idempotent");
}

// The close hook's regression (V-5). The hook lives in viv_linux_dispatch,
// which needs a phenotyped Proc at EL0, so this drives the TABLE operation the
// hook performs and pins the property the hook exists to guarantee: after a
// drop, the index is reusable and carries NOTHING from its previous tenant.
//
// Without the hook, close() frees the fd INDEX while the entry survives, the
// next fd-creating syscall gets that index back, and a later connect() finds a
// stale entry -- writing a dial verb to a STRANGER'S connection. That is the
// failure this asserts is impossible once drop has run.
void test_vivarium_socktab_close_hook(void) {
    struct viv_socktab *const tab = test_scratch(sizeof *tab);
    if (!tab) return;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        tab->s[i].fd = -1; tab->s[i].state = VIV_SOCK_FREE;
        tab->s[i].proto = 0; tab->s[i].n = 0;
    }

    // fd 4 is a TCP socket on connection 11, born CONNECTED (accept's shape).
    struct viv_sock e;
    TEST_ASSERT(viv_socktab_claim(tab, 4, VIV_NET_TCP, 11, VIV_SOCK_CONNECTED, NULL),
                "claim fd 4 connected");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.state == VIV_SOCK_CONNECTED,
                "an accepted fd is born CONNECTED, not FRESH");

    // close(4) -- the hook.
    viv_socktab_drop(tab, 4);

    // The kernel hands index 4 back to an unrelated open(). A socket call on it
    // must now say "not a socket", NOT resolve to connection 11.
    TEST_ASSERT(!viv_socktab_get(tab, 4, NULL),
                "a recycled fd index resolves to NO socket -- if this finds an "
                "entry, connect() on an unrelated file would dial connection 11");

    // And when fd 4 legitimately becomes a socket again, it is a FRESH one.
    TEST_ASSERT(viv_socktab_claim(tab, 4, VIV_NET_UDP, 3, VIV_SOCK_FRESH, NULL),
                "reclaim fd 4");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.state == VIV_SOCK_FRESH,
                "the new socket is FRESH, not CONNECTED");
    TEST_ASSERT(e.proto == VIV_NET_UDP && e.n == 3,
                "the new socket carries its OWN (proto, N) -- no bleed from the "
                "previous tenant of this index");
}

// V-5b: the bind fields are part of the recycled-slot contract too. A slot that
// kept the previous socket's port would let listen() announce a port THIS
// socket never asked for -- the close-hook bug wearing a different hat.
void test_vivarium_socktab_bind_fields(void) {
    struct viv_socktab *const tab = test_scratch(sizeof *tab);
    if (!tab) return;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        tab->s[i].fd = -1; tab->s[i].state = VIV_SOCK_FREE;
        tab->s[i].proto = 0; tab->s[i].n = 0;
        tab->s[i].bound_addr = 0; tab->s[i].bound_port = 0;
    }

    TEST_ASSERT(viv_socktab_has_room(tab), "an empty table has room");
    TEST_ASSERT(!viv_socktab_has_room(NULL), "NULL has no room (and does not fault)");

    struct viv_sock e;
    TEST_ASSERT(viv_socktab_claim(tab, 7, VIV_NET_TCP, 3, VIV_SOCK_FRESH, NULL), "claim fd 7");
    TEST_ASSERT(viv_socktab_get(tab, 7, &e) && e.bound_addr == 0 && e.bound_port == 0,
                "a fresh socket carries NO bind");

    // The keyed writers (bind + listen record through these), identity-guarded on
    // the snapshotted epoch.
    TEST_ASSERT(viv_socktab_set_bound(tab, 7, e.epoch, 0x7F000001u, 7789),
                "set_bound applies to the current entry");   // 127.0.0.1!7789
    TEST_ASSERT(viv_socktab_set_state(tab, 7, e.epoch, VIV_SOCK_LISTENING),
                "set_state applies to the current entry");

    viv_socktab_drop(tab, 7);

    TEST_ASSERT(viv_socktab_claim(tab, 7, VIV_NET_TCP, 4, VIV_SOCK_FRESH, NULL), "reclaim fd 7");
    TEST_ASSERT(viv_socktab_get(tab, 7, &e) && e.bound_port == 0 && e.bound_addr == 0,
                "the recycled slot carries NO stale bind -- if it did, this "
                "socket's listen() would announce 127.0.0.1!7789");
    TEST_ASSERT(e.state == VIV_SOCK_FRESH, "and it is FRESH, not LISTENING");

    // has_room is the accept()-before-blocking check: it must go false exactly
    // when a claim would fail, or accept blocks, takes a real peer, and then
    // has to hang up on it.
    u32 claimed = 1;
    for (s32 fd = 200; claimed < VIV_SOCK_MAX; fd++) {
        if (!viv_socktab_claim(tab, fd, VIV_NET_TCP, 1, VIV_SOCK_FRESH, NULL)) break;
        claimed++;
    }
    TEST_ASSERT(claimed == VIV_SOCK_MAX, "filled to VIV_SOCK_MAX");
    TEST_ASSERT(!viv_socktab_has_room(tab), "a full table reports no room");
    TEST_ASSERT(!viv_socktab_claim(tab, 9999, VIV_NET_TCP, 1, VIV_SOCK_FRESH, NULL),
                "and a claim on it does fail -- has_room agrees with claim");
}

// connect()'s commit, run as handle_replace_hooked runs it but with no handle
// lock: the keying under test is the hook's own.
static bool socktab_commit(struct viv_socktab *tab, s32 fd, u64 epoch,
                           u32 addr, u16 port) {
    struct viv_socktab_connected c = {
        .tab = tab, .fd = fd, .expect_epoch = epoch, .ctl = NULL,
        .addr = addr, .port = port, .ok = false, .detached = NULL,
    };
    viv_socktab_connected_locked(&c);
    spoor_clunk(c.detached);
    return c.ok;
}

// N-3's concurrency-fix core invariant: a keyed write to a slot that was closed
// and RECYCLED lands nowhere. The deterministic unit form of the race a blocked
// op runs when a peer thread close()s and re-socket()s the fd underneath it --
// the [[bug-254]] / lock-across-sleep hazard the identity key closes. Before N-3
// this table was lock-free and this write would corrupt the recycled socket.
//
// THE F1 DISCRIMINATOR (holotype, 2026-08-31): the recycle here reuses the SAME
// netd connection number `n=5`, because netd mints `n` as the lowest-free slot
// index -- a close()+socket() on one fd draws the same n by default. That is
// exactly the case an n-keyed guard would silently PASS (5 == 5), corrupting the
// recycled socket. The epoch key must refuse it: a fresh claim takes a strictly
// greater monotonic epoch. A test that recycled to a DIFFERENT n would pass on
// the broken n-key too, and prove nothing.
void test_vivarium_socktab_keyed_write_identity(void) {
    struct viv_socktab *const tab = test_scratch(sizeof *tab);
    if (!tab) return;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        tab->s[i].fd = -1; tab->s[i].state = VIV_SOCK_FREE;
        tab->s[i].proto = 0; tab->s[i].n = 0; tab->s[i].epoch = 0;
        tab->s[i].bound_addr = 0; tab->s[i].bound_port = 0;
        tab->s[i].remote_addr = 0; tab->s[i].remote_port = 0;
    }
    tab->next_epoch = 0;

    struct viv_sock e;

    // fd 3 is connection n=5; a connect() on it snapshotted its epoch, then blocked.
    TEST_ASSERT(viv_socktab_claim(tab, 3, VIV_NET_TCP, 5, VIV_SOCK_FRESH, NULL),
                "claim fd 3 n=5");
    TEST_ASSERT(viv_socktab_get(tab, 3, &e), "snapshot fd 3");
    u64 stale_epoch = e.epoch;
    TEST_ASSERT(stale_epoch != 0, "a claimed socket has a nonzero epoch");

    // While it blocked, a peer close()d fd 3 and socket()ed a new one that netd
    // handed the SAME n=5 (its lowest-free default) at the SAME fd number.
    viv_socktab_drop(tab, 3);
    TEST_ASSERT(viv_socktab_claim(tab, 3, VIV_NET_TCP, 5, VIV_SOCK_FRESH, NULL),
                "reclaim fd 3 with the SAME n=5 (netd's default recycle)");
    TEST_ASSERT(viv_socktab_get(tab, 3, &e), "snapshot the recycled fd 3");
    TEST_ASSERT(e.n == 5 && e.epoch > stale_epoch,
                "the recycled socket has the SAME n but a STRICTLY GREATER epoch "
                "-- which is exactly why n cannot be the identity key (F1)");
    u64 fresh_epoch = e.epoch;

    // The stale connect's commit, keyed on the epoch IT snapshotted, must be
    // REFUSED even though n is unchanged -- the corruption an n-key would allow.
    TEST_ASSERT(!socktab_commit(tab, 3, stale_epoch, 0x0A000001u, 53),
                "a keyed write on a stale epoch is refused -- EVEN WITH THE SAME n");
    TEST_ASSERT(viv_socktab_get(tab, 3, &e) &&
                e.n == 5 && e.state == VIV_SOCK_FRESH && e.remote_port == 0,
                "the recycled socket is UNCORRUPTED -- still fresh, no stranger's peer");

    // set_state + set_bound honour the same epoch guard.
    TEST_ASSERT(!viv_socktab_set_state(tab, 3, stale_epoch, VIV_SOCK_LISTENING),
                "set_state on a stale epoch is refused");
    TEST_ASSERT(!viv_socktab_set_bound(tab, 3, stale_epoch, 0x7F000001u, 22),
                "set_bound on a stale epoch is refused");
    TEST_ASSERT(viv_socktab_get(tab, 3, &e) && e.state == VIV_SOCK_FRESH &&
                e.bound_port == 0, "the stale-epoch refusals changed nothing");

    // The matching-epoch write (the non-raced common case) DOES apply.
    TEST_ASSERT(socktab_commit(tab, 3, fresh_epoch, 0x0A000002u, 80),
                "a keyed write on the CURRENT epoch applies");
    TEST_ASSERT(viv_socktab_get(tab, 3, &e) &&
                e.state == VIV_SOCK_CONNECTED && e.remote_port == 80 &&
                e.remote_addr == 0x0A000002u,
                "the current socket is now connected to its OWN peer");
}

// V-5b: the listen() decision table. Every arm is a REFUSAL a guest can
// provoke, so each gets its own POSIX code rather than a shared EINVAL.
// connect()'s CONNECTING row: begin_connect moves FRESH -> CONNECTING with the
// dialed peer in one hold, abort_connect moves it back with the peer forgotten,
// and connect()'s success records the peer and CONNECTED from either. Each
// writer refuses a row in the wrong state and a stale epoch, one variable away
// from the write it allows.
void test_vivarium_socktab_connecting(void) {
    struct viv_socktab *const tab = test_scratch(sizeof *tab);
    if (!tab) return;
    tab->lock = SPIN_LOCK_INIT;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        tab->s[i].fd = -1; tab->s[i].state = VIV_SOCK_FREE;
        tab->s[i].proto = 0; tab->s[i].n = 0; tab->s[i].epoch = 0;
        tab->s[i].bound_addr = 0; tab->s[i].bound_port = 0;
        tab->s[i].remote_addr = 0; tab->s[i].remote_port = 0;
    }
    tab->next_epoch = 0;
    struct viv_sock e;

    TEST_ASSERT(viv_socktab_claim(tab, 4, VIV_NET_TCP, 7, VIV_SOCK_FRESH, NULL), "claim fd 4");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e), "snapshot fd 4");
    u64 ep = e.epoch;

    TEST_ASSERT(!viv_socktab_abort_connect(tab, 4, ep),
                "abort refuses a FRESH row -- there is no dial to abandon");
    TEST_ASSERT(!viv_socktab_begin_connect(tab, 4, ep + 1, 0x0A000002u, 80),
                "begin refuses a stale epoch");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.state == VIV_SOCK_FRESH &&
                e.remote_port == 0, "the refusals changed nothing");

    TEST_ASSERT(viv_socktab_begin_connect(tab, 4, ep, 0x0A000002u, 80),
                "begin moves a FRESH row");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.state == VIV_SOCK_CONNECTING &&
                e.remote_addr == 0x0A000002u && e.remote_port == 80 && e.n == 7,
                "CONNECTING, carrying the dialed peer");
    TEST_ASSERT(!viv_socktab_begin_connect(tab, 4, ep, 0x0A000003u, 81),
                "a second begin refuses: the row is no longer FRESH");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.remote_port == 80,
                "and keeps the FIRST dial's peer");

    TEST_ASSERT(!viv_socktab_abort_connect(tab, 4, ep + 1), "abort refuses a stale epoch");
    TEST_ASSERT(viv_socktab_abort_connect(tab, 4, ep), "abort moves a CONNECTING row");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.state == VIV_SOCK_FRESH &&
                e.remote_addr == 0 && e.remote_port == 0,
                "FRESH again with the peer forgotten, so a retry dials anew");

    TEST_ASSERT(viv_socktab_begin_connect(tab, 4, ep, 0x0A000002u, 80), "dial again");
    TEST_ASSERT(socktab_commit(tab, 4, ep, 0x0A000002u, 80),
                "the handshake completed");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.state == VIV_SOCK_CONNECTED &&
                e.remote_port == 80, "CONNECTED from CONNECTING");
    TEST_ASSERT(!viv_socktab_abort_connect(tab, 4, ep),
                "abort refuses a CONNECTED row -- a late failure path cannot un-connect it");
    TEST_ASSERT(viv_socktab_get(tab, 4, &e) && e.state == VIV_SOCK_CONNECTED,
                "still CONNECTED");
}

void test_vivarium_listen_decide(void) {
    s32 err = -1;

    TEST_ASSERT(vivarium_listen_decide(VIV_NET_TCP, VIV_SOCK_FRESH, 80, &err),
                "a bound fresh TCP socket may listen");
    TEST_ASSERT(err == 0, "and reports no error");

    // UDP has no listen file at all -- netd's walk rejects `listen` outside
    // /net/tcp, so this must never reach a walk.
    err = -1;
    TEST_ASSERT(!vivarium_listen_decide(VIV_NET_UDP, VIV_SOCK_FRESH, 80, &err),
                "a UDP socket may not listen");
    TEST_ASSERT(err == T_E_OPNOTSUPP, "and says EOPNOTSUPP, the POSIX code");

    // Port 0 means Linux would auto-bind an ephemeral port. netd's announce
    // parser rejects port 0, and inventing one would be a translation the
    // guest did not ask for -- so this DECLINES.
    err = -1;
    TEST_ASSERT(!vivarium_listen_decide(VIV_NET_TCP, VIV_SOCK_FRESH, 0, &err),
                "an unbound (port 0) socket may not listen");
    TEST_ASSERT(err == T_E_OPNOTSUPP, "declined, not mis-announced on port 0");

    err = -1;
    TEST_ASSERT(!vivarium_listen_decide(VIV_NET_TCP, VIV_SOCK_CONNECTED, 80, &err),
                "a connected socket may not listen");
    TEST_ASSERT(err == T_E_INVAL, "EINVAL, per POSIX");

    // Linux's inet_listen refuses any socket not SS_UNCONNECTED, a connecting
    // one included.
    err = -1;
    TEST_ASSERT(!vivarium_listen_decide(VIV_NET_TCP, VIV_SOCK_CONNECTING, 80, &err),
                "a connecting socket may not listen");
    TEST_ASSERT(err == T_E_INVAL, "EINVAL, as for a connected one");

    // A repeat listen() is a POSIX success, not an error: it may only adjust a
    // backlog netd owns. false + err 0 is the "already done" signal.
    err = -1;
    TEST_ASSERT(!vivarium_listen_decide(VIV_NET_TCP, VIV_SOCK_LISTENING, 80, &err),
                "a listening socket does not re-announce");
    TEST_ASSERT(err == 0, "but reports SUCCESS -- a repeat listen() is legal");

    TEST_ASSERT(!vivarium_listen_decide(VIV_NET_TCP, VIV_SOCK_FRESH, 80, NULL),
                "NULL out_err is refused, not dereferenced");
}

// V-5c: the ppoll timeout conversion. The rounding direction is the whole test
// -- truncating a sub-millisecond wait to 0 turns a poll into a spin, and a
// spin is the failure a poll loop would never notice and never stop paying for.
void test_vivarium_timespec_to_ms(void) {
    s64 ms = -99;
    s32 err = -1;

    TEST_ASSERT(vivarium_timespec_to_ms(0, 0, &ms, &err), "zero timespec converts");
    TEST_ASSERT(ms == 0, "and is 0 ms -- a genuine non-blocking poll");

    TEST_ASSERT(vivarium_timespec_to_ms(2, 500000000, &ms, &err), "2.5s converts");
    TEST_ASSERT(ms == 2500, "to 2500 ms");

    // ROUNDS UP. 1 nanosecond is not zero, and 0 means "do not wait".
    TEST_ASSERT(vivarium_timespec_to_ms(0, 1, &ms, &err), "1ns converts");
    TEST_ASSERT(ms == 1, "UP to 1 ms -- never down to 0, which would spin");

    TEST_ASSERT(vivarium_timespec_to_ms(0, 999999, &ms, &err), "999999ns converts");
    TEST_ASSERT(ms == 1, "up to 1 ms");
    TEST_ASSERT(vivarium_timespec_to_ms(0, 1000000, &ms, &err), "exactly 1ms converts");
    TEST_ASSERT(ms == 1, "to 1 ms exactly -- the round-up adds nothing here");

    // Past an int of milliseconds, 24.8 days, a time is still its own.
    TEST_ASSERT(vivarium_timespec_to_ms(2592000, 1, &ms, &err), "thirty days convert");
    TEST_EXPECT_EQ(ms, 2592000001ll, "whole, and rounded up");

    // Saturation, not overflow. The multiply is guarded BEFORE it happens.
    const s64 top = 0x7FFFFFFFFFFFFFFFll;
    TEST_ASSERT(vivarium_timespec_to_ms(top / 1000 - 1, 999999999, &ms, &err), "the longest");
    TEST_EXPECT_EQ(ms, (top / 1000 - 1) * 1000 + 1000, "is still counted");
    TEST_ASSERT(vivarium_timespec_to_ms(top / 1000, 0, &ms, &err), "a second more converts");
    TEST_EXPECT_EQ(ms, top, "to the largest number");
    TEST_ASSERT(vivarium_timespec_to_ms(top, 999999999, &ms, &err),
                "an absurd timeout converts rather than overflowing");
    TEST_EXPECT_EQ(ms, top, "to the largest number too");

    // Linux's own validation.
    err = -1;
    TEST_ASSERT(!vivarium_timespec_to_ms(-1, 0, &ms, &err), "negative sec refused");
    TEST_ASSERT(err == T_E_INVAL, "as EINVAL");
    err = -1;
    TEST_ASSERT(!vivarium_timespec_to_ms(0, -1, &ms, &err), "negative nsec refused");
    TEST_ASSERT(err == T_E_INVAL, "as EINVAL");
    err = -1;
    TEST_ASSERT(!vivarium_timespec_to_ms(0, 1000000000, &ms, &err),
                "nsec >= 1e9 refused -- that is a malformed timespec, not 1s");
    TEST_ASSERT(err == T_E_INVAL, "as EINVAL");

    TEST_ASSERT(!vivarium_timespec_to_ms(0, 0, NULL, &err), "NULL out_ms refused");
    TEST_ASSERT(!vivarium_timespec_to_ms(0, 0, &ms, NULL), "NULL out_err refused");
}

// V-5c: the ppoll argument domain.
void test_vivarium_ppoll_decide(void) {
    s32 err = -1;

    TEST_ASSERT(vivarium_ppoll_decide(1, 0, 0, &err), "one fd, no sigmask, is served");
    TEST_ASSERT(err == 0, "with no error");
    TEST_ASSERT(vivarium_ppoll_decide(POLL_MAX_NFDS, 0, 0, &err),
                "exactly POLL_MAX_NFDS fds is served -- the bound is inclusive");

    // A size is only looked at beside a mask, as Linux's set_user_sigmask.
    err = -1;
    TEST_ASSERT(vivarium_ppoll_decide(1, 0x40000000, 8, &err), "a sigmask is served");
    TEST_ASSERT(err == 0, "with no error");
    err = -1;
    TEST_ASSERT(!vivarium_ppoll_decide(1, 0x40000000, 4, &err), "a mask of another size is refused");
    TEST_ASSERT(err == T_E_INVAL, "as EINVAL");
    err = -1;
    TEST_ASSERT(vivarium_ppoll_decide(1, 0, 4, &err), "with no mask the size is not read");

    // nfds == 0 is Linux's timed sleep, and it is SERVED -- it was refused until
    // V-5c-2. SYS_POLL still rejects nfds == 0 (deliberately), so the decision
    // this asserts is that the domain check must LET IT THROUGH for the caller
    // to route to sys_poll_sleep_for rather than reject it here.
    err = -1;
    TEST_ASSERT(vivarium_ppoll_decide(0, 0, 0, &err), "nfds == 0 is served -- a sleep");
    TEST_ASSERT(err == 0, "with no error");

    // This one IS a bad value: the native cap is a real bound a caller must
    // respect, so it gets the POSIX code for a bad argument.
    err = -1;
    TEST_ASSERT(!vivarium_ppoll_decide(POLL_MAX_NFDS + 1, 0, 0, &err),
                "over the native cap is refused");
    TEST_ASSERT(err == T_E_INVAL, "as EINVAL -- a real out-of-range argument");

    err = -1;
    TEST_ASSERT(vivarium_ppoll_decide(0, 0x40000000, 8, &err), "a sigmask is served on the sleep shape");

    TEST_ASSERT(!vivarium_ppoll_decide(1, 0, 0, NULL), "NULL out_err is refused");
}

// V-5c-2: the pselect6 argument domain + the nfds clamp.
void test_vivarium_pselect6_decide(void) {
    s32 err = -1;
    u32 n   = 99;

    TEST_ASSERT(vivarium_pselect6_decide(8, 1024, &n, &err), "8 fds, no sigmask, served");
    TEST_ASSERT(err == 0 && n == 8, "nfds passes through untouched");

    TEST_ASSERT(vivarium_pselect6_decide(0, 1024, &n, &err), "nfds == 0 is served");
    TEST_ASSERT(n == 0, "as zero -- the caller routes it to the sleep");

    // nfds is an int, so negative is reachable and IS a bad value.
    err = -1;
    TEST_ASSERT(!vivarium_pselect6_decide((u64)(s64)-1, 1024, &n, &err),
                "negative nfds refused (sign-extended -- what musl passes)");
    // V-5d F3. The SAME -1 left merely ZERO-extended, which a different libc or
    // a hand-rolled wrapper may produce. Before the truncation this read as
    // 4294967295 -- positive, therefore CLAMPED to the table and served,
    // so select(-1, ...) worked on one toolchain and was EINVAL on another.
    TEST_ASSERT(!vivarium_pselect6_decide(0x00000000FFFFFFFFull, 1024, &n, &err),
                "negative nfds refused (zero-extended -- the same -1)");
    TEST_EXPECT_EQ(err, (s32)T_E_INVAL, "and it is EINVAL, not a clamp");
    TEST_ASSERT(err == T_E_INVAL, "as EINVAL");

    // THE CLAMP, which is Linux's `if (n > max_fds) n = max_fds` and NOT an
    // error. A bit above the fd table names an fd that cannot exist, so Linux
    // simply does not scan it -- and neither do we.
    err = -1;
    TEST_ASSERT(vivarium_pselect6_decide(100000, 1024, &n, &err),
                "an absurd nfds is CLAMPED, not refused -- Linux does not error here");
    TEST_ASSERT(n == 1024, "clamped to the fd table");
    TEST_ASSERT(err == 0, "with no error");
    TEST_ASSERT(vivarium_pselect6_decide(1024, 128, &n, &err) && n == 128,
                "a table with one block is the clamp of that table");
    TEST_ASSERT(vivarium_pselect6_decide(3000, 4096, &n, &err) && n == 3000,
                "and a larger one lets the larger count through: FD_SETSIZE is no bound");

    // The value below the clamp must survive: this
    // is the assertion that would have caught pouch's F-a, where the bound was
    // copied as 64 and the kernel later moved it.
    TEST_ASSERT(vivarium_pselect6_decide(200, 1024, &n, &err) && n == 200,
                "fd 199 is a perfectly ordinary handle -- 64 is NOT the ceiling");

    TEST_ASSERT(!vivarium_pselect6_decide(1, 1024, NULL, &err), "NULL out_nfds refused");
    TEST_ASSERT(!vivarium_pselect6_decide(1, 1024, &n, NULL),   "NULL out_err refused");
}

// V-5c-2: FDS_BYTES -- how much of an fd_set covers the low nfds bits.
void test_vivarium_fdset_bytes(void) {
    // Rounded up to whole 8-byte longs, which is what Linux's get_fd_set and
    // set_fd_set touch. Copying more could fault on a caller that sized its
    // allocation to its nfds; copying less would miss a requested bit.
    TEST_ASSERT(vivarium_fdset_bytes(0)  == 0,  "no fds needs no bytes");
    TEST_ASSERT(vivarium_fdset_bytes(1)  == 8,  "1 fd still rounds to a whole long");
    TEST_ASSERT(vivarium_fdset_bytes(64) == 8,  "64 fds is exactly one long");
    TEST_ASSERT(vivarium_fdset_bytes(65) == 16, "65 spills into a second");
    TEST_ASSERT(vivarium_fdset_bytes(256) == 32, "256 fds are 4 longs");
    TEST_ASSERT(vivarium_fdset_bytes(1024) == VIV_FD_SET_BYTES,
                "a full fd_set is 128 bytes");
    TEST_ASSERT(vivarium_fdset_bytes(100000) == 12504,
                "and past one it is what the fds need: the caller sizes its buffer by it");
}

// V-5c-2: the forward conversion, three fd_sets -> a pollfd array.
void test_vivarium_fdset_to_pollfds(void) {
    u8 rd[VIV_FD_SET_BYTES], wr[VIV_FD_SET_BYTES], ex[VIV_FD_SET_BYTES];
    struct pollfd out[POLL_FEW_NFDS];
    u32 count = 99;
    s32 err   = -1;

    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0; wr[i] = 0; ex[i] = 0; }

    // An fd in BOTH sets is ONE pollfd asking for both directions -- not two
    // entries. That is what lets the reverse map count it twice later.
    rd[0] = (u8)(1u << 3);             // fd 3 readable
    wr[0] = (u8)((1u << 3) | (1u << 5)); // fd 3 writable, fd 5 writable
    TEST_ASSERT(vivarium_fdset_to_pollfds(rd, wr, NULL, 8, out, POLL_FEW_NFDS,
                                          &count, &err),
                "a two-set scan converts");
    TEST_ASSERT(count == 2, "fd 3 (both) and fd 5 (write) are TWO pollfds, not three");
    TEST_ASSERT(out[0].fd == 3 && out[0].events == (POLLIN | POLLOUT),
                "fd 3 asks for both directions in one entry");
    TEST_ASSERT(out[1].fd == 5 && out[1].events == POLLOUT, "fd 5 asks to write");
    TEST_ASSERT(out[0].revents == 0 && out[1].revents == 0, "revents starts clear");

    // NULL sets are Linux's "I do not want this direction".
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0; wr[i] = 0; }
    rd[0] = (u8)(1u << 1);
    TEST_ASSERT(vivarium_fdset_to_pollfds(rd, NULL, NULL, 8, out, POLL_FEW_NFDS,
                                          &count, &err),
                "NULL write + NULL except is fine");
    TEST_ASSERT(count == 1 && out[0].fd == 1 && out[0].events == POLLIN,
                "only the read request survives");

    // nfds BOUNDS THE SCAN. A bit above it is simply not looked at -- this is
    // what makes the decide-stage clamp safe.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) rd[i] = 0;
    rd[1] = (u8)(1u << 0);             // fd 8
    TEST_ASSERT(vivarium_fdset_to_pollfds(rd, NULL, NULL, 8, out, POLL_FEW_NFDS,
                                          &count, &err),
                "a bit at fd 8 with nfds 8 converts");
    TEST_ASSERT(count == 0, "and contributes nothing -- the range is [0, nfds)");
    TEST_ASSERT(vivarium_fdset_to_pollfds(rd, NULL, NULL, 9, out, POLL_FEW_NFDS,
                                          &count, &err) && count == 1,
                "the same bit with nfds 9 does contribute");

    // A HIGH fd VALUE IS FINE -- the ceiling is on the COUNT. This is pouch's
    // F-a as an assertion: it would return EBADF here, and there is nothing
    // wrong with polling fd 200.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) rd[i] = 0;
    rd[25] = (u8)(1u << 0);            // fd 200
    TEST_ASSERT(vivarium_fdset_to_pollfds(rd, NULL, NULL, 256, out,
                                          POLL_FEW_NFDS, &count, &err),
                "fd 200 converts -- a high fd VALUE is not an error");
    TEST_ASSERT(count == 1 && out[0].fd == 200, "as one pollfd naming fd 200");

    // ... and the count ceiling really does bite, on LOW fds.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) rd[i] = 0xFF;
    err = -1;
    TEST_ASSERT(!vivarium_fdset_to_pollfds(rd, NULL, NULL, POLL_FEW_NFDS + 1, out,
                                           POLL_FEW_NFDS, &count, &err),
                "one contributing fd more than there is room for");
    TEST_ASSERT(err == T_E_INVAL, "as EINVAL");

    // EXCEPTFDS DECLINES. pouch maps it to POLLPRI, which native poll cannot
    // report, so its select blocks forever on a pure-exceptfds wait instead of
    // failing (F-b). Declining is the honest answer.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0; ex[i] = 0; }
    ex[0] = (u8)(1u << 2);
    err = -1;
    TEST_ASSERT(!vivarium_fdset_to_pollfds(NULL, NULL, ex, 8, out, POLL_FEW_NFDS,
                                           &count, &err),
                "a SET exceptfds bit is refused");
    TEST_ASSERT(err == T_E_NOSYS, "as ENOSYS -- there is no POLLPRI to map it to");

    // An all-zero exceptfds is not a request and must pass -- select callers
    // routinely pass a zeroed set they never check.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) ex[i] = 0;
    rd[0] = (u8)(1u << 2);
    TEST_ASSERT(vivarium_fdset_to_pollfds(rd, NULL, ex, 8, out, POLL_FEW_NFDS,
                                          &count, &err) && count == 1,
                "an all-zero exceptfds passes through");

    // A set exceptfds bit ABOVE nfds is out of range and must not decline.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) ex[i] = 0;
    ex[1] = (u8)(1u << 0);             // fd 8
    TEST_ASSERT(vivarium_fdset_to_pollfds(rd, NULL, ex, 8, out, POLL_FEW_NFDS,
                                          &count, &err),
                "an exceptfds bit outside [0, nfds) is not a request");
}

// V-5c-2: the reverse conversion -- the asymmetric mapping and the BIT count.
void test_vivarium_pollfds_to_fdset(void) {
    u8 rd[VIV_FD_SET_BYTES], wr[VIV_FD_SET_BYTES], ex[VIV_FD_SET_BYTES];
    struct pollfd pfds[4];
    u32 bits = 99;
    s32 err  = -1;

    // Pre-dirty the outputs: select OVERWRITES, so a stale bit must be cleared.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0xFF; wr[i] = 0xFF; ex[i] = 0xFF; }

    // fd 3 asked both ways and is ready both ways -> TWO bits, ONE fd. This is
    // the contract pouch's F-d gets wrong by counting fds.
    pfds[0] = (struct pollfd){ .fd = 3, .events = POLLIN | POLLOUT,
                               .revents = POLLIN | POLLOUT };
    TEST_ASSERT(vivarium_pollfds_to_fdset(pfds, 1, VIV_FD_SET_BYTES, rd, wr, ex, &bits, &err),
                "a both-ways-ready fd converts");
    TEST_ASSERT(bits == 2, "and counts TWICE -- the return is BITS, not fds");
    TEST_ASSERT((rd[0] & (1u << 3)) != 0, "set in readfds");
    TEST_ASSERT((wr[0] & (1u << 3)) != 0, "and in writefds");
    TEST_ASSERT(rd[1] == 0 && wr[1] == 0 && ex[0] == 0,
                "and every other byte was CLEARED -- select overwrites");

    // THE ASYMMETRY. POLLHUP is in Linux's POLLIN_SET and NOT in POLLOUT_SET, so
    // a hung-up fd asked about both ways comes back READABLE ONLY. pouch reports
    // it writable too (F-c), commented "(Linux semantics)".
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0; wr[i] = 0; }
    pfds[0] = (struct pollfd){ .fd = 2, .events = POLLIN | POLLOUT,
                               .revents = POLLHUP };
    TEST_ASSERT(vivarium_pollfds_to_fdset(pfds, 1, VIV_FD_SET_BYTES, rd, wr, NULL, &bits, &err),
                "a hung-up fd converts");
    TEST_ASSERT((rd[0] & (1u << 2)) != 0, "POLLHUP reports READABLE");
    TEST_ASSERT((wr[0] & (1u << 2)) == 0,
                "and NOT writable -- POLLHUP is not in POLLOUT_SET");
    TEST_ASSERT(bits == 1, "so it is one bit, not two");

    // POLLERR is in BOTH sets, so an errored fd asked both ways comes back both.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0; wr[i] = 0; }
    pfds[0] = (struct pollfd){ .fd = 4, .events = POLLIN | POLLOUT,
                               .revents = POLLERR };
    TEST_ASSERT(vivarium_pollfds_to_fdset(pfds, 1, VIV_FD_SET_BYTES, rd, wr, NULL, &bits, &err),
                "an errored fd converts");
    TEST_ASSERT((rd[0] & (1u << 4)) != 0 && (wr[0] & (1u << 4)) != 0,
                "POLLERR reports in BOTH directions");
    TEST_ASSERT(bits == 2, "as two bits");

    // ... but only in the directions the caller ASKED about. An errored fd the
    // caller listed only in readfds must not appear in writefds.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0; wr[i] = 0; }
    pfds[0] = (struct pollfd){ .fd = 4, .events = POLLIN, .revents = POLLERR };
    TEST_ASSERT(vivarium_pollfds_to_fdset(pfds, 1, VIV_FD_SET_BYTES, rd, wr, NULL, &bits, &err),
                "a read-only-requested errored fd converts");
    TEST_ASSERT((rd[0] & (1u << 4)) != 0, "reports readable");
    TEST_ASSERT((wr[0] & (1u << 4)) == 0, "and NOT writable -- it was never asked");
    TEST_ASSERT(bits == 1, "as one bit");

    // POLLNVAL FAILS THE WHOLE CALL. poll reports a bad fd per-entry; select has
    // no per-fd error channel, so POSIX makes it EBADF for everything.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0xAA; wr[i] = 0xAA; }
    pfds[0] = (struct pollfd){ .fd = 1, .events = POLLIN, .revents = POLLIN };
    pfds[1] = (struct pollfd){ .fd = 2, .events = POLLIN, .revents = POLLNVAL };
    err = -1;
    TEST_ASSERT(!vivarium_pollfds_to_fdset(pfds, 2, VIV_FD_SET_BYTES, rd, wr, NULL, &bits, &err),
                "POLLNVAL anywhere fails the call");
    TEST_ASSERT(err == T_E_BADF, "as EBADF, not as a per-fd result");
    TEST_ASSERT(rd[0] == 0xAA,
                "and the caller's sets are UNTOUCHED -- Linux does not write "
                "them back on an error");

    // Nothing ready is a legal, common answer: zero bits and clear sets.
    for (u32 i = 0; i < VIV_FD_SET_BYTES; i++) { rd[i] = 0xFF; wr[i] = 0xFF; }
    pfds[0] = (struct pollfd){ .fd = 1, .events = POLLIN, .revents = 0 };
    TEST_ASSERT(vivarium_pollfds_to_fdset(pfds, 1, VIV_FD_SET_BYTES, rd, wr, NULL, &bits, &err),
                "a timed-out poll converts");
    TEST_ASSERT(bits == 0, "with no bits");
    TEST_ASSERT(rd[0] == 0 && wr[0] == 0, "and fully cleared sets");

    TEST_ASSERT(!vivarium_pollfds_to_fdset(pfds, 1, VIV_FD_SET_BYTES, rd, wr, NULL, NULL, &err),
                "NULL out_bits refused");
    TEST_ASSERT(!vivarium_pollfds_to_fdset(NULL, 1, VIV_FD_SET_BYTES, rd, wr, NULL, &bits, &err),
                "NULL pfds with a non-zero count refused");

    // SETS LARGER THAN AN fd_set, and the bound that keeps a write inside them.
    static u8 big[256 + 8];
    for (u32 i = 0; i < sizeof(big); i++) big[i] = 0x55;
    pfds[0].fd = 1500; pfds[0].events = POLLIN; pfds[0].revents = POLLIN;
    TEST_ASSERT(vivarium_pollfds_to_fdset(pfds, 1, 256, big, NULL, NULL, &bits, &err),
                "fd 1500 converts into a 256-byte set");
    TEST_ASSERT(bits == 1 && big[1500 / 8] == (u8)(1u << (1500 % 8)), "at its own bit");
    TEST_ASSERT(big[256] == 0x55, "and the byte past the set is not written");
    for (u32 i = 0; i < sizeof(big); i++) big[i] = 0x55;
    TEST_ASSERT(vivarium_pollfds_to_fdset(pfds, 1, 128, big, NULL, NULL, &bits, &err),
                "the same fd against a 128-byte set");
    TEST_ASSERT(bits == 0 && big[128] == 0x55 && big[1500 / 8] == 0x55,
                "is counted nowhere and written nowhere");
}

// V-5b: the announce builder. The wildcard/concrete split is load-bearing --
// netd migrates an EXPLICIT 127.x listener onto its loopback stack while a `*`
// listener stays on the NIC, so these two reach different listeners.
void test_vivarium_announce_cmd(void) {
    char buf[48];

    const u8 any[4] = {0, 0, 0, 0};
    u32 n = vivarium_net_cmd_announce(buf, sizeof(buf), any, 7789);
    TEST_ASSERT(n == 15, "`announce *!7789` is 15 bytes: 8 verb + 1 space + 2 + 4 port");
    TEST_ASSERT(buf[0]=='a' && buf[9]=='*' && buf[10]=='!' && buf[11]=='7',
                "INADDR_ANY renders as the Plan 9 wildcard `announce *!7789`");

    const u8 lo[4] = {127, 0, 0, 1};
    n = vivarium_net_cmd_announce(buf, sizeof(buf), lo, 7789);
    TEST_ASSERT(n == 23, "announce 127.0.0.1!7789 is 23 bytes");
    TEST_ASSERT(buf[9]=='1' && buf[10]=='2' && buf[11]=='7' && buf[12]=='.',
                "a concrete address keeps its dotted quad -- rendering it as `*` "
                "would move the listener off netd's loopback stack");

    // Overflow is a refusal, never a truncated verb: a short write here would
    // announce a DIFFERENT port than the guest asked for.
    TEST_ASSERT(vivarium_net_cmd_announce(buf, 5, lo, 7789) == 0,
                "a buffer too small refuses");
    TEST_ASSERT(vivarium_net_cmd_announce(buf, 12, any, 7789) == 0,
                "including for the wildcard form");
    TEST_ASSERT(vivarium_net_cmd_announce(NULL, sizeof(buf), lo, 80) == 0,
                "NULL refused");
}

// V-5b: the endpoint parser -- the inverse of the ipport builder, reading
// netd's `remote` file for accept()'s peer address. A garbled endpoint must
// never become a plausible-looking address.
void test_vivarium_parse_ipport(void) {
    u8  ip[4];
    u16 port = 0;

    TEST_ASSERT(vivarium_parse_ipport("127.0.0.1!7789", 14, ip, &port), "parses");
    TEST_ASSERT(ip[0]==127 && ip[1]==0 && ip[2]==0 && ip[3]==1, "octets");
    TEST_ASSERT(port == 7789, "port");

    TEST_ASSERT(vivarium_parse_ipport("10.0.2.15!80\n", 13, ip, &port),
                "a trailing newline is line padding, not garbage");
    TEST_ASSERT(ip[0]==10 && ip[3]==15 && port == 80, "and parses correctly");

    TEST_ASSERT(vivarium_parse_ipport("0.0.0.0!0", 9, ip, &port),
                "the all-zero endpoint is well-formed");
    TEST_ASSERT(port == 0, "port 0 is legal HERE -- unlike a dial, this is a report");

    // Round-trip against the builder they must stay inverse to.
    char cmd[48];
    const u8 src[4] = {192, 168, 1, 200};
    u32 cn = vivarium_net_cmd_ipport(cmd, sizeof(cmd), "connect", src, 65535);
    TEST_ASSERT(cn > 8, "built");
    TEST_ASSERT(vivarium_parse_ipport(cmd + 8, cn - 8, ip, &port),
                "the builder's payload parses back");
    TEST_ASSERT(ip[0]==192 && ip[1]==168 && ip[2]==1 && ip[3]==200 && port==65535,
                "round-trip is exact");

    TEST_ASSERT(!vivarium_parse_ipport("127.0.0!80", 10, ip, &port), "3 octets refused");
    TEST_ASSERT(!vivarium_parse_ipport("127.0.0.1.2!80", 14, ip, &port), "5 octets refused");
    TEST_ASSERT(!vivarium_parse_ipport("256.0.0.1!80", 12, ip, &port), "a >255 octet refused");
    TEST_ASSERT(!vivarium_parse_ipport("127.0.0.1!70000", 15, ip, &port), "a >65535 port refused");
    TEST_ASSERT(!vivarium_parse_ipport("127.0.0.1", 9, ip, &port), "a missing port refused");
    TEST_ASSERT(!vivarium_parse_ipport("127.0.0.1!", 10, ip, &port), "an empty port refused");
    TEST_ASSERT(!vivarium_parse_ipport("127.0.0.1!80x", 13, ip, &port), "trailing garbage refused");
    TEST_ASSERT(!vivarium_parse_ipport("", 0, ip, &port), "empty refused");
    TEST_ASSERT(!vivarium_parse_ipport(NULL, 4, ip, &port), "NULL refused");
    TEST_ASSERT(!vivarium_parse_ipport("1234.0.0.1!80", 13, ip, &port),
                "a 4-digit octet refused before it can overflow");
}

// V-5b: the peer-address builder. accept() writes this into guest memory, so
// the byte layout is a Linux ABI, not an internal choice.
void test_vivarium_sockaddr_build(void) {
    u8 sa[16];
    for (u32 i = 0; i < 16; i++) sa[i] = 0xAA;

    const u8 ip[4] = {10, 0, 2, 15};
    TEST_ASSERT(vivarium_sockaddr_in_build(sa, sizeof(sa), ip, 7789) == 16,
                "sockaddr_in is 16 bytes");
    TEST_ASSERT(sa[0] == 2 && sa[1] == 0, "family AF_INET, little-endian");
    TEST_ASSERT(sa[2] == (7789 >> 8) && sa[3] == (7789 & 0xFF),
                "port in NETWORK order");
    TEST_ASSERT(sa[4]==10 && sa[5]==0 && sa[6]==2 && sa[7]==15, "address octets");
    for (u32 i = 8; i < 16; i++)
        TEST_ASSERT(sa[i] == 0, "sin_zero is zeroed -- no stack bytes leak to EL0");

    TEST_ASSERT(vivarium_sockaddr_in_build(sa, 15, ip, 80) == 0, "a short buffer refuses");
    TEST_ASSERT(vivarium_sockaddr_in_build(NULL, 16, ip, 80) == 0, "NULL refused");

    // The parse is its inverse for the address half.
    u8  back[4];
    u16 bport = 0;
    TEST_ASSERT(vivarium_sockaddr_in_build(sa, sizeof(sa), ip, 7789) == 16, "rebuild");
    TEST_ASSERT(vivarium_sockaddr_in_parse(sa, 16, back, &bport), "parses back");
    TEST_ASSERT(back[0]==10 && back[3]==15 && bport==7789, "round-trip is exact");
}

// V-5b: bind()'s parse accepts what connect()'s refuses. 0.0.0.0:0 is an
// ordinary bind and a malformed dial, so the two callers need different
// strictness over the same bytes.
void test_vivarium_sockaddr_parse_any(void) {
    u8  sa[16] = {0};
    u8  ip[4];
    u16 port = 0xFFFF;

    sa[0] = 2; sa[1] = 0;                       // AF_INET
    sa[2] = 0; sa[3] = 0;                       // port 0
    sa[4] = 0; sa[5] = 0; sa[6] = 0; sa[7] = 0; // 0.0.0.0

    TEST_ASSERT(vivarium_sockaddr_in_parse_any(sa, 16, ip, &port),
                "bind(0.0.0.0:0) parses -- it is INADDR_ANY, not malformed");
    TEST_ASSERT(port == 0, "and reports port 0");
    TEST_ASSERT(!vivarium_sockaddr_in_parse(sa, 16, ip, &port),
                "while the STRICT parse refuses it -- a dial to port 0 is "
                "meaningless and netd rejects it");

    sa[2] = 0x1E; sa[3] = 0x61;                 // port 7777, network order
    TEST_ASSERT(vivarium_sockaddr_in_parse_any(sa, 16, ip, &port), "a real port parses");
    TEST_ASSERT(port == 7777, "network-order port decoded");
    TEST_ASSERT(vivarium_sockaddr_in_parse(sa, 16, ip, &port), "and the strict parse agrees");

    sa[0] = 10;                                  // AF_INET6
    TEST_ASSERT(!vivarium_sockaddr_in_parse_any(sa, 16, ip, &port),
                "AF_INET6 refused by BOTH -- v6 has no /net representation");
    sa[0] = 2;
    TEST_ASSERT(!vivarium_sockaddr_in_parse_any(sa, 7, ip, &port), "a short address refused");
    TEST_ASSERT(!vivarium_sockaddr_in_parse_any(NULL, 16, ip, &port), "NULL refused");
}

// V-5d SA-1. The socktab keys on the fd NUMBER, so an entry must be dropped
// whenever that number is freed -- and exactly one place does it: the close
// hook in viv_linux_dispatch, which fires on VIV_LINUX_CLOSE alone.
//
// That is SUFFICIENT only while close is the ONLY fd-freeing row, and nothing
// in the code says so. This test says it. Each number below frees an fd on
// Linux and each is a near-trivial renumber (dup3 -> SYS_DUP is nearly one), so
// adding one as an ordinary T1 row is an easy and invisible mistake -- and it
// would reintroduce precisely the bug the hook exists to prevent: a freed fd
// number whose (proto, N) entry survives to be handed to the next fd-creating
// call, so a later connect() writes a dial verb to a stranger's connection.
//
// If this test fails, the fix is NOT to delete the line. It is to extend the
// close hook to the newly-served number, in the same commit.
void test_vivarium_fd_freeing_rows_stay_unserved(void) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    // STILL UNSERVED, and each still owes the socktab a drop of the entry keyed
    // on the number it frees before it can be promoted. `dup` (23) LEFT this set:
    // plain dup(oldfd) ALLOCATES the lowest free fd and frees NONE (only dup2/
    // dup3 free their target), so it is fd-CREATING like pipe2, NOT fd-freeing --
    // it owes no drop and is now served as TIER2 (asserted below). close_range
    // (436) genuinely frees a RANGE and stays unserved until it pays the drop.
    static const struct { u64 nr; const char *what; } frees_an_fd[] = {
        { VIV_LINUX_CLOSE_RANGE, "close_range" },
    };

    for (u32 i = 0; i < (u32)(sizeof(frees_an_fd) / sizeof(frees_an_fd[0])); i++) {
        out.nr = 0xDEADu;
        enum viv_verdict v = vivarium_translate(frees_an_fd[i].nr, args, &out);
        TEST_ASSERT(v != VIV_TRANSLATED && v != VIV_TIER2,
                    "an unserved fd-freeing call stays unserved -- pay the "
                    "socktab drop in the same commit that promotes it");
        TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu,
                       "a declined verdict leaves out untouched");
        (void)frees_an_fd[i].what;
    }

    // dup (23) is SERVED as TIER2 -- fd-CREATING (lowest free fd, frees none), so
    // unlike dup3 it owes no socktab drop; its shell ALIASES a socket SOURCE (the
    // new number gets its own copy of the row -- the socktab-across-images vote),
    // so no unregistered socket fd is ever minted. git's transport-helper dup()s
    // the helper pipe, so the external-helper transports (git-remote-https) need it.
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_DUP, args, &out),
                   (int)VIV_TIER2, "dup is served as TIER2 -- fd-creating, no drop owed");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu,
                   "a TIER2 verdict leaves out untouched (no renumber): SYS_DUP's "
                   "second arg is a RIGHTS MASK the shell supplies, not a guest fd");

    // THE TWO THAT ARE SERVED, and their CLASSIFICATION is the assertion --
    // because it is the classification that decides WHERE each pays the drop,
    // and the two answers are different (#157):
    //
    //   close is T1, so it never runs a shell of its own, and its drop
    //   therefore lives in the ENTRY HOOK in viv_linux_dispatch. That is sound
    //   only because a close whose fd carries an entry always proceeds.
    //
    //   dup3 is TIER2, so it HAS a shell, and its drop lives there -- it must,
    //   because dup3 can be refused (bad flags, old == new, bad old) while its
    //   target is a live socket, and an entry-time drop would destroy the
    //   guest's socket state on a call that failed.
    //
    // Asserting the tiers here is what makes a future re-classification a
    // deliberate act: turning dup3 into a T1 renumber would strand its drop
    // (and would be wrong anyway -- see the arity note below).
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_CLOSE, args, &out),
                   (int)VIV_TRANSLATED, "close is served (T1) -- the hook's subject");
    TEST_EXPECT_EQ((u64)out.nr, (u64)SYS_CLOSE, "and renumbers to the native close");

    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_DUP3, args, &out),
                   (int)VIV_TIER2, "dup3 is served as TIER2 -- it pays in its shell");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu,
                   "and a TIER2 verdict still leaves out untouched (no renumber). "
                   "It could not be one: SYS_DUP's second argument is a RIGHTS "
                   "MASK where dup3's is a TARGET FD, so a renumber would read "
                   "an fd number as a set of capability bits");
}

// -----------------------------------------------------------------------------
// The startup batch (#150). The set busybox issues between _start and its first
// useful instruction -- MEASURED off a running guest, not guessed.
// -----------------------------------------------------------------------------

// Local, because this file has deliberately never pulled in a string.h.
static bool viv_str_eq(const char *a, const char *b) {
    u32 i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) return false;
        i++;
    }
    return a[i] == b[i];
}

// Each row asserted BY NAME and BY TIER, for the reason the sibling
// rejects_are_deliberate test states: promoting or demoting one later should
// fail a test rather than pass silently. The tier split is the interesting part
// -- getuid and getgid have exact native twins and matching arity and are still
// T2, so "it renumbers cleanly" is visibly not the criterion.
void test_vivarium_startup_batch_rows(void) {
    u64 args[VIV_NARGS];
    struct viv_call out;
    viv_fill_args(args);

    // getpid is the ONLY renumber in the batch: no arguments, a pid return that
    // can never land in the errno band, and no error path.
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETPID, args, &out),
                   (int)VIV_TRANSLATED, "getpid is T1 (0 args, pid return)");
    TEST_EXPECT_EQ((u64)out.nr, (u64)SYS_GETPID, "getpid renumbers to SYS_GETPID");

    // getuid/getgid: same shape as getpid, still T2. The sentinel mapping
    // (PRINCIPAL_SYSTEM -> 0) has to happen somewhere and a renumber has no
    // place to put it -- this pair is the standing counterexample to "matching
    // arity means it is a T1 row".
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETUID, args, &out),
                   (int)VIV_TIER2, "getuid is T2 despite an exact native twin");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETGID, args, &out),
                   (int)VIV_TIER2, "getgid is T2 for the same reason");

    // writev is the arity rule's sharpest case: three registers that line up
    // with SYS_WRITE's three and mean something completely different. A T1
    // verdict here would mean the kernel writes the guest's iovec ARRAY -- its
    // own pointers -- to the fd.
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_WRITEV, args, &out),
                   (int)VIV_TIER2,
                   "writev is T2, never T1 -- arg1 is an array, arg2 a count");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // readv (N-5): writev's read twin, T2 for the identical arity reason. It
    // landed because git protocol v2's stateless-connect path reads the helper
    // response through readv -- with no row it FORWARDed to ENOSYS and the v2
    // clone aborted silently after reading the capability advertisement. A
    // FORWARD verdict here re-breaks git v2; this is the disposition half of the
    // regression (the git-net gate on v2 is the end-to-end half).
    out.nr = 0xDEADu;
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_READV, args, &out),
                   (int)VIV_TIER2,
                   "readv is T2 (served) -- a FORWARD here re-breaks git protocol v2");
    TEST_EXPECT_EQ((u64)out.nr, (u64)0xDEADu, "a T2 verdict leaves out untouched");

    // getcwd: arguments align exactly with SYS_GETCWD and it is still T2, for
    // two independent reasons (the return is off by one, the error is ERANGE
    // not a flat -1). Either alone disqualifies the renumber.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETCWD, args, &out),
                   (int)VIV_TIER2, "getcwd is T2 (+1 on the length, and ERANGE)");

    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_GETPPID, args, &out),
                   (int)VIV_TIER2, "getppid is T2 -- there is no native twin");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_UMASK, args, &out),
                   (int)VIV_TIER2,
                   "umask is T2 -- it keeps mask & 0777, which the native call would refuse");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_UNAME, args, &out),
                   (int)VIV_TIER2, "uname is T2 (a fabrication, not a translation)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_SET_TID_ADDRESS, args, &out),
                   (int)VIV_TIER2, "set_tid_address is T2 (an errno translation)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_SETUID, args, &out),
                   (int)VIV_TIER2, "setuid is T2 (EPERM, except the no-op)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_SETGID, args, &out),
                   (int)VIV_TIER2, "setgid is T2 (EPERM, except the no-op)");

    // fcntl was ENOSYS through #150 because Thylacine had no close-on-exec at
    // all, so the cmds a libc actually reaches for could ONLY have been served
    // by silently succeeding. #151 built the feature first and then served the
    // row -- which is the order this assert exists to record. It is Tier-2 and
    // NOT a renumber onto SYS_DUP: that call's second argument is a rights mask
    // where F_DUPFD's is a minimum fd (the arity rule).
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_FCNTL, args, &out),
                   (int)VIV_TIER2,
                   "fcntl is T2 (close-on-exec exists; the rest of the cmds decline)");

    // The two that stay declined ON PURPOSE, re-asserted here because the
    // census lists them alongside the batch and a future reader will wonder why
    // they were skipped.
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_BRK, args, &out),
                   (int)VIV_ENOSYS, "brk stays ENOSYS -- musl falls to mmap");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_MPROTECT, args, &out),
                   (int)VIV_TIER2, "mprotect is TIER2 since B-1a (the ceiling keeps I-12)");
    TEST_EXPECT_EQ((int)vivarium_translate(VIV_LINUX_MADVISE, args, &out),
                   (int)VIV_TIER2, "madvise is TIER2 since B-1b (the decommit row)");
}

// B-1a: the mprotect domain is the prot word alone.
void test_vivarium_mprotect_domain(void) {
    const u64 a = 0x10000ull, l = 0x1000ull;
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)VIV_PROT_NONE),
                   (int)VIV_TRANSLATED, "PROT_NONE translates (a guard, or a release)");
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)VIV_PROT_READ),
                   (int)VIV_TRANSLATED, "PROT_READ translates");
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)(VIV_PROT_READ | VIV_PROT_WRITE)),
                   (int)VIV_TRANSLATED, "PROT_READ|PROT_WRITE translates");
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)VIV_PROT_WRITE),
                   (int)VIV_TRANSLATED, "PROT_WRITE alone translates (the shell maps it RW)");
    // X is INSIDE the domain: the target answers EACCES ("X is never a target"),
    // and the guest must see that errno, not ENOSYS.
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)(VIV_PROT_READ | VIV_PROT_EXEC)),
                   (int)VIV_TRANSLATED, "PROT_EXEC is in the domain -- refused downstream with EACCES");
    // Bits we cannot honour decline.
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)(VIV_PROT_READ | VIV_PROT_BTI)),
                   (int)VIV_FORWARD, "PROT_BTI declines");
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)(VIV_PROT_READ | VIV_PROT_MTE)),
                   (int)VIV_FORWARD, "PROT_MTE declines");
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (u64)(VIV_PROT_READ | VIV_PROT_GROWSDOWN)),
                   (int)VIV_FORWARD, "PROT_GROWSDOWN declines");
    // addr and len are not the domain's business (the shell answers them).
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a + 1, 0, (u64)VIV_PROT_READ),
                   (int)VIV_TRANSLATED, "addr/len are semantic, not domain");
    // The word narrows to 32 bits like every Linux int argument.
    TEST_EXPECT_EQ((int)vivarium_mprotect_decide(a, l, (1ull << 32) | (u64)VIV_PROT_READ),
                   (int)VIV_TRANSLATED, "high bits of a 64-bit register are not the int");
}

// B-1b: the madvise domain is the advice word alone, sorted into a release,
// a hint, or a decline.
void test_vivarium_madvise_domain(void) {
    enum viv_madvise_kind k;
    k = (enum viv_madvise_kind)77;
    TEST_EXPECT_EQ((int)vivarium_madvise_decide((u64)VIV_MADV_DONTNEED, &k),
                   (int)VIV_TRANSLATED, "MADV_DONTNEED translates");
    TEST_EXPECT_EQ((int)k, (int)VIV_MADVISE_DONTNEED,
                   "MADV_DONTNEED is its own kind: it also admits a shared range (votes 117 + 119)");
    k = (enum viv_madvise_kind)77;
    TEST_EXPECT_EQ((int)vivarium_madvise_decide((u64)VIV_MADV_FREE, &k),
                   (int)VIV_TRANSLATED, "MADV_FREE translates");
    TEST_EXPECT_EQ((int)k, (int)VIV_MADVISE_RELEASE, "MADV_FREE is a release");
    TEST_EXPECT_EQ((int)vivarium_madvise_decide((u64)VIV_MADV_POPULATE_WRITE, &k),
                   (int)VIV_TRANSLATED, "MADV_POPULATE_WRITE translates");
    TEST_EXPECT_EQ((int)k, (int)VIV_MADVISE_POPULATE, "MADV_POPULATE_WRITE is a commit");
    // The pure hints: 0 over a mapped range, ENOMEM over a hole, nothing changed.
    const u32 hints[] = { VIV_MADV_NORMAL, VIV_MADV_RANDOM, VIV_MADV_SEQUENTIAL,
                          VIV_MADV_WILLNEED, VIV_MADV_HUGEPAGE, VIV_MADV_NOHUGEPAGE,
                          VIV_MADV_DONTDUMP, VIV_MADV_DODUMP, VIV_MADV_COLD,
                          VIV_MADV_PAGEOUT, VIV_MADV_POPULATE_READ };
    for (u32 i = 0; i < sizeof(hints) / sizeof(hints[0]); i++) {
        k = (enum viv_madvise_kind)77;
        TEST_EXPECT_EQ((int)vivarium_madvise_decide((u64)hints[i], &k),
                       (int)VIV_TRANSLATED, "a pure hint translates");
        TEST_EXPECT_EQ((int)k, (int)VIV_MADVISE_HINT, "a pure hint is a hint");
    }
    // The fork-semantic pairs, KSM, REMOVE, the poison testers and an unknown
    // value decline (a phenotype fork exists: a silent 0 would lie to it).
    const u32 declined[] = { VIV_MADV_DONTFORK, VIV_MADV_DOFORK, VIV_MADV_WIPEONFORK,
                             VIV_MADV_KEEPONFORK, VIV_MADV_MERGEABLE,
                             VIV_MADV_UNMERGEABLE, VIV_MADV_REMOVE, 100u, 101u, 99u };
    for (u32 i = 0; i < sizeof(declined) / sizeof(declined[0]); i++) {
        k = (enum viv_madvise_kind)77;
        TEST_EXPECT_EQ((int)vivarium_madvise_decide((u64)declined[i], &k),
                       (int)VIV_FORWARD, "an unmodelled advice declines");
        TEST_EXPECT_EQ((int)k, 77, "a decline leaves kind_out untouched");
    }
    // The word narrows to 32 bits like every Linux int argument.
    k = (enum viv_madvise_kind)77;
    TEST_EXPECT_EQ((int)vivarium_madvise_decide((1ull << 32) | (u64)VIV_MADV_DONTNEED, &k),
                   (int)VIV_TRANSLATED, "high bits of a 64-bit register are not the int");
    TEST_EXPECT_EQ((int)vivarium_madvise_decide((u64)VIV_MADV_DONTNEED, NULL),
                   (int)VIV_FORWARD, "no out-parameter: fail closed");
}

// VIVARIUM 6.29: the sleep rows' pure half -- the clock verdicts, the request,
// and the deadline verdict, which decides the race a running kernel cannot be
// made to hit on demand (a note landing after the deadline, before the sleeper
// runs).
void test_vivarium_nanosleep_domain(void) {
    u64  clk = 77;
    bool abs = true;

    // The clocks, against clock_gettime's map: every id that map refuses is
    // EINVAL, every id it serves sleeps or is EOPNOTSUPP. Ids past the low byte
    // and negative ones (the per-process and fd clocks) included.
    static const u64 ids[] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 15, 16, 255, 0x7fffffffull,
        (u64)-1ll, (u64)-2ll, (u64)-6ll, (u64)-14ll,
    };
    for (u32 i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        u64 g;
        bool known = vivarium_clock_gettime_map(ids[i], &g);
        s32 err = vivarium_clock_nanosleep_decide(ids[i], 0, &clk, &abs);
        TEST_ASSERT((err == T_E_INVAL) == !known,
                    "EINVAL exactly for the clocks clock_gettime does not know");
        TEST_ASSERT(err == 0 || err == T_E_INVAL || err == T_E_OPNOTSUPP,
                    "no other answer");
    }
    TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide(0, 0, &clk, &abs), 0LL,
                   "CLOCK_REALTIME sleeps");
    TEST_EXPECT_EQ(clk, (u64)T_CLOCK_REALTIME, "on the wall clock");
    TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide(1, 0, &clk, &abs), 0LL,
                   "CLOCK_MONOTONIC sleeps");
    TEST_EXPECT_EQ(clk, (u64)T_CLOCK_MONOTONIC, "on the monotonic clock");
    TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide(7, 0, &clk, &abs), 0LL,
                   "CLOCK_BOOTTIME sleeps");
    TEST_EXPECT_EQ(clk, (u64)T_CLOCK_MONOTONIC, "BOOTTIME is MONOTONIC: no suspend");
    for (u64 c = 4; c <= 6; c++)
        TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide(c, 0, &clk, &abs),
                       (s64)T_E_OPNOTSUPP,
                       "MONOTONIC_RAW and both COARSE clocks: read, never slept on");
    TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide(2, 0, &clk, &abs), (s64)T_E_INVAL,
                   "the process CPU clock is no clock here (as clock_gettime says)");
    TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide(3, 0, &clk, &abs), (s64)T_E_INVAL,
                   "nor the thread CPU clock (EINVAL on Linux too)");

    // clockid_t is an int: the high word is ignored, by both maps.
    u64 g = 77;
    TEST_ASSERT(vivarium_clock_gettime_map((1ull << 32) | 1u, &g) && g == T_CLOCK_MONOTONIC,
                "clock_gettime reads the clock id's low 32 bits");
    TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide((1ull << 32) | 0u, 0, &clk, &abs),
                   0LL, "so does clock_nanosleep");
    TEST_EXPECT_EQ(clk, (u64)T_CLOCK_REALTIME, "the low word names the clock");

    // Only TIMER_ABSTIME (1) counts, and flags is an int too.
    static const struct { u64 flags; bool abs; } fl[] = {
        { 0, false }, { 1, true }, { 2, false }, { 3, true },
        { 1ull << 32, false }, { (1ull << 32) | 1u, true }, { 0xfffffffeull, false },
    };
    for (u32 i = 0; i < sizeof(fl) / sizeof(fl[0]); i++) {
        abs = !fl[i].abs;
        TEST_EXPECT_EQ((s64)vivarium_clock_nanosleep_decide(1, fl[i].flags, &clk, &abs),
                       0LL, "no flag is refused");
        TEST_ASSERT(abs == fl[i].abs, "TIMER_ABSTIME is the one bit read");
    }

    // The request: Linux's timespec64_valid, then a length that saturates.
    u64 ns = 77;
    TEST_ASSERT(vivarium_sleep_req_ns(0, 0, &ns) && ns == 0, "a zero request is valid");
    TEST_ASSERT(vivarium_sleep_req_ns(1, 500000000, &ns) && ns == 1500000000ull, "1.5 s");
    TEST_ASSERT(vivarium_sleep_req_ns(0, 999999999, &ns) && ns == 999999999ull,
                "the largest tv_nsec");
    TEST_ASSERT(!vivarium_sleep_req_ns(0, 1000000000, &ns), "tv_nsec 1e9 is EINVAL");
    TEST_ASSERT(!vivarium_sleep_req_ns(0, -1, &ns), "a negative tv_nsec is EINVAL");
    TEST_ASSERT(!vivarium_sleep_req_ns(-1, 0, &ns), "a negative tv_sec is EINVAL");
    TEST_ASSERT(vivarium_sleep_req_ns(18446744073ll, 709551614, &ns) && ns == ~0ull - 1u,
                "the last length below U64_MAX is exact");
    TEST_ASSERT(vivarium_sleep_req_ns(18446744073ll, 709551616, &ns) && ns == ~0ull,
                "one past U64_MAX saturates rather than wraps short");
    TEST_ASSERT(vivarium_sleep_req_ns(0x7fffffffffffffffll, 999999999, &ns) && ns == ~0ull,
                "the largest request saturates");

    // The deadline verdict, on one clock: deadline 100.
    u64 rem = 77;
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_NOTEINTR, 100, 40, &rem), -(s64)T_E_INTR,
                   "a note before the deadline is EINTR");
    TEST_EXPECT_EQ(rem, 60ull, "with what was left");
    rem = 77;
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_NOTEINTR, 100, 100, &rem), 0LL,
                   "a note at the deadline: the expiry wins");
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_NOTEINTR, 100, 150, &rem), 0LL,
                   "a note after the deadline: the expiry wins");
    TEST_EXPECT_EQ(rem, 77ull, "and no time left is written");
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_NOTEINTR, 100, 40, NULL), -(s64)T_E_INTR,
                   "an absolute sleep has no rem to write");
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_TIMEDOUT, 100, 99, &rem), 1LL,
                   "a timeout short of the deadline sleeps the rest");
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_TIMEDOUT, 100, 100, &rem), 0LL,
                   "the deadline");
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_AWOKEN, 100, 40, &rem), 1LL,
                   "a step wakes the sleeper to measure again");
    rem = 77;
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_INTR, 100, 40, &rem), -(s64)T_E_INTR,
                   "a death before the deadline is EINTR, never a short 0");
    TEST_EXPECT_EQ(rem, 60ull, "with what was left, for a thread a revoked latch spares");
    TEST_EXPECT_EQ(vivarium_sleep_verdict(TSLEEP_INTR, 100, 100, &rem), 0LL,
                   "a death at the deadline: the expiry wins");
}

void test_vivarium_writev_domain(void) {
    // The SSIZE_MAX rule. Linux checks it BEFORE writing anything, because a
    // total above SSIZE_MAX cannot be returned without colliding with the
    // negative-errno band.
    const u64 ssize_max = 0x7FFFFFFFFFFFFFFFull;
    u64 total = 0;
    TEST_EXPECT_EQ((int)vivarium_writev_accumulate(&total, 100), 1, "a small add succeeds");
    TEST_EXPECT_EQ(total, (u64)100, "the running total advances");
    TEST_EXPECT_EQ((int)vivarium_writev_accumulate(&total, 0), 1, "a zero-length entry is fine");
    TEST_EXPECT_EQ(total, (u64)100, "a zero-length entry does not move the total");

    total = ssize_max - 10;
    TEST_EXPECT_EQ((int)vivarium_writev_accumulate(&total, 10), 1, "landing exactly on SSIZE_MAX succeeds");
    TEST_EXPECT_EQ(total, ssize_max, "the total reaches SSIZE_MAX exactly");
    TEST_EXPECT_EQ((int)vivarium_writev_accumulate(&total, 1), 0, "one byte past SSIZE_MAX fails");
    TEST_EXPECT_EQ(total, ssize_max, "a failed add leaves the total unchanged");

    // The wrap the ROOM test exists to prevent: a naive `total + add > max`
    // would overflow to a small number and pass.
    total = 1;
    TEST_EXPECT_EQ((int)vivarium_writev_accumulate(&total, 0xFFFFFFFFFFFFFFFFull), 0,
                   "an add that would wrap u64 fails rather than aliasing small");
    TEST_EXPECT_EQ(total, (u64)1, "the wrapping add left the total alone");

    TEST_EXPECT_EQ((int)vivarium_writev_accumulate(NULL, 1), 0, "a NULL total fails closed");
}

void test_vivarium_uname_fill(void) {
    struct viv_linux_utsname uts;

    // Pre-poison EVERY byte. The zero-fill is an I-13 obligation, not tidiness:
    // the shell copies all 390 bytes to EL0, so any byte the fill does not
    // overwrite would leak whatever the kernel stack held. Filling with 0xAA
    // first is what makes the "and the rest is zero" assertion mean anything --
    // over a zeroed stack it would pass whether or not the fill zeroed at all.
    u8 *raw = (u8 *)&uts;
    for (u32 i = 0; i < (u32)sizeof(uts); i++) raw[i] = 0xAA;

    vivarium_uname_fill(&uts);

    TEST_EXPECT_EQ((int)viv_str_eq(uts.sysname, "Linux"), 1,
                   "sysname is Linux -- the ABI the guest sees IS Linux's");
    TEST_EXPECT_EQ((int)viv_str_eq(uts.machine, "aarch64"), 1, "machine is aarch64");
    TEST_EXPECT_EQ((int)viv_str_eq(uts.nodename, "thylacine"), 1, "nodename is thylacine");
    TEST_EXPECT_EQ((int)viv_str_eq(uts.domainname, "(none)"), 1, "domainname is Linux's default");

    // The field the decision is about. 4.4 is picked as the newest kernel that
    // promises nothing this table lacks -- below statx (4.11), io_uring (5.1),
    // clone3 (5.3), openat2 (5.6), close_range (5.9) -- and above glibc's 3.2
    // floor, under which a glibc binary aborts before main().
    TEST_EXPECT_EQ((int)viv_str_eq(uts.release, "4.4.0"), 1,
                   "release is 4.4.0 -- low enough to promise nothing we lack");

    // And the field that carries the truth, because nothing parses it.
    TEST_EXPECT_EQ((int)viv_str_eq(uts.version, "#1 Thylacine VIVARIUM"), 1,
                   "version names Thylacine -- observable, never load-bearing");

    // Every byte past each terminator must be 0, not poison. Walk the whole
    // struct field by field rather than spot-checking: the leak this guards
    // against is exactly a byte nobody thought to look at.
    const char *fields[6];
    fields[0] = uts.sysname;  fields[1] = uts.nodename;   fields[2] = uts.release;
    fields[3] = uts.version;  fields[4] = uts.machine;    fields[5] = uts.domainname;
    for (u32 f = 0; f < 6; f++) {
        u32 len = 0;
        while (fields[f][len] != '\0') len++;
        TEST_ASSERT(len < (u32)VIV_UTS_FIELD_LEN, "each field terminates inside its bound");
        for (u32 i = len; i < (u32)VIV_UTS_FIELD_LEN; i++)
            TEST_ASSERT(fields[f][i] == '\0', "every byte past the terminator is zero (I-13)");
    }

    // A NULL must not fault. The shell never passes one, which is exactly why
    // the guard needs a test rather than a reader's trust.
    vivarium_uname_fill(NULL);
}

void test_vivarium_identity_map(void) {
    // The sentinel. Passed through raw, PRINCIPAL_SYSTEM reads to a Linux guest
    // as (uid_t)-2 -- historically "nobody", the number meaning LEAST
    // privileged -- so the raw pass-through inverts the fact being asked about.
    TEST_EXPECT_EQ((u64)vivarium_map_uid(PRINCIPAL_SYSTEM), (u64)0,
                   "PRINCIPAL_SYSTEM maps to uid 0 -- the identity it corresponds to");
    TEST_EXPECT_EQ((u64)vivarium_map_gid(GID_SYSTEM), (u64)0, "GID_SYSTEM maps to gid 0");

    // Everything else passes through, and CANNOT collide, because
    // PRINCIPAL_INVALID and GID_INVALID are both 0 -- no real principal or group
    // is ever 0 to begin with. Asserting that sentinel here is what makes the
    // mapping injective by construction rather than by luck.
    TEST_EXPECT_EQ((u64)PRINCIPAL_INVALID, (u64)0,
                   "0 is the INVALID principal, so the mapping cannot collide");
    TEST_EXPECT_EQ((u64)GID_INVALID, (u64)0, "0 is the INVALID gid, likewise");
    TEST_EXPECT_EQ((u64)vivarium_map_uid(1000), (u64)1000, "an ordinary principal passes through");
    TEST_EXPECT_EQ((u64)vivarium_map_uid(1), (u64)1, "principal 1 passes through");
    TEST_EXPECT_EQ((u64)vivarium_map_gid(50), (u64)50, "an ordinary gid passes through");

    // PRINCIPAL_NONE is a DIFFERENT sentinel (unauthenticated "nobody") and must
    // NOT be folded into 0 -- it genuinely is the unprivileged identity, so
    // (uid_t)-1 is the honest thing for a guest to see.
    TEST_EXPECT_EQ((u64)vivarium_map_uid(PRINCIPAL_NONE), (u64)PRINCIPAL_NONE,
                   "PRINCIPAL_NONE is not remapped -- it really is nobody");

    // setuid(getuid()) is the call the no-op exists for: every "drop to my own
    // uid" path issues it and it asks for nothing. Comparing in the GUEST's
    // number space is what makes it work for a PRINCIPAL_SYSTEM Proc -- the case
    // that needs it most, and the one a raw comparison would refuse.
    u32 mapped = vivarium_map_uid(PRINCIPAL_SYSTEM);
    TEST_EXPECT_EQ((int)vivarium_setid_is_noop(0, mapped), 1,
                   "setuid(0) from a SYSTEM Proc is the no-op it looks like");
    TEST_EXPECT_EQ((int)vivarium_setid_is_noop(PRINCIPAL_SYSTEM, mapped), 0,
                   "the RAW sentinel is not the no-op -- the guest never saw it");
    TEST_EXPECT_EQ((int)vivarium_setid_is_noop(1000, mapped), 0,
                   "an actual identity change is refused");
    TEST_EXPECT_EQ((int)vivarium_setid_is_noop(1000, 1000), 1,
                   "an ordinary Proc's setuid to itself is the no-op too");
}

// #151. The fcntl classifier. The served set is MEASURED (busybox issues exactly
// F_SETFD(FD_CLOEXEC) and F_DUPFD_CLOEXEC(10) at startup), so both of those get
// their own case here spelled with the values the guest actually sends.
void test_vivarium_fcntl_domain(void) {
    enum viv_fcntl_op op;
    bool cx;
    u64  minfd;

    // The two MEASURED calls, by their raw values. Writing 0x2 / 0x406 rather
    // than the names is deliberate: these are the numbers observed on the wire,
    // and a mistyped constant would otherwise agree with itself.
    op = VIV_FCNTL_UNSERVED; cx = false; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(0x2, 1, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_SETFD(FD_CLOEXEC) is served");
    TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_SETFD, "0x2 classifies as SETFD");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)1, "FD_CLOEXEC asks for the flag ON");

    op = VIV_FCNTL_UNSERVED; cx = false; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(0x406, 10, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_DUPFD_CLOEXEC(10) is served");
    TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_DUPFD, "0x406 classifies as DUPFD");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)1, "the _CLOEXEC form sets the flag");
    TEST_EXPECT_EQ(minfd, (u64)10, "and carries the MINIMUM fd, not a rights mask");

    // F_DUPFD is the same op with the flag off. Serving one of the pair and not
    // the other would be an arbitrary edge for a guest to find at runtime.
    op = VIV_FCNTL_UNSERVED; cx = true; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_DUPFD, 3, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_DUPFD is served");
    TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_DUPFD, "classifies as DUPFD");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)0, "the plain form leaves the flag off");
    TEST_EXPECT_EQ(minfd, (u64)3, "and carries its minimum");

    // The minimum is an int to Linux: only its low 32 bits are significant.
    minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_DUPFD, (1ull << 32) | 10u, &op, &cx,
                                              &minfd),
                   (int)VIV_TRANSLATED, "F_DUPFD with a stale upper half is served");
    TEST_EXPECT_EQ(minfd, (u64)10, "the minimum is the low 32 bits");
    minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_DUPFD_CLOEXEC, ~0ull, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_DUPFD_CLOEXEC(-1) is served (the shell refuses it)");
    TEST_EXPECT_EQ(minfd, (u64)0xFFFFFFFFu, "a sign-extended -1 narrows to 0xFFFFFFFF");

    op = VIV_FCNTL_UNSERVED; cx = true; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_GETFD, 0, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_GETFD is served");
    TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_GETFD, "classifies as GETFD");

    // F_SETFD with the bit CLEAR is a real request -- "stop being close-on-exec"
    // -- not an absence of one.
    op = VIV_FCNTL_UNSERVED; cx = true; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_SETFD, 0, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_SETFD(0) is served");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)0, "F_SETFD(0) asks for the flag OFF");

    // MASK, do not reject. Linux's F_SETFD ignores every bit but FD_CLOEXEC
    // rather than refusing the call; being STRICTER than Linux for an input a
    // guest may legally send is its own mistranslation.
    op = VIV_FCNTL_UNSERVED; cx = false; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_SETFD, 0xFFFFu, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_SETFD with stray bits is still served");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)1, "the stray bits are masked, not rejected");

    // Only the low 32 bits of cmd are significant -- it is an `int`. A high-half
    // value whose low word is F_GETFD still means F_GETFD.
    op = VIV_FCNTL_UNSERVED; cx = true; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(0x1234567800000001ull, 0, &op, &cx,
                                              &minfd),
                   (int)VIV_TRANSLATED, "the high half of cmd is not consulted");
    TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_GETFD, "still GETFD");

    // F_GETFL(3) / F_SETFL(4): served since the git-stash non-blocking-pipe fill
    // (git's async pump sets its subprocess pipe O_NONBLOCK via F_SETFL). The
    // decider only CLASSIFIES; the shell reads O_NONBLOCK out of arg itself, so
    // cloexec/min_fd stay irrelevant here -- what this pins is that the two cmds
    // no longer fall to the FORWARD default (the counterpart to their removal
    // from declined[] below).
    op = VIV_FCNTL_UNSERVED; cx = true; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_GETFL, 0, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_GETFL is served");
    TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_GETFL, "0x3 classifies as GETFL");

    op = VIV_FCNTL_UNSERVED; cx = true; minfd = 0xBADu;
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_SETFL, 04000, &op, &cx, &minfd),
                   (int)VIV_TRANSLATED, "F_SETFL is served");
    TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_SETFL, "0x4 classifies as SETFL");

    // The declines. Each is a cmd that EXISTS on Linux and is simply not here --
    // the locking family (F_GETLK=5 / F_SETLK=6 / F_SETLKW=7) + F_{SET,GET}OWN
    // (8/9) + the notify/lease range. F_GETFL=3 / F_SETFL=4 are NO LONGER here:
    // the git-stash non-blocking-pipe fill SERVES them (see the GETFL/SETFL arms
    // in vivarium_fcntl_decide). A declined call must leave the outputs at their
    // unserved values, so a caller that ignores the verdict cannot act on a
    // plausible-looking op.
    static const u64 declined[] = { 5, 6, 7, 8, 9, 1024, 1033 };
    for (u32 i = 0; i < (u32)(sizeof(declined) / sizeof(declined[0])); i++) {
        op = VIV_FCNTL_DUPFD; cx = true; minfd = 0xBADu;
        TEST_EXPECT_EQ((int)vivarium_fcntl_decide(declined[i], 0, &op, &cx, &minfd),
                       (int)VIV_FORWARD, "an unserved cmd declines");
        TEST_EXPECT_EQ((int)op, (int)VIV_FCNTL_UNSERVED,
                       "a declined cmd leaves op UNSERVED, never a stale one");
        TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)0, "and clears cloexec");
        TEST_EXPECT_EQ(minfd, (u64)0, "and clears min_fd");
    }

    // Fail toward the decline on a bad call site, each output nulled in turn --
    // a guard that checked only the first would write through the others.
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_GETFD, 0, NULL, &cx, &minfd),
                   (int)VIV_FORWARD, "NULL op_out -> FORWARD");
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_GETFD, 0, &op, NULL, &minfd),
                   (int)VIV_FORWARD, "NULL cloexec_out -> FORWARD");
    TEST_EXPECT_EQ((int)vivarium_fcntl_decide(VIV_F_GETFD, 0, &op, &cx, NULL),
                   (int)VIV_FORWARD, "NULL min_fd_out -> FORWARD");
}

// -----------------------------------------------------------------------------
// vivarium.ioctl_decide (C2-k1a, interactive git: terminal control). The pure
// request classifier -- the decode that lands before the shell (the V-6a
// pattern). isatty()'s gate is TIOCGWINSZ, so its classification is the
// load-bearing row; the three TCSETS* forms must collapse to one op.
void test_vivarium_ioctl_decide(void) {
    enum viv_ioctl_op op;

    op = VIV_IOCTL_UNSERVED;
    TEST_EXPECT_EQ((int)vivarium_ioctl_decide(VIV_TCGETS, &op),
                   (int)VIV_TRANSLATED, "TCGETS translates");
    TEST_EXPECT_EQ((int)op, (int)VIV_IOCTL_TCGETS, "TCGETS -> TCGETS op");

    op = VIV_IOCTL_UNSERVED;
    TEST_EXPECT_EQ((int)vivarium_ioctl_decide(VIV_TIOCGWINSZ, &op),
                   (int)VIV_TRANSLATED, "TIOCGWINSZ translates -- isatty's probe");
    TEST_EXPECT_EQ((int)op, (int)VIV_IOCTL_TIOCGWINSZ, "TIOCGWINSZ -> TIOCGWINSZ op");

    op = VIV_IOCTL_UNSERVED;
    TEST_EXPECT_EQ((int)vivarium_ioctl_decide(VIV_TIOCSWINSZ, &op),
                   (int)VIV_TRANSLATED, "TIOCSWINSZ translates");
    TEST_EXPECT_EQ((int)op, (int)VIV_IOCTL_TIOCSWINSZ, "TIOCSWINSZ -> TIOCSWINSZ op");

    // All three TCSETS* forms collapse to the single VIV_IOCTL_TCSETS op.
    static const u64 sets[] = { VIV_TCSETS, VIV_TCSETSW, VIV_TCSETSF };
    for (u32 i = 0; i < 3; i++) {
        op = VIV_IOCTL_UNSERVED;
        TEST_EXPECT_EQ((int)vivarium_ioctl_decide(sets[i], &op),
                       (int)VIV_TRANSLATED, "TCSETS* translates");
        TEST_EXPECT_EQ((int)op, (int)VIV_IOCTL_TCSETS,
                       "TCSETS/W/F all classify as the one TCSETS op (no drain/flush stage)");
    }

    // Only the low 32 bits are significant (Linux int request).
    op = VIV_IOCTL_UNSERVED;
    TEST_EXPECT_EQ((int)vivarium_ioctl_decide(0x1234567800005401ull, &op),
                   (int)VIV_TRANSLATED, "the high half of request is not consulted");
    TEST_EXPECT_EQ((int)op, (int)VIV_IOCTL_TCGETS, "still TCGETS");

    // Unserved terminal requests forward, op left UNSERVED. TIOCGPGRP/TIOCSPGRP
    // are the job-control ioctls deliberately deferred to C2-k3 -- they mark the
    // current boundary; TCFLSH/TIOCEXCL are the long tail; 0 / ~0 are garbage.
    static const u64 unserved[] = {
        0x540F,  // TIOCGPGRP (C2-k3)
        0x5410,  // TIOCSPGRP (C2-k3)
        0x540B,  // TCFLSH
        0x540C,  // TIOCEXCL
        0x0,
        0xFFFFFFFFu,
    };
    for (u32 i = 0; i < (u32)(sizeof(unserved) / sizeof(unserved[0])); i++) {
        op = VIV_IOCTL_TCGETS;   // seed a served value to prove it is cleared
        TEST_EXPECT_EQ((int)vivarium_ioctl_decide(unserved[i], &op),
                       (int)VIV_FORWARD, "an unserved terminal request forwards");
        TEST_EXPECT_EQ((int)op, (int)VIV_IOCTL_UNSERVED,
                       "a forwarded request leaves op UNSERVED, never a stale one");
    }

    // NULL op_out fails toward the decline (the openat/fcntl shape).
    TEST_EXPECT_EQ((int)vivarium_ioctl_decide(VIV_TCGETS, NULL),
                   (int)VIV_FORWARD, "NULL op_out -> FORWARD, never a served verdict");
}

// -----------------------------------------------------------------------------
// vivarium.pipe2_domain (#155). The two admitted values are not a conservative
// guess -- they are what the gate's own busybox issues, measured off the binary:
// four call sites through musl's pipe() with a hardcoded `mov x1, #0`, and two
// through pipe2() with `mov w1, #0x80000`. Everything else declines.
// -----------------------------------------------------------------------------
void test_vivarium_pipe2_domain(void) {
    bool cx;

    // flags 0 -- musl's pipe(), and on aarch64 the ONLY way a plain pipe() can
    // be spelled, since the generic syscall table has no legacy `pipe`.
    cx = true;
    TEST_EXPECT_EQ((int)vivarium_pipe2_decide(0, &cx), (int)VIV_TRANSLATED,
                   "flags 0 is served -- this IS pipe() on aarch64");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)0, "and asks for no descriptor flag");

    // O_CLOEXEC -- served rather than declined, and the distinction is real:
    // musl's pipe2 would have recovered from a decline via its own ENOSYS
    // fallback (pipe + fcntl, both served since #151), so this row is about
    // being correct for callers that HAVE no such fallback, not about avoiding
    // breakage. #151 is what makes it representable at all.
    cx = false;
    TEST_EXPECT_EQ((int)vivarium_pipe2_decide(VIV_O_CLOEXEC, &cx),
                   (int)VIV_TRANSLATED, "O_CLOEXEC is served (#151 built the flag)");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)1, "and is carried to the shell");

    // THE DECLINES, and each is a flag Linux's pipe2 genuinely accepts -- so
    // this is the allow-list doing its job, not an unreachable branch. Neither
    // has a devpipe counterpart: there is no packet framing and no non-blocking
    // read, so admitting either would tell a guest something false about the
    // pipe it just received. A declined call must also leave cloexec CLEAR, so
    // a caller that ignores the verdict cannot act on a stale true.
    static const u64 declined[] = {
        VIV_O_NONBLOCK,                     // no non-blocking read exists
        VIV_O_DIRECT,                       // no packet mode exists
        VIV_O_NONBLOCK | VIV_O_CLOEXEC,     // one admitted bit does not carry the other
        VIV_O_DIRECT   | VIV_O_CLOEXEC,
        1u,                                 // a bit no pipe2 flag uses at all
        0xFFFFFFFFu,
    };
    for (u32 i = 0; i < (u32)(sizeof(declined) / sizeof(declined[0])); i++) {
        cx = true;
        TEST_EXPECT_EQ((int)vivarium_pipe2_decide(declined[i], &cx),
                       (int)VIV_FORWARD, "a flag outside the domain declines");
        TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)0,
                       "and clears cloexec rather than leaving it stale");
    }

    // Only the low 32 bits are significant -- flags is an `int`, and a caller
    // may leave the register sign- or zero-extended. A high half must not turn
    // an admitted value into a declined one.
    cx = false;
    TEST_EXPECT_EQ((int)vivarium_pipe2_decide(0x1234567800080000ull, &cx),
                   (int)VIV_TRANSLATED, "the high half of flags is not consulted");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)1, "and the low half still decides");

    // Fail toward the decline on a bad call site.
    TEST_EXPECT_EQ((int)vivarium_pipe2_decide(0, NULL), (int)VIV_FORWARD,
                   "NULL cloexec_out -> FORWARD");
}

void test_vivarium_dup3_domain(void) {
    bool cx;

    // flags 0 -- and on aarch64 this IS dup2(), which has no number of its own,
    // so it is the spelling every shell redirection reaches. Three of the four
    // measured call sites in the gate's busybox hardcode it.
    cx = true;
    TEST_EXPECT_EQ((int)vivarium_dup3_decide(0, &cx), (int)VIV_TRANSLATED,
                   "flags 0 is served -- this IS dup2 on aarch64");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)0, "and asks for no descriptor flag");

    // O_CLOEXEC -- the fourth site is musl's __dup3, which passes the caller's
    // flags straight through, so this is reachable from any applet calling
    // dup3() directly.
    cx = false;
    TEST_EXPECT_EQ((int)vivarium_dup3_decide(VIV_O_CLOEXEC, &cx),
                   (int)VIV_TRANSLATED, "O_CLOEXEC is served (#151 built the flag)");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)1, "and is carried to the shell");

    // THE REFUSALS -- and here is the difference from pipe2 worth pinning in a
    // test rather than only in a comment. pipe2's excluded flags (O_DIRECT,
    // O_NONBLOCK) are ones LINUX SERVES and we cannot, so declining them is a
    // real subset. dup3's accepted set is {0, O_CLOEXEC} and NOTHING ELSE --
    // ksys_dup3 answers EINVAL for the rest -- so this allow-list is EQUAL to
    // Linux's, and the shell must answer EINVAL rather than the ENOSYS decline.
    // The bare `1u` is the load-bearing case: it is what a deny-list built from
    // "reject O_DIRECT and O_NONBLOCK" would serve silently.
    static const u64 refused[] = {
        1u,                                 // a bit no dup3 flag uses at all
        VIV_O_NONBLOCK,                     // Linux's dup3 rejects it too
        VIV_O_DIRECT,
        VIV_O_NONBLOCK | VIV_O_CLOEXEC,     // one admitted bit does not carry the other
        VIV_O_DIRECT   | VIV_O_CLOEXEC,
        0xFFFFFFFFu,
    };
    for (u32 i = 0; i < (u32)(sizeof(refused) / sizeof(refused[0])); i++) {
        cx = true;
        TEST_EXPECT_EQ((int)vivarium_dup3_decide(refused[i], &cx),
                       (int)VIV_FORWARD, "a flag outside the domain is refused");
        TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)0,
                       "and clears cloexec rather than leaving it stale");
    }

    // Only the low 32 bits are significant, and this matters MORE here than for
    // pipe2: musl's __dup3 emits `sxtw x2, w2`, so a negative flags word really
    // does arrive with the whole high half set. A high half must not turn an
    // admitted value into a refused one.
    cx = false;
    TEST_EXPECT_EQ((int)vivarium_dup3_decide(0xFFFFFFFF00080000ull, &cx),
                   (int)VIV_TRANSLATED, "the high half of flags is not consulted");
    TEST_EXPECT_EQ((u64)(cx ? 1 : 0), (u64)1, "and the low half still decides");

    // Fail toward the refusal on a bad call site.
    TEST_EXPECT_EQ((int)vivarium_dup3_decide(0, NULL), (int)VIV_FORWARD,
                   "NULL cloexec_out -> FORWARD");
}

// The phenotype's fork/exec signal-state rule (task #127; ARCH 7.6, POSIX;
// operator-voted 2026-08-17): rfork COPIES the sigtab into the child's OWN
// table; execve resets CAUGHT rows to SIG_DFL and KEEPS SIG_IGN rows. This
// pins the two primitives where the table is directly observable (the in-guest
// legs L217-L228 drive them through a real fork + execve). Each leg names the
// row that would read wrong under the OLD behaviour (a full zero at exec; no
// copy at fork).
void test_vivarium_sigtab_fork_exec_rule(void) {
    struct viv_sigtab *tab =
        (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    TEST_ASSERT(tab != NULL, "sigtab alloc");
    struct viv_ksigaction ign = { .handler = VIV_SIG_IGN, .flags = 0,
                                  .restorer = 0, .mask = 0 };
    struct viv_ksigaction hnd = { .handler = 0x400000ull, .flags = 0x14000000ull,
                                  .restorer = 0x400100ull, .mask = 0x2ull };
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_PIPE, &ign);        // ignored
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_INTERRUPT, &hnd);   // caught
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_TTY_HUP, &hnd);     // caught

    // ---- exec: caught -> SIG_DFL (flags/restorer/mask too); ignored KEPT.
    viv_sigtab_reset_caught(tab);
    struct viv_ksigaction got;
    TEST_ASSERT(!viv_sigtab_note_handler(tab, VIV_SIGNOTE_INTERRUPT, &got),
                "exec: the caught interrupt row is no longer a handler");
    TEST_ASSERT(tab->act[(u32)VIV_SIGNOTE_INTERRUPT].handler == VIV_SIG_DFL
                && tab->act[(u32)VIV_SIGNOTE_INTERRUPT].flags == 0
                && tab->act[(u32)VIV_SIGNOTE_INTERRUPT].restorer == 0
                && tab->act[(u32)VIV_SIGNOTE_INTERRUPT].mask == 0,
                "exec: the caught row is a clean SIG_DFL (flags/restorer/mask zeroed)");
    TEST_ASSERT(!viv_sigtab_note_handler(tab, VIV_SIGNOTE_TTY_HUP, &got),
                "exec: the second caught row reset too");
    TEST_ASSERT(viv_sigtab_note_ignored(tab, VIV_SIGNOTE_PIPE),
                "exec: SIG_IGN SURVIVES execve (POSIX) -- the row the old full zero lost");
    TEST_ASSERT(!viv_sigtab_note_ignored(tab, VIV_SIGNOTE_CHILD_EXIT),
                "exec: an untouched SIG_DFL row stays SIG_DFL");
    viv_sigtab_reset_caught(NULL);                             // NULL-safe

    // ---- main#243 F5: the reset primitives at the TABLE level, with the LAST
    // entry seeded in ALL FOUR fields. The exec-helper tests seed the middle of
    // the table; a reset that stopped one entry short, or zeroed the gate
    // field alone, passed everything above. Both arms: reset_caught must clear
    // a caught COUNT-1 row completely; reset must leave NO byte standing.
    _Static_assert(VIV_SIGNOTE_TTY_TTIN + 1u == VIV_SIGNOTE_COUNT,
                   "the last-entry seed must sit at COUNT-1");
    struct viv_ksigaction lst = { .handler = 0x400200ull, .flags = 0x10000000ull,
                                  .restorer = 0x400300ull, .mask = 0x4ull };
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_TTY_TTIN, &lst);
    TEST_ASSERT(viv_sigtab_note_handler(tab, VIV_SIGNOTE_TTY_TTIN, &got)
                && got.flags == 0x10000000ull && got.restorer == 0x400300ull
                && got.mask == 0x4ull,
                "F5 pre: the COUNT-1 row is a live handler with every field set");
    viv_sigtab_reset_caught(tab);
    TEST_ASSERT(tab->act[(u32)VIV_SIGNOTE_TTY_TTIN].handler == VIV_SIG_DFL
                && tab->act[(u32)VIV_SIGNOTE_TTY_TTIN].flags == 0
                && tab->act[(u32)VIV_SIGNOTE_TTY_TTIN].restorer == 0
                && tab->act[(u32)VIV_SIGNOTE_TTY_TTIN].mask == 0,
                "F5: reset_caught reaches the LAST entry and clears all four fields");
    TEST_ASSERT(viv_sigtab_note_ignored(tab, VIV_SIGNOTE_PIPE),
                "F5: ...and still keeps SIG_IGN");
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_TTY_TTIN, &lst);      // re-arm for the full reset
    viv_sigtab_reset(tab);
    {
        const u8 *raw = (const u8 *)tab;
        u32 nz = 0;
        for (u32 i = 0; i < (u32)sizeof(*tab); i++) nz += (raw[i] != 0u);
        TEST_EXPECT_EQ((long)nz, 0L,
                       "F5: the full reset leaves no byte standing (SIG_IGN rows "
                       "included -- the native rule)");
    }
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_PIPE, &ign);   // the fork arm expects PIPE ignored

    // ---- fork: the child gets its OWN equal copy; a NULL parent table -> NULL.
    struct Proc *parent = proc_alloc();
    struct Proc *child  = proc_alloc();
    TEST_ASSERT(parent != NULL && child != NULL, "proc_alloc x2");
    parent->phenotype = PHENO_LINUX;
    child->phenotype  = PHENO_LINUX;
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_INTERRUPT, &hnd);   // re-arm a caught row
    parent->sigtab = tab;
    TEST_EXPECT_EQ(viv_sigtab_clone_into(child, parent), 0, "fork: clone succeeds");
    TEST_ASSERT(child->sigtab != NULL && child->sigtab != parent->sigtab,
                "fork: the child has its OWN table (never the parent's pointer)");
    bool equal = true;
    for (u32 i = 0; i < (u32)VIV_SIGNOTE_COUNT; i++) {
        if (child->sigtab->act[i].handler  != tab->act[i].handler  ||
            child->sigtab->act[i].flags    != tab->act[i].flags    ||
            child->sigtab->act[i].restorer != tab->act[i].restorer ||
            child->sigtab->act[i].mask     != tab->act[i].mask) equal = false;
    }
    TEST_ASSERT(equal, "fork: every row copied -- caught AND ignored (POSIX fork(2))");
    TEST_ASSERT(viv_sigtab_note_ignored(child->sigtab, VIV_SIGNOTE_PIPE)
                && viv_sigtab_note_handler(child->sigtab, VIV_SIGNOTE_INTERRUPT, &got)
                && got.handler == 0x400000ull,
                "fork: the child reads the ignored PIPE and the caught INTERRUPT");
    // The copy is a SNAPSHOT: a later change on the parent does not reach the child.
    (void)viv_sigtab_set(tab, VIV_SIGNOTE_PIPE, &hnd);
    TEST_ASSERT(viv_sigtab_note_ignored(child->sigtab, VIV_SIGNOTE_PIPE),
                "fork: the child's table is independent of later parent changes");
    struct Proc *child2 = proc_alloc();
    struct Proc *bare   = proc_alloc();
    TEST_ASSERT(child2 != NULL && bare != NULL, "proc_alloc x2 (bare)");
    bare->phenotype = PHENO_LINUX;
    child2->phenotype = PHENO_LINUX;
    TEST_EXPECT_EQ(viv_sigtab_clone_into(child2, bare), 0, "fork: a NULL parent table succeeds");
    TEST_ASSERT(child2->sigtab == NULL, "fork: ...and leaves the child's NULL (all-SIG_DFL)");
    TEST_EXPECT_EQ(viv_sigtab_clone_into(NULL, bare), -1, "fork: NULL child refused");

    // proc_free owns each table (the immortal-per-Proc rule): parent frees tab.
    parent->state = PROC_STATE_ZOMBIE; proc_free(parent);
    child->state  = PROC_STATE_ZOMBIE; proc_free(child);
    child2->state = PROC_STATE_ZOMBIE; proc_free(child2);
    bare->state   = PROC_STATE_ZOMBIE; proc_free(bare);
}

// The T2 fcntl SHELL's F_DUPFD errnos (found by the c8ab2744 close's L-6c legs).
//
// The decide half above is pure; this drives the arm that turns a decision into
// an errno, because that is where the defect lived: handle_dup_posix folds
// "no such fd" and "table full" into one -1, and the arm answered EMFILE for
// both. busybox ash's redirect() probes the TARGET fd of every `N>&M` with
// fcntl(N, F_DUPFD, 10) precisely to learn whether N is open -- EBADF means
// "not open, nothing to save", ANY other errno is "strange" and aborts the
// command. fd 3 is not open in the L-6c gate's shell, so every `3>&1` died with
// `fcntl(3,F_DUPFD,10): No file descriptors available`, the command
// substitution around it yielded "", and the two legs asserting an EMPTY
// capture passed VACUOUSLY -- only the positive control (L6C-K) said no.
//
// Driven through viv_fcntl_for_test (the real arm, on a fresh Proc: no
// exception frame, which the FCNTL case never reads).
void test_vivarium_fcntl_dupfd_errnos(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;

    // ---- POSITIVE CONTROL: a live fd dups at or above the minimum. ------
    // Every negative below is an errno; a shell whose DUPFD arm was wired to
    // nothing would answer them all with the same wrong number. This proves the
    // arm reaches handle_dup_posix and honours the minimum first.
    hidx_t live = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    s64 ctl = viv_fcntl_for_test(p, (u64)live, VIV_F_DUPFD, 10);
    // The minimum is an int to Linux: 2^32 + 10 asks for 10, not past the table.
    s64 ctl_hi = viv_fcntl_for_test(p, (u64)live, VIV_F_DUPFD, (1ull << 32) + 10u);

    // ---- LEG A: F_DUPFD on a CLOSED fd is EBADF -- the ash probe. ---------
    // fd 3 is closed in a fresh Proc (the control's source took slot 0 and its
    // dup landed at or above 10); asserted, not assumed.
    int a_closed = handle_get_cloexec(p, 3);
    s64 a = viv_fcntl_for_test(p, 3, VIV_F_DUPFD, 10);
    // The CLOEXEC spelling is the same op with the flag on -- same answer.
    s64 a2 = viv_fcntl_for_test(p, 3, VIV_F_DUPFD_CLOEXEC, 10);
    // A closed fd with a bad minimum too: Linux looks the fd up first, so the
    // probe's answer must not depend on the minimum it passed.
    s64 a3 = viv_fcntl_for_test(p, 3, VIV_F_DUPFD, (u64)PROC_HANDLE_LIMIT_LINUX);

    // ---- LEG B: F_DUPFD on a LIVE fd with a FULL table is EMFILE. ---------
    // Fill every free slot, prove fullness two ways (the count and a live
    // alloc now refused), then ask.
    int filled = 0;
    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) filled++;
    int b_count = handle_table_count(p->handles);
    hidx_t b_refused = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    s64 b = viv_fcntl_for_test(p, (u64)live, VIV_F_DUPFD, 0);
    // (Leg A had to run BEFORE the fill: full means every index is live, so
    // no closed fd exists to probe afterwards.)

    // ---- LEG C: a minimum at or past the table is EINVAL (Linux: RLIMIT). --
    s64 c = viv_fcntl_for_test(p, (u64)live, VIV_F_DUPFD, (u64)PROC_HANDLE_LIMIT_LINUX);
    // A sign-extended -1 narrows to 0xFFFFFFFF: past the table, EINVAL.
    s64 c2 = viv_fcntl_for_test(p, (u64)live, VIV_F_DUPFD, ~0ull);

    // ---- TEARDOWN, then assert. ---------------------------------------
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);                       // closes every straggler handle

    TEST_ASSERT(live >= 0, "control precondition: a live fd was allocated");
    TEST_ASSERT(ctl >= 10,
                "CONTROL: F_DUPFD(live, 10) lands at or above 10 -- the arm is "
                "wired and honours the minimum");
    TEST_ASSERT(ctl_hi >= 10,
                "CONTROL: F_DUPFD(live, 2^32 + 10) lands at or above 10 -- Linux "
                "reads the minimum as an int (pre-fix: EINVAL)");
    TEST_EXPECT_EQ(a_closed, -1, "A precondition: fd 3 is CLOSED");
    TEST_EXPECT_EQ(a, -(s64)T_E_BADF,
                   "A: F_DUPFD on a closed fd is EBADF -- ash's `N>&M` probe "
                   "reads any other errno as fatal (pre-fix: EMFILE)");
    TEST_EXPECT_EQ(a2, -(s64)T_E_BADF,
                   "A: F_DUPFD_CLOEXEC on a closed fd is EBADF too");
    TEST_EXPECT_EQ(a3, -(s64)T_E_BADF,
                   "A: a closed fd is EBADF even with a minimum past the table");
    TEST_ASSERT(filled > 0, "B precondition: the fill allocated something");
    TEST_EXPECT_EQ(b_count, PROC_HANDLE_LIMIT_LINUX, "B precondition: the table is FULL");
    TEST_EXPECT_EQ(b_refused, -T_E_MFILE,
                   "B precondition: a live alloc is now refused (EMFILE)");
    TEST_EXPECT_EQ(b, -(s64)T_E_MFILE,
                   "B: F_DUPFD on a LIVE fd with a full table is EMFILE -- the "
                   "two errnos are DISTINCT (a fix that always said EBADF "
                   "would fail here)");
    TEST_EXPECT_EQ(c, -(s64)T_E_INVAL,
                   "C: a minimum at the table size is EINVAL, not EMFILE");
    TEST_EXPECT_EQ(c2, -(s64)T_E_INVAL,
                   "C: a sign-extended -1 minimum is EINVAL");
}

// F_GETFL / F_SETFL round-trip through the REAL fcntl shell -> handle_set_nonblock
// / handle_get_status_flags on a live pipe fd (the git-stash non-blocking-pipe
// path). devpipe's EAGAIN behavior is covered by pipe.nonblock_returns_eagain
// (which sets CNONBLOCK directly); THIS covers the fcntl -> handle-helper -> Spoor
// leg, which otherwise only the SKIPpable git-workflow E2E exercises. Also pins F2
// (a pipe write end reports OWRITE, not a misleading OREAD).
void test_vivarium_fcntl_nonblock_roundtrip(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;

    hidx_t rd = -1, wr = -1;
    int pr = sys_pipe_for_proc(p, &rd, &wr);

    // Round-trip on the READ end: GETFL(clear) -> SETFL(O_NONBLOCK) -> GETFL(set)
    // -> SETFL(0) -> GETFL(clear). Then the WRITE end's access mode, and a bad fd.
    s64 g0  = viv_fcntl_for_test(p, (u64)rd, VIV_F_GETFL, 0);
    s64 s1  = viv_fcntl_for_test(p, (u64)rd, VIV_F_SETFL, VIV_O_NONBLOCK);
    s64 g1  = viv_fcntl_for_test(p, (u64)rd, VIV_F_GETFL, 0);
    s64 s2  = viv_fcntl_for_test(p, (u64)rd, VIV_F_SETFL, 0);
    s64 g2  = viv_fcntl_for_test(p, (u64)rd, VIV_F_GETFL, 0);
    s64 gw  = viv_fcntl_for_test(p, (u64)wr, VIV_F_GETFL, 0);
    s64 bad = viv_fcntl_for_test(p, 5, VIV_F_SETFL, VIV_O_NONBLOCK);   // fd 5 is closed
    // The fd is an unsigned int to Linux: a stale upper half still names rd.
    s64 ghi = viv_fcntl_for_test(p, (1ull << 32) + (u64)rd, VIV_F_GETFL, 0);
    // Flags with no mechanism are refused, never dropped; an unrelated bit
    // (O_LARGEFILE, which musl ORs into every F_SETFL) still is dropped.
    s64 son   = viv_fcntl_for_test(p, (u64)rd, VIV_F_SETFL, VIV_O_APPEND);
    s64 sasy  = viv_fcntl_for_test(p, (u64)rd, VIV_F_SETFL, VIV_O_ASYNC);
    s64 sdir  = viv_fcntl_for_test(p, (u64)rd, VIV_F_SETFL, VIV_O_DIRECT);
    s64 snoa  = viv_fcntl_for_test(p, (u64)rd, VIV_F_SETFL, VIV_O_NOATIME);
    s64 slrg  = viv_fcntl_for_test(p, (u64)rd, VIV_F_SETFL, VIV_O_LARGEFILE);
    // O_APPEND rides the open-time mode, which no Dev a kernel test can open
    // honours; stamp the write end's mode, read, restore (before any assert).
    s64 ga = -1, soff = -1, skeep = -1;
    if (pr == 0) {
        struct Spoor *ws = (struct Spoor *)handle_peek_for_test(p, wr)->obj;
        int wsaved = ws->mode;
        ws->mode = 1 | (int)SYS_WALK_OPEN_OAPPEND;
        ga = viv_fcntl_for_test(p, (u64)wr, VIV_F_GETFL, 0);
        soff  = viv_fcntl_for_test(p, (u64)wr, VIV_F_SETFL, 0);
        skeep = viv_fcntl_for_test(p, (u64)wr, VIV_F_SETFL,
                                   VIV_O_APPEND | VIV_O_NONBLOCK);
        ws->mode = wsaved;
    }

    // Observe -> teardown -> assert (TEST_* may early-return).
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_EXPECT_EQ(pr, 0, "pipe created");
    TEST_ASSERT(g0 >= 0, "F_GETFL succeeds");
    TEST_EXPECT_EQ((s64)(g0 & (s64)VIV_O_NONBLOCK), 0, "F_GETFL: O_NONBLOCK CLEAR initially");
    TEST_EXPECT_EQ((s64)(g0 & 3), 0, "F_GETFL: read end reports OREAD (0)");
    TEST_EXPECT_EQ(s1, 0, "F_SETFL O_NONBLOCK returns 0");
    TEST_ASSERT((g1 & (s64)VIV_O_NONBLOCK) != 0,
                "F_GETFL reads O_NONBLOCK back -- SETFL->handle_set_nonblock->GETFL round-trips");
    TEST_EXPECT_EQ(s2, 0, "F_SETFL 0 returns 0");
    TEST_EXPECT_EQ((s64)(g2 & (s64)VIV_O_NONBLOCK), 0, "F_SETFL 0 CLEARS O_NONBLOCK");
    TEST_EXPECT_EQ((s64)(gw & 3), 1, "F_GETFL: write end reports OWRITE (1) -- the F2 mode fix");
    TEST_EXPECT_EQ(bad, -(s64)T_E_BADF, "F_SETFL on a closed fd is EBADF, not silent success");
    TEST_EXPECT_EQ(ga, (s64)(VIV_O_WRONLY | VIV_O_APPEND),
                   "F_GETFL reports O_APPEND for an append open");
    TEST_EXPECT_EQ(ghi, g2, "F_GETFL on 2^32 + fd reads fd (pre-fix EBADF)");
    TEST_EXPECT_EQ(son, -(s64)T_E_INVAL,
                   "F_SETFL turning O_APPEND on is EINVAL (pre-fix: silently dropped)");
    TEST_EXPECT_EQ(sasy, -(s64)T_E_INVAL, "F_SETFL O_ASYNC is EINVAL");
    TEST_EXPECT_EQ(sdir, -(s64)T_E_INVAL, "F_SETFL O_DIRECT is EINVAL");
    TEST_EXPECT_EQ(snoa, -(s64)T_E_INVAL, "F_SETFL O_NOATIME is EINVAL");
    TEST_EXPECT_EQ(slrg, 0, "F_SETFL drops O_LARGEFILE, as Linux does");
    TEST_EXPECT_EQ(soff, -(s64)T_E_INVAL, "F_SETFL turning O_APPEND off is EINVAL");
    TEST_EXPECT_EQ(skeep, 0, "F_SETFL restating O_APPEND with O_NONBLOCK is served");
}

// The dup(2) arm (git-remote-https' helper pipe). Drives viv_dup_for_test on a
// fresh phenotype Proc, proving the ARM is reached (not merely that the verdict
// is TIER2): a live non-socket fd dups to a fresh number, a closed fd is EBADF,
// and a SOCKET source is ALIASED (the socktab-across-images vote, VIVARIUM
// 5.5.2): the new number carries its OWN copy of the row with a fresh epoch,
// and the source row is untouched. (Until this vote landed the arm DECLINED a
// socket source with ENOSYS.) The EBADF/EMFILE split itself rides the identical
// handle_dup_posix primitive proven in test_vivarium_fcntl_dupfd_errnos above.
void test_vivarium_dup_arm(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;

    // POSITIVE: a live, non-socket fd dups to a fresh number (slot 0 -> slot 1).
    hidx_t live = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    s64 dup_ok = viv_dup_for_test(p, (u64)live);

    // EBADF: fd 3 is closed in a fresh Proc (live took 0, its dup 1). Probed
    // BEFORE the socket alloc below, which would otherwise take a low free slot.
    int closed_bit = handle_get_cloexec(p, 3);
    s64 dup_badf = viv_dup_for_test(p, 3);

    // SOCKET ALIAS: an fd carrying a socktab row dups to a fresh number that
    // carries its OWN copy of the row (same proto/n/state, a DIFFERENT epoch);
    // the source row survives untouched.
    p->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(p->socktab != NULL, "socktab alloc");
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) p->socktab->s[i].fd = -1;
    hidx_t sockfd = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    viv_socktab_claim(p->socktab, (s32)sockfd, VIV_NET_TCP, 200, VIV_SOCK_FRESH, NULL);
    struct viv_sock eo_pre;
    bool sock_pre = viv_socktab_get(p->socktab, (s32)sockfd, &eo_pre);
    s64 dup_sock = viv_dup_for_test(p, (u64)sockfd);
    struct viv_sock ea, eo;
    bool alias_row = dup_sock >= 0 && viv_socktab_get(p->socktab, (s32)dup_sock, &ea);
    bool orig_row  = viv_socktab_get(p->socktab, (s32)sockfd, &eo);
    u32 rows = 0;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++)
        if (p->socktab->s[i].state != VIV_SOCK_FREE) rows++;

    // TEARDOWN, then assert (TEST_ASSERT returns; proc_free frees the socktab).
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(live >= 0, "precondition: a live fd was allocated");
    TEST_ASSERT(dup_ok >= 0 && dup_ok != live,
                "POSITIVE: dup of a live fd yields a fresh fd -- the arm reaches "
                "handle_dup_posix, it is not a no-op verdict");
    TEST_EXPECT_EQ(closed_bit, -1, "precondition: fd 3 is CLOSED");
    TEST_EXPECT_EQ(dup_badf, -(s64)T_E_BADF, "dup of a closed fd is EBADF");
    TEST_ASSERT(sock_pre, "precondition: the socktab entry exists");
    TEST_ASSERT(dup_sock >= 0 && dup_sock != (s64)sockfd,
                "SOCKET ALIAS: dup of a socktab-tracked fd yields a fresh fd");
    TEST_ASSERT(alias_row && ea.proto == VIV_NET_TCP && ea.n == 200
                && ea.state == VIV_SOCK_FRESH,
                "the new number carries its OWN copy of the row (proto/n/state)");
    TEST_ASSERT(orig_row && eo.epoch == eo_pre.epoch,
                "the source row is untouched (same epoch)");
    TEST_ASSERT(alias_row && orig_row && ea.epoch != eo.epoch,
                "the alias has its OWN identity (fresh epoch) -- a keyed write "
                "snapshotted on one cannot land on the other");
    TEST_EXPECT_EQ((u64)rows, 2ull, "exactly two rows: the source and its alias");
}

// The socktab across images, the fork half (operator-voted A: COPY at fork),
// driven exactly as rfork_internal drives it: prepare, then the snapshot AS
// THE HOOK of handle_table_copy_into_hooked, then finish. The filter -- keep
// only rows whose fd the CHILD holds -- is exercised against the REAL copy: fd
// 0 is a transferable handle (copied), fd 7 is a row with NO handle behind it
// (a hole in the child: the stale-row-in-a-hole case the filter exists to
// prevent), and the parent's table is untouched. Each control one variable
// away: a parent with no table leaves the child NULL; epochs and the counter
// carry over.
//
// THE F1 WITNESS (the socktab holotype): the snapshot must run INSIDE the
// handle copy's source-lock hold. The test wraps the real hook in one that
// also records whether the parent's handle lock was held when it ran -- a
// rewrite that snapshots after the copy returns (the two-hold shape that
// handed a peer-raced child a mismatched handle/row pair) fails that record.
struct socktab_fork_witness {
    struct viv_socktab_fork  f;
    const struct Proc       *parent;
    bool                     lock_held;
    u32                      calls;
};
static void socktab_fork_hook_witness(void *arg) {
    struct socktab_fork_witness *w = (struct socktab_fork_witness *)arg;
    w->calls++;
    w->lock_held = (w->parent->handles->lock.value != 0);
    viv_socktab_fork_snapshot(&w->f);
}

void test_vivarium_socktab_clone_into(void) {
    struct Proc *parent = proc_alloc();
    struct Proc *child  = proc_alloc();
    TEST_ASSERT(parent != NULL && child != NULL, "proc_alloc x2");
    parent->phenotype = PHENO_LINUX;
    child->phenotype  = PHENO_LINUX;

    // A socket-less parent (parent->socktab still NULL here): prepare allocates
    // the carrier UNCONDITIONALLY since F3 (so a peer's socket() racing the copy
    // is captured), and finish frees it as all-holes -> the child's table stays
    // NULL. Before F3 prepare returned a NULL carrier and this leg asserted that;
    // the unconditional allocation is exactly what closes the race, so the leg
    // now checks the carrier is allocated THEN freed.
    struct viv_socktab_fork f0 = { .parent = NULL, .dst = NULL };
    int  rc_null    = viv_socktab_fork_prepare(&f0, parent);
    bool prep_alloc = (f0.dst != NULL);
    viv_socktab_fork_finish(child, &f0);
    bool f0_freed   = (f0.dst == NULL);
    bool child_null = (__atomic_load_n(&child->socktab, __ATOMIC_ACQUIRE) == NULL);

    parent->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(parent->socktab != NULL, "socktab alloc");
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) parent->socktab->s[i].fd = -1;
    hidx_t h0 = handle_alloc(parent, KOBJ_THREAD, RIGHT_READ, NULL);   // fd 0
    viv_socktab_claim(parent->socktab, (s32)h0, VIV_NET_TCP, 11, VIV_SOCK_CONNECTED, NULL);
    viv_socktab_claim(parent->socktab, 7, VIV_NET_UDP, 12, VIV_SOCK_FRESH, NULL); // no handle
    struct viv_sock p0;
    viv_socktab_get(parent->socktab, (s32)h0, &p0);
    u64 parent_next = parent->socktab->next_epoch;

    // The real sequence, with the witness wrapped around the snapshot.
    struct socktab_fork_witness w = { .parent = parent, .lock_held = false, .calls = 0 };
    int rc = viv_socktab_fork_prepare(&w.f, parent);
    bool prepared = (w.f.dst != NULL);
    handle_table_copy_into_hooked(child, parent, socktab_fork_hook_witness, &w);
    bool parent_lock_free_after = (parent->handles->lock.value == 0);
    viv_socktab_fork_finish(child, &w.f);
    struct viv_socktab *ct = __atomic_load_n(&child->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock c0;
    bool child_has0 = ct && viv_socktab_get(ct, (s32)h0, &c0);
    bool child_has7 = ct && viv_socktab_get(ct, 7, NULL);
    u64  child_next = ct ? ct->next_epoch : 0;
    bool child_lock_free = ct && (ct->lock.value == 0);
    bool carrier_cleared = (w.f.dst == NULL);
    // The parent is untouched: both rows still there.
    bool parent_has0 = viv_socktab_get(parent->socktab, (s32)h0, NULL);
    bool parent_has7 = viv_socktab_get(parent->socktab, 7, NULL);
    // The child's table is its own: a drop in the child leaves the parent's row.
    if (ct) viv_socktab_drop(ct, (s32)h0);
    bool parent_still0 = viv_socktab_get(parent->socktab, (s32)h0, NULL);

    // A parent whose rows are ALL holes for the child: nothing survives, the
    // table is freed, the child's pointer stays NULL (lazily allocated later).
    struct Proc *child2 = proc_alloc();
    TEST_ASSERT(child2 != NULL, "proc_alloc child2");
    child2->phenotype = PHENO_LINUX;
    viv_socktab_drop(parent->socktab, (s32)h0);       // leave only the hole row (7)
    struct viv_socktab_fork f2 = { .parent = NULL, .dst = NULL };
    int  rc2 = viv_socktab_fork_prepare(&f2, parent);
    handle_table_copy_into_hooked(child2, parent, viv_socktab_fork_snapshot, &f2);
    viv_socktab_fork_finish(child2, &f2);
    bool child2_null = (__atomic_load_n(&child2->socktab, __ATOMIC_ACQUIRE) == NULL);

    child2->state = PROC_STATE_ZOMBIE; proc_free(child2);
    child->state  = PROC_STATE_ZOMBIE; proc_free(child);
    parent->state = PROC_STATE_ZOMBIE; proc_free(parent);

    TEST_EXPECT_EQ(rc_null, 0, "prepare succeeds for a socket-less parent");
    TEST_ASSERT(prep_alloc, "...and allocates the carrier UNCONDITIONALLY (F3: captures a peer socket() racing the copy)");
    TEST_ASSERT(f0_freed && child_null, "...but finish frees the all-holes carrier -> child table NULL");
    TEST_EXPECT_EQ(rc, 0, "prepare succeeds");
    TEST_ASSERT(prepared, "...and allocated the carrier for a parent WITH a table");
    TEST_EXPECT_EQ((u64)w.calls, 1ull, "the hook ran exactly once");
    TEST_ASSERT(w.lock_held, "F1 WITNESS: the snapshot ran INSIDE the parent's handle-lock hold");
    TEST_ASSERT(parent_lock_free_after, "...and the copy released that lock afterwards");
    TEST_ASSERT(child_has0 && c0.proto == VIV_NET_TCP && c0.n == 11
                && c0.state == VIV_SOCK_CONNECTED && c0.epoch == p0.epoch,
                "a row whose fd the child HOLDS is copied whole, epoch included");
    TEST_ASSERT(!child_has7, "a row whose fd the child does NOT hold is dropped "
                             "(a hole must not carry a stale row)");
    TEST_EXPECT_EQ(child_next, parent_next, "the epoch counter carries over");
    TEST_ASSERT(child_lock_free, "the child's lock is fresh (not the parent's held word)");
    TEST_ASSERT(carrier_cleared, "finish consumed the carrier (dst NULL)");
    TEST_ASSERT(parent_has0 && parent_has7, "CONTROL: the parent's rows are untouched");
    TEST_ASSERT(parent_still0, "the child's table is its OWN: a child drop leaves the parent");
    TEST_EXPECT_EQ(rc2, 0, "second prepare succeeds");
    TEST_ASSERT(child2_null, "no surviving row -> the table is freed and the child stays NULL");
}

// The alias rule AT THE dup / F_DUPFD / dup3 ARMS against the refusals the
// holotype (F4) found untested: with the SOCKET TABLE full, dup(sock) and
// F_DUPFD(sock) are EMFILE and the HANDLE table is untouched (the room check
// precedes the install); a REFUSED dup3 (a closed source -> EBADF; old == new
// -> EINVAL) leaves the live row at the target number alone; and F_DUPFD of a
// socket mints the alias row (fresh epoch) at the number the arm chose.
void test_vivarium_socktab_arm_refusals(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(p->socktab != NULL, "socktab alloc");
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) p->socktab->s[i].fd = -1;

    hidx_t sock = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);    // fd 0
    hidx_t nine = -1;
    while ((nine = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL)) >= 0 && nine < 9) { }
    viv_socktab_claim(p->socktab, (s32)sock, VIV_NET_TCP, 300, VIV_SOCK_CONNECTED, NULL);
    viv_socktab_claim(p->socktab, 9, VIV_NET_UDP, 301, VIV_SOCK_FRESH, NULL);   // a live row at 9
    struct viv_sock e9_before;
    viv_socktab_get(p->socktab, 9, &e9_before);

    // ---- F_DUPFD of a socket: the alias row lands at the chosen number. ----
    s64 fd_d = viv_fcntl_for_test(p, (u64)sock, VIV_F_DUPFD, 20);
    struct viv_sock ed;
    bool row_d = (fd_d >= 20) && viv_socktab_get(p->socktab, (s32)fd_d, &ed);
    struct viv_sock es;
    viv_socktab_get(p->socktab, (s32)sock, &es);

    // ---- REFUSED dup3 keeps the live row at the target. ----
    int  closed_fd = 500;
    int  closed_pre = handle_get_cloexec(p, closed_fd);
    s64  r_badf  = viv_dup3_for_test(p, (u64)closed_fd, 9, 0);
    s64  r_inval = viv_dup3_for_test(p, 9, 9, 0);
    struct viv_sock e9_after;
    bool row9_kept = viv_socktab_get(p->socktab, 9, &e9_after)
                  && e9_after.epoch == e9_before.epoch && e9_after.n == 301;

    // ---- The socket table FULL: dup / F_DUPFD of a socket are EMFILE and the
    // handle table is UNTOUCHED (room is checked before the install). ----
    for (s32 fd = 100; ; fd++)
        if (!viv_socktab_claim(p->socktab, fd, VIV_NET_TCP, 1, VIV_SOCK_FRESH, NULL)) break;
    bool full = !viv_socktab_has_room(p->socktab);
    int  handles_before = handle_table_count(p->handles);
    s64  r_dup   = viv_dup_for_test(p, (u64)sock);
    s64  r_dupfd = viv_fcntl_for_test(p, (u64)sock, VIV_F_DUPFD, 40);
    int  handles_after = handle_table_count(p->handles);
    // ...while a NON-socket source still dups (no row needed). fd 8, not 9:
    // 9 carries the live row the refused-dup3 legs above protect, so it IS
    // a socket to the table.
    s64  r_file  = viv_dup_for_test(p, 8);

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(sock == 0 && nine == 9, "precondition: fds 0 (socket) and 9 (a live file)");
    TEST_ASSERT(row_d && ed.proto == VIV_NET_TCP && ed.n == 300 && ed.epoch != es.epoch,
                "F_DUPFD(sock, 20) lands >= 20 with its OWN copy of the row (fresh epoch)");
    TEST_EXPECT_EQ(closed_pre, -1, "precondition: fd 500 is closed");
    TEST_EXPECT_EQ(r_badf,  -(s64)T_E_BADF,  "dup3(closed, 9) is EBADF");
    TEST_EXPECT_EQ(r_inval, -(s64)T_E_INVAL, "dup3(9, 9) is EINVAL");
    TEST_ASSERT(row9_kept, "...and both refusals leave the live row at 9 untouched (same epoch, same n)");
    TEST_ASSERT(full, "precondition: the socket table is full");
    TEST_EXPECT_EQ(r_dup,   -(s64)T_E_MFILE, "dup(sock) with no row free is EMFILE");
    TEST_EXPECT_EQ(r_dupfd, -(s64)T_E_MFILE, "F_DUPFD(sock) with no row free is EMFILE");
    TEST_EXPECT_EQ(handles_after, handles_before,
                   "...and neither refusal installed a handle (room precedes the install)");
    TEST_ASSERT(r_file >= 0, "CONTROL: a non-socket source still dups with the table full");
}

// The alias rule's table op, directly: copy-with-fresh-epoch, replace-on-claim
// at the target, the non-socket no-op, and the full-table refusal.
void test_vivarium_socktab_alias(void) {
    struct viv_socktab *const tab = test_scratch(sizeof *tab);
    if (!tab) return;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) {
        tab->s[i].fd = -1; tab->s[i].state = VIV_SOCK_FREE;
        tab->s[i].proto = 0; tab->s[i].n = 0; tab->s[i].epoch = 0;
    }
    tab->next_epoch = 0;
    tab->lock = SPIN_LOCK_INIT;
    struct viv_sock e, a;

    TEST_ASSERT(viv_socktab_claim(tab, 3, VIV_NET_TCP, 40, VIV_SOCK_CONNECTED, NULL), "claim fd 3");
    TEST_ASSERT(viv_socktab_set_bound(tab, 3, 1, 0x7f000001u, 8080)
                || viv_socktab_get(tab, 3, &e), "bound fields (epoch 1) or readable");
    viv_socktab_get(tab, 3, &e);
    TEST_EXPECT_EQ(viv_socktab_alias(tab, 3, 9), 1, "alias fd 3 -> 9");
    TEST_ASSERT(viv_socktab_get(tab, 9, &a) && a.proto == VIV_NET_TCP && a.n == 40
                && a.state == VIV_SOCK_CONNECTED && a.bound_port == e.bound_port,
                "the alias carries the row's fields");
    TEST_ASSERT(a.epoch != e.epoch, "...with a FRESH epoch");
    TEST_ASSERT(!viv_socktab_set_state(tab, 9, e.epoch, VIV_SOCK_FRESH),
                "a keyed write with the source's epoch lands nowhere on the alias");
    TEST_ASSERT(viv_socktab_get(tab, 3, &e) && e.state == VIV_SOCK_CONNECTED,
                "the source row is untouched");
    TEST_EXPECT_EQ(viv_socktab_alias(tab, 5, 10), 0, "a non-socket source is a no-op");
    TEST_ASSERT(!viv_socktab_get(tab, 10, NULL), "...and mints no row");
    // Replace-on-claim at the target: a stale row keyed on 9 is REPLACED.
    TEST_ASSERT(viv_socktab_claim(tab, 4, VIV_NET_UDP, 41, VIV_SOCK_FRESH, NULL), "claim fd 4");
    TEST_EXPECT_EQ(viv_socktab_alias(tab, 4, 9), 1, "alias fd 4 -> 9 (over the old alias)");
    u32 rows9 = 0;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++)
        if (tab->s[i].state != VIV_SOCK_FREE && tab->s[i].fd == 9) rows9++;
    TEST_EXPECT_EQ((u64)rows9, 1ull, "exactly one row keyed on 9");
    TEST_ASSERT(viv_socktab_get(tab, 9, &a) && a.proto == VIV_NET_UDP, "...the new one");
    TEST_ASSERT(viv_socktab_alias_fits(tab, 3, 9), "fits: the target has a row to reuse");
    TEST_ASSERT(viv_socktab_alias_fits(tab, 5, 12), "fits: a non-socket source needs no row");
    // Fill the table; then an alias onto a FRESH number has no room.
    for (s32 fd = 100; ; fd++) {
        if (!viv_socktab_claim(tab, fd, VIV_NET_TCP, 1, VIV_SOCK_FRESH, NULL)) break;
    }
    TEST_ASSERT(!viv_socktab_alias_fits(tab, 3, 200), "full: an alias onto a fresh number does not fit");
    TEST_EXPECT_EQ(viv_socktab_alias(tab, 3, 200), -1, "...and the alias refuses (-1)");
    TEST_ASSERT(viv_socktab_alias_fits(tab, 3, 9), "full: onto a number WITH a row still fits");
    TEST_EXPECT_EQ(viv_socktab_alias(tab, 3, 9), 1, "...and succeeds by reusing that slot");
    TEST_EXPECT_EQ(viv_socktab_alias(NULL, 3, 9), 0, "NULL table: no-op");
}

// The alias rule AT THE dup3 ARM (the inetd idiom, dup2(connfd, 0)): a socket
// source's row is copied onto the target number; a non-socket source onto a
// socket number DROPS that number's row (the fd-freeing obligation).
void test_vivarium_dup3_alias(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(p->socktab != NULL, "socktab alloc");
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) p->socktab->s[i].fd = -1;

    hidx_t sock = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);    // fd 0
    hidx_t file = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p); // fd 1
    viv_socktab_claim(p->socktab, (s32)sock, VIV_NET_TCP, 300, VIV_SOCK_CONNECTED, NULL);

    s64 r1 = viv_dup3_for_test(p, (u64)sock, 9, 0);          // socket -> 9
    struct viv_sock e9;
    bool row9 = viv_socktab_get(p->socktab, 9, &e9);
    bool row0 = viv_socktab_get(p->socktab, (s32)sock, NULL);
    s64 r2 = viv_dup3_for_test(p, (u64)file, 9, 0);          // file -> 9 (a socket number)
    bool row9_after = viv_socktab_get(p->socktab, 9, NULL);
    bool row0_after = viv_socktab_get(p->socktab, (s32)sock, NULL);

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(sock == 0 && file == 1, "precondition: fds 0 (socket) and 1 (file)");
    TEST_EXPECT_EQ(r1, 9, "dup3(socket, 9) succeeds (no longer ENOSYS)");
    TEST_ASSERT(row9 && e9.proto == VIV_NET_TCP && e9.n == 300 && e9.state == VIV_SOCK_CONNECTED,
                "the target number carries its own copy of the row");
    TEST_ASSERT(row0, "the source row survives");
    TEST_EXPECT_EQ(r2, 9, "dup3(file, 9) onto the socket number succeeds");
    TEST_ASSERT(!row9_after, "...and DROPS 9's row (the fd-freeing obligation)");
    TEST_ASSERT(row0_after, "...while the original socket's row is untouched");
}

// 6b: execve drops the socktab entry of every close-on-exec socket, and ONLY
// those. handle_close_on_exec frees a cloexec fd via the handle_close PRIMITIVE,
// which -- unlike the close SYSCALL arm -- does not touch the socktab, so without
// this sweep the freed fd number carries a stale (proto, n) row into the new
// image. Drives viv_socktab_drop_cloexec directly on a fresh phenotype Proc.
//
// THREE entries, one per outcome, so a wrong predicate is caught:
//   - a cloexec socket             -> DROPPED (the fix);
//   - a plain (kept) socket        -> SURVIVES (a sweep that over-drops fails);
//   - a stale entry at a CLOSED fd -> SURVIVES (handle_get_cloexec == -1; a sweep
//     written `!= 0` instead of `== 1` would wrongly drop it).
void test_vivarium_exec_drops_cloexec_sockets(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(p->socktab != NULL, "socktab alloc");

    // handle_alloc hands back the fd; the socktab entry is keyed on that same
    // number, exactly as a phenotype socket() pairs the handle and the entry.
    hidx_t cloexec_fd = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    hidx_t plain_fd   = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    hidx_t stale_fd   = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(cloexec_fd >= 0 && plain_fd >= 0 && stale_fd >= 0,
                "three handles allocated");
    handle_set_cloexec(p, cloexec_fd, true);

    viv_socktab_claim(p->socktab, (s32)cloexec_fd, VIV_NET_TCP, 100, VIV_SOCK_FRESH, NULL);
    viv_socktab_claim(p->socktab, (s32)plain_fd,   VIV_NET_TCP, 101, VIV_SOCK_FRESH, NULL);
    viv_socktab_claim(p->socktab, (s32)stale_fd,   VIV_NET_TCP, 102, VIV_SOCK_FRESH, NULL);
    // Close the stale fd's HANDLE via the primitive (not the close syscall), so
    // its entry lingers at a now-closed fd -- the shape a pre-existing stale row
    // has, and the case the sweep must NOT touch.
    handle_close(p, stale_fd);

    // ---- CONTROLS: the cloexec bits and the pre-drop entries are as set up. ----
    int  cloexec_bit = handle_get_cloexec(p, cloexec_fd);   // expect 1
    int  plain_bit   = handle_get_cloexec(p, plain_fd);     // expect 0
    int  stale_bit   = handle_get_cloexec(p, stale_fd);     // expect -1 (closed)
    bool pre_cloexec = viv_socktab_get(p->socktab, (s32)cloexec_fd, NULL);
    bool pre_plain   = viv_socktab_get(p->socktab, (s32)plain_fd,   NULL);
    bool pre_stale   = viv_socktab_get(p->socktab, (s32)stale_fd,   NULL);

    // ---- THE SWEEP. ----
    viv_socktab_drop_cloexec(p);

    bool post_cloexec = viv_socktab_get(p->socktab, (s32)cloexec_fd, NULL);
    bool post_plain   = viv_socktab_get(p->socktab, (s32)plain_fd,   NULL);
    bool post_stale   = viv_socktab_get(p->socktab, (s32)stale_fd,   NULL);

    // ---- TEARDOWN, then assert (TEST_ASSERT returns; proc_free frees socktab). --
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_EXPECT_EQ(cloexec_bit, 1, "control: the cloexec fd IS cloexec");
    TEST_EXPECT_EQ(plain_bit,   0, "control: the plain fd is NOT cloexec");
    TEST_EXPECT_EQ(stale_bit,  -1, "control: the stale fd is CLOSED");
    TEST_ASSERT(pre_cloexec && pre_plain && pre_stale,
                "control: all three entries exist before the sweep");

    TEST_ASSERT(!post_cloexec,
                "FIX: the cloexec socket's entry is DROPPED -- a sweep that skips "
                "the drop leaves the stale (proto,n) row for the new image");
    TEST_ASSERT(post_plain,
                "the plain socket's entry SURVIVES -- a sweep that over-drops "
                "every entry fails here");
    TEST_ASSERT(post_stale,
                "the closed-fd stale entry SURVIVES -- handle_get_cloexec == -1, "
                "so a sweep written `!= 0` instead of `== 1` would wrongly drop it");
}

// NP-5: the readiness cache. A stand-in for a /net ready Spoor: a Spoor on a
// Dev (never registered) whose close counts into a counter of that Spoor's own
// (aux) -- so "released exactly once" is asserted of EACH Spoor, where a total
// would let a double release of one and a leak of another cancel out.
static int viv_ready_stub_close(struct Spoor *c) { (*(u32 *)c->aux)++; return 0; }
static struct Dev g_viv_ready_stub_dev = {
    .dc    = (int)'+',
    .name  = "vivreadystub",
    .close = viv_ready_stub_close,
};
static struct Spoor *viv_ready_stub(u32 *closes) {
    struct Spoor *sp = spoor_alloc(&g_viv_ready_stub_dev);
    if (sp) sp->aux = closes;
    return sp;
}
static int viv_ready_refs(struct Spoor *sp) {
    return __atomic_load_n(&sp->ref, __ATOMIC_ACQUIRE);
}

// The cache API on a table of its own: get hands out a NEW reference, install is
// keyed on the row's identity and refuses a filled row, a connection has one
// Spoor however many rows (dups) name it, and every path that clears a slot --
// drop, claim's replace, the alias's replace, the reset, the free -- releases
// that row's reference exactly once. Results are taken first and asserted after
// the teardown, so a failing leg still frees the table.
void test_vivarium_socktab_ready_cache(void) {
    struct viv_socktab *tab = (struct viv_socktab *)kzalloc(sizeof(*tab), 0);
    TEST_ASSERT(tab != NULL, "socktab alloc");
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) tab->s[i].fd = -1;

    static u32 closes[8];
    struct Spoor *sp[8];
    bool stubs = true;
    for (u32 k = 0; k < 8; k++) {
        closes[k] = 0;
        sp[k] = viv_ready_stub(&closes[k]);
        if (!sp[k]) stubs = false;
    }
    if (!stubs) {
        for (u32 k = 0; k < 8; k++) spoor_clunk(sp[k]);
        viv_socktab_free(tab);
        TEST_ASSERT(false, "stub Spoors allocated");
    }

    struct viv_sock e;
    struct Spoor   *got;

    // An fd with no row: nothing snapshotted, nothing handed out.
    bool none_row = viv_socktab_ready_get(tab, 5, &e, &got);
    bool none_got = (got == NULL);

    // A fresh row is uncached; an install hands the table the caller's reference.
    bool claimed5 = viv_socktab_claim(tab, 5, VIV_NET_TCP, 3, VIV_SOCK_CONNECTED, NULL);
    bool row5     = viv_socktab_ready_get(tab, 5, &e, &got);
    bool fresh5   = (got == NULL);
    u64  ep5      = e.epoch;
    bool inst5    = viv_socktab_ready_install(tab, 5, ep5, sp[0]);
    int  ref_inst = viv_ready_refs(sp[0]);                 // 1: the table's

    // get hands out a NEW reference, which the caller releases.
    viv_socktab_ready_get(tab, 5, &e, &got);
    bool got_sp0  = (got == sp[0]);
    int  ref_got  = viv_ready_refs(sp[0]);                 // 2
    spoor_clunk(got);
    int  ref_back = viv_ready_refs(sp[0]);                 // 1

    // A filled row refuses a second Spoor, which stays the caller's.
    bool refill      = viv_socktab_ready_install(tab, 5, ep5, sp[1]);
    int  ref_refused = viv_ready_refs(sp[1]);              // 1
    viv_socktab_ready_get(tab, 5, NULL, &got);
    bool kept_sp0    = (got == sp[0]);
    spoor_clunk(got);

    // Identity: another row's epoch, a later epoch, an fd with no row, NULLs.
    bool claimed6  = viv_socktab_claim(tab, 6, VIV_NET_UDP, 4, VIV_SOCK_FRESH, NULL);
    viv_socktab_ready_get(tab, 6, &e, NULL);
    u64  ep6       = e.epoch;
    bool other_ep  = viv_socktab_ready_install(tab, 6, ep5, sp[1]);
    bool later_ep  = viv_socktab_ready_install(tab, 6, ep6 + 1, sp[1]);
    bool no_row    = viv_socktab_ready_install(tab, 77, ep6, sp[1]);
    bool null_sp   = viv_socktab_ready_install(tab, 6, ep6, NULL);
    bool null_tab  = viv_socktab_ready_install(NULL, 6, ep6, sp[1]);
    u32  sp1_idle  = closes[1];                            // 0: nothing took it

    // drop releases the table's reference once; a second drop finds nothing.
    viv_socktab_drop(tab, 5);
    u32  drop_closes = closes[0];                          // 1
    bool row5_gone   = !viv_socktab_ready_get(tab, 5, NULL, NULL);
    viv_socktab_drop(tab, 5);
    u32  drop_again  = closes[0];                          // still 1

    // Replace-on-claim: a row still keyed on a reissued fd is released with it.
    bool inst6        = viv_socktab_ready_install(tab, 6, ep6, sp[1]);
    bool reclaim6     = viv_socktab_claim(tab, 6, VIV_NET_TCP, 9, VIV_SOCK_FRESH, NULL);
    u32  reclaim_rel  = closes[1];                         // 1
    viv_socktab_ready_get(tab, 6, &e, &got);
    bool reclaim_cold = (got == NULL);
    u64  ep6b         = e.epoch;

    // One Spoor per CONNECTION. A dup's row shares the Spoor its source row
    // caches, holding a reference of its own; an install racing that share is
    // refused and the row shares instead; another connection -- another n, or
    // the same n under the other protocol -- never shares; an alias onto a
    // cached row of another connection releases that row's Spoor; and dropping
    // sharers keeps the Spoor for the one left.
    bool claimed7  = viv_socktab_claim(tab, 7, VIV_NET_TCP, 10, VIV_SOCK_CONNECTED, NULL);
    viv_socktab_ready_get(tab, 7, &e, NULL);
    bool inst7     = viv_socktab_ready_install(tab, 7, e.epoch, sp[2]);
    int  alias1    = viv_socktab_alias(tab, 7, 8);
    viv_socktab_ready_get(tab, 8, &e, &got);
    bool alias_shares = (got == sp[2]);
    int  ref_shared   = viv_ready_refs(sp[2]);             // 3: rows 7 and 8, ours
    spoor_clunk(got);
    int  alias2    = viv_socktab_alias(tab, 7, 12);        // uncached until asked
    viv_socktab_get(tab, 12, &e);                          // the epoch, no share
    bool inst12    = viv_socktab_ready_install(tab, 12, e.epoch, sp[3]);
    int  ref_sp3   = viv_ready_refs(sp[3]);                // 1: still the caller's
    viv_socktab_ready_get(tab, 12, NULL, &got);
    bool twelve_shares = (got == sp[2]);
    spoor_clunk(got);
    if (!inst12) spoor_clunk(sp[3]);                       // a refused offer stays ours
    bool claimed15 = viv_socktab_claim(tab, 15, VIV_NET_UDP, 10, VIV_SOCK_FRESH, NULL);
    viv_socktab_ready_get(tab, 15, &e, &got);
    bool udp_cold  = (got == NULL);
    bool inst15    = viv_socktab_ready_install(tab, 15, e.epoch, sp[7]);
    bool claimed16 = viv_socktab_claim(tab, 16, VIV_NET_TCP, 11, VIV_SOCK_CONNECTED, NULL);
    viv_socktab_ready_get(tab, 16, &e, &got);
    bool n11_cold  = (got == NULL);
    bool claimed14 = viv_socktab_claim(tab, 14, VIV_NET_TCP, 30, VIV_SOCK_CONNECTED, NULL);
    viv_socktab_ready_get(tab, 14, &e, NULL);
    bool inst14    = viv_socktab_ready_install(tab, 14, e.epoch, sp[6]);
    int  alias3    = viv_socktab_alias(tab, 7, 14);        // over tcp/30's cached row
    u32  alias_rel = closes[6];                            // 1: 14's old Spoor
    viv_socktab_drop(tab, 8);
    viv_socktab_drop(tab, 12);
    u32  sharers_kept = closes[2];                         // 0: row 7 still holds it
    int  ref_left     = viv_ready_refs(sp[2]);             // 1: row 7's alone

    // reset releases every cached Spoor and clears every row.
    bool inst6b     = viv_socktab_ready_install(tab, 6, ep6b, sp[4]);
    viv_socktab_reset(tab);
    u32  reset_rel2 = closes[2];                           // 1
    u32  reset_rel4 = closes[4];                           // 1
    u32  reset_rel7 = closes[7];                           // 1
    bool reset_bare = !viv_socktab_ready_get(tab, 6, NULL, NULL) &&
                      !viv_socktab_ready_get(tab, 7, NULL, NULL) &&
                      !viv_socktab_ready_get(tab, 8, NULL, NULL);

    // free releases what is still cached.
    bool claimed9 = viv_socktab_claim(tab, 9, VIV_NET_TCP, 11, VIV_SOCK_FRESH, NULL);
    viv_socktab_ready_get(tab, 9, &e, NULL);
    bool inst9    = viv_socktab_ready_install(tab, 9, e.epoch, sp[5]);
    viv_socktab_free(tab);

    TEST_ASSERT(!none_row && none_got, "no row: ready_get is false and hands out nothing");
    TEST_ASSERT(claimed5 && row5 && fresh5, "a fresh row exists and is uncached");
    TEST_ASSERT(inst5, "install onto the row's own epoch lands");
    TEST_EXPECT_EQ(ref_inst, 1, "the install TRANSFERRED the caller's reference (no bump)");
    TEST_ASSERT(got_sp0, "ready_get hands back the cached Spoor");
    TEST_EXPECT_EQ(ref_got, 2, "...with a NEW reference of the caller's own");
    TEST_EXPECT_EQ(ref_back, 1, "...which the caller's clunk returns");
    TEST_ASSERT(!refill, "a FILLED row refuses a second Spoor");
    TEST_EXPECT_EQ(ref_refused, 1, "...which stays the caller's, untouched");
    TEST_ASSERT(kept_sp0, "...and the row keeps its first Spoor");
    TEST_ASSERT(claimed6, "claim fd 6");
    TEST_ASSERT(!other_ep, "another row's epoch is refused");
    TEST_ASSERT(!later_ep, "an epoch the row never had is refused");
    TEST_ASSERT(!no_row, "an fd with no row is refused");
    TEST_ASSERT(!null_sp && !null_tab, "NULL Spoor / NULL table are refused");
    TEST_EXPECT_EQ(sp1_idle, 0u, "no refused install released the caller's Spoor");
    TEST_EXPECT_EQ(drop_closes, 1u, "drop RELEASES the cached Spoor");
    TEST_ASSERT(row5_gone, "...and the row");
    TEST_EXPECT_EQ(drop_again, 1u, "a second drop releases nothing more");
    TEST_ASSERT(inst6 && reclaim6, "cache fd 6, then re-claim the number");
    TEST_EXPECT_EQ(reclaim_rel, 1u, "replace-on-claim RELEASES the stale row's Spoor");
    TEST_ASSERT(reclaim_cold, "...and the new row starts uncached");
    TEST_ASSERT(claimed7 && inst7, "cache fd 7 (tcp/10)");
    TEST_EXPECT_EQ(alias1, 1, "alias 7 -> 8");
    TEST_ASSERT(alias_shares,
                "a dup's row SHARES its source's Spoor: one readiness fid per connection");
    TEST_EXPECT_EQ(ref_shared, 3, "...each row holding a reference, plus the caller's");
    TEST_EXPECT_EQ(alias2, 1, "alias 7 -> 12");
    TEST_ASSERT(!inst12, "an install for a connection another row caches is REFUSED");
    TEST_EXPECT_EQ(ref_sp3, 1, "...the offered Spoor stays the caller's");
    TEST_ASSERT(twelve_shares, "...and the row shares the cached one instead");
    TEST_ASSERT(claimed15 && udp_cold && inst15,
                "the same n under the OTHER protocol is another connection: not shared");
    TEST_ASSERT(claimed16 && n11_cold, "another n is another connection: not shared");
    TEST_ASSERT(claimed14 && inst14, "cache fd 14 (tcp/30)");
    TEST_EXPECT_EQ(alias3, 1, "alias 7 -> 14, over the cached row");
    TEST_EXPECT_EQ(alias_rel, 1u, "the replaced row's Spoor is RELEASED");
    TEST_EXPECT_EQ(sharers_kept, 0u, "dropping two sharers keeps the Spoor for the third");
    TEST_EXPECT_EQ(ref_left, 1, "...which holds the one reference left");
    TEST_ASSERT(inst6b, "cache fd 6 again");
    TEST_EXPECT_EQ(reset_rel2, 1u, "reset RELEASES tcp/10's Spoor with its last row");
    TEST_EXPECT_EQ(reset_rel4, 1u, "reset RELEASES fd 6's Spoor");
    TEST_EXPECT_EQ(reset_rel7, 1u, "reset RELEASES the udp/10 row's Spoor");
    TEST_ASSERT(reset_bare, "reset clears every row");
    TEST_ASSERT(claimed9 && inst9, "cache fd 9");
    for (u32 k = 0; k < 8; k++)
        TEST_EXPECT_EQ(closes[k], 1u, "every stub released EXACTLY once (free took fd 9's)");
}

// The cache on the Proc-level paths: fork (the child's rows start uncached and
// take no reference; the parent keeps its Spoor), exec's close-on-exec sweep (a
// cloexec socket's Spoor is released, a kept socket's is not), and exit (the
// rest goes with the fds, in the at-exit close -- not at reap, so a zombie pins
// no netd fid).
void test_vivarium_socktab_ready_release_paths(void) {
    struct Proc *parent = proc_alloc();
    struct Proc *child  = proc_alloc();
    TEST_ASSERT(parent != NULL && child != NULL, "proc_alloc x2");
    parent->phenotype = PHENO_LINUX;
    child->phenotype  = PHENO_LINUX;
    parent->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(parent->socktab != NULL, "socktab alloc");
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) parent->socktab->s[i].fd = -1;

    static u32 closes[2];
    closes[0] = closes[1] = 0;
    struct Spoor *kept = viv_ready_stub(&closes[0]);
    struct Spoor *cx   = viv_ready_stub(&closes[1]);

    hidx_t hk = handle_alloc(parent, KOBJ_THREAD, RIGHT_READ, NULL);
    hidx_t hc = handle_alloc(parent, KOBJ_THREAD, RIGHT_READ, NULL);
    handle_set_cloexec(parent, hc, true);
    struct viv_sock e;
    viv_socktab_claim(parent->socktab, (s32)hk, VIV_NET_TCP, 20, VIV_SOCK_CONNECTED, NULL);
    viv_socktab_ready_get(parent->socktab, (s32)hk, &e, NULL);
    bool inst_k = kept && viv_socktab_ready_install(parent->socktab, (s32)hk, e.epoch, kept);
    viv_socktab_claim(parent->socktab, (s32)hc, VIV_NET_TCP, 21, VIV_SOCK_CONNECTED, NULL);
    viv_socktab_ready_get(parent->socktab, (s32)hc, &e, NULL);
    bool inst_c = cx && viv_socktab_ready_install(parent->socktab, (s32)hc, e.epoch, cx);

    // FORK, the real three steps around the handle-table copy.
    struct viv_socktab_fork f = { .parent = NULL, .dst = NULL };
    int  prc = viv_socktab_fork_prepare(&f, parent);
    handle_table_copy_into_hooked(child, parent, viv_socktab_fork_snapshot, &f);
    viv_socktab_fork_finish(child, &f);
    struct viv_socktab *ct = __atomic_load_n(&child->socktab, __ATOMIC_ACQUIRE);
    struct Spoor *got = NULL;
    bool child_row  = ct && viv_socktab_ready_get(ct, (s32)hk, NULL, &got);
    bool child_cold = (got == NULL);
    spoor_clunk(got);
    int  kept_refs  = inst_k ? viv_ready_refs(kept) : -1;   // 1: the parent table's only
    viv_socktab_ready_get(parent->socktab, (s32)hk, NULL, &got);
    bool parent_warm = (got == kept);
    spoor_clunk(got);

    // EXEC's close-on-exec sweep, on the parent.
    viv_socktab_drop_cloexec(parent);
    u32  cx_swept  = closes[1];                            // 1
    u32  k_swept   = closes[0];                            // 0
    viv_socktab_ready_get(parent->socktab, (s32)hk, NULL, &got);
    bool k_warm    = (got == kept);
    spoor_clunk(got);

    // EXIT: the at-exit close releases the rest, before any reap.
    proc_close_handles_at_exit_for_test(parent);
    u32  k_exit    = closes[0];                            // 1
    bool rows_gone = !viv_socktab_ready_get(parent->socktab, (s32)hk, NULL, NULL);

    child->state  = PROC_STATE_ZOMBIE; proc_free(child);
    parent->state = PROC_STATE_ZOMBIE; proc_free(parent);
    u32  k_final   = closes[0];                            // still 1

    TEST_ASSERT(inst_k && inst_c, "cache a kept and a cloexec socket's Spoor");
    TEST_EXPECT_EQ(prc, 0, "fork prepare");
    TEST_ASSERT(child_row, "the child carries the socket's row");
    TEST_ASSERT(child_cold, "...UNCACHED: the parent's Spoor is never copied");
    TEST_EXPECT_EQ(kept_refs, 1, "...and the fork took no reference on it");
    TEST_ASSERT(parent_warm, "the parent's row keeps its Spoor");
    TEST_EXPECT_EQ(cx_swept, 1u, "exec's sweep RELEASES the cloexec socket's Spoor");
    TEST_EXPECT_EQ(k_swept, 0u, "...and not the kept socket's");
    TEST_ASSERT(k_warm, "...which stays cached");
    TEST_EXPECT_EQ(k_exit, 1u, "EXIT releases the cache with the fds, not at reap");
    TEST_ASSERT(rows_gone, "...and clears the rows");
    TEST_EXPECT_EQ(k_final, 1u, "the reap releases nothing twice");
}

// The getsockopt SHELL (not the pure decide): the F1 regression. The shell
// marshals two EL0-controlled addresses through the byte-wise uaccess helpers,
// which assume a validated user VA -- so it MUST reject a kernel-range address
// before touching memory. This drives the real shell through the T2
// dispatcher and proves the guard fires. (The SUCCESS path -- a valid user
// buffer receiving 0/4 -- needs a live EL0 mapping the kernel unit harness
// cannot stage; it is the curl-demo E2E's job, where verifyconnect reads a 0
// and the fetch completes.)
void test_vivarium_getsockopt_shell_guards_uaccess(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(p->socktab != NULL, "socktab alloc");

    hidx_t sockfd = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(sockfd >= 0, "a handle for the socket entry");
    viv_socktab_claim(p->socktab, (s32)sockfd, VIV_NET_TCP, 100, VIV_SOCK_FRESH, NULL);

    // A user-range address that PASSES sys_validate_user_buf (in range,
    // non-NULL) without needing to be mapped -- the validate is pure, and it
    // runs before any access. The kernel-range address is the first invalid
    // VA (== UACCESS_USER_VA_TOP), which validate rejects.
    const u64 user_ok = 0x40000ull;              // < USER_VA_TOP, non-NULL
    const u64 kern_va = 0x0000800000000000ull;    // == 1<<47 == USER_VA_TOP, the
                                                  // first rejected VA (the
                                                  // test_syscall.c F210 literal)

    // Control: the shell is REACHED and the socktab lookup works -- a LIVE fd
    // with no row is ENOTSOCK, a CLOSED number is EBADF (viv_sock_row splits
    // the two as Linux does; this control used the closed number for
    // ENOTSOCK until the socktab holotype's F5 split them). Both return
    // before any uaccess.
    hidx_t plain = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ | RIGHT_TRANSFER, p);
    s64 r_notsock = viv_getsockopt_for_test(p, (u64)plain, 1, 4, user_ok, user_ok);
    s64 r_badf    = viv_getsockopt_for_test(p, (u64)(sockfd + 70), 1, 4,
                                            user_ok, user_ok);
    // F1 leg A: a kernel-range optlen_va is rejected -- the FIRST validate.
    s64 r_klen = viv_getsockopt_for_test(p, (u64)sockfd, 1, 4, user_ok, kern_va);
    // F1 leg B: a kernel-range optval_va is rejected EFAULT. NOTE (R2-F3):
    // this leg does NOT isolate the SECOND validate -- with optlen_va unmapped,
    // a mutant that deletes the optval validate would still EFAULT at the
    // optlen LOAD's fault fixup, so the EFAULT merely moves. The discriminating
    // construction (readable optlen + kernel optval, so control reaches the
    // optval store) needs a live EL0 mapping the kthread harness cannot stage
    // -- it is the E2E's job. What this asserts truthfully: a kernel optval
    // never reaches an unguarded store (EFAULT, not a write or a crash).
    s64 r_kval = viv_getsockopt_for_test(p, (u64)sockfd, 1, 4, kern_va, user_ok);
    // A DECLINED option still declines cleanly (SO_REUSEADDR=2, not SO_ERROR)
    // -- proves the guard did not swallow the domain check.
    s64 r_decline = viv_getsockopt_for_test(p, (u64)sockfd, 1, 2, user_ok, user_ok);

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(plain >= 0, "control precondition: a live non-socket fd");
    TEST_EXPECT_EQ(r_notsock, -(s64)T_E_NOTSOCK,
                   "control: getsockopt on a live non-socket fd is ENOTSOCK -- the "
                   "shell is reached and the lookup works");
    TEST_EXPECT_EQ(r_badf, -(s64)T_E_BADF,
                   "control: getsockopt on a CLOSED fd number is EBADF (the Linux split)");
    TEST_EXPECT_EQ(r_klen, -(s64)T_E_FAULT,
                   "F1: a kernel-range optlen_va is rejected EFAULT before any "
                   "uaccess -- pre-fix this reached uaccess on a kernel VA");
    TEST_EXPECT_EQ(r_kval, -(s64)T_E_FAULT,
                   "F1: a kernel-range optval_va never reaches an unguarded "
                   "store -- EFAULT, not a write (see leg-B note on isolation)");
    TEST_EXPECT_EQ(r_decline, -(s64)T_E_NOSYS,
                   "a non-SO_ERROR option still declines ENOSYS -- the guard did "
                   "not disturb the domain screen");
}

// 6b ground-truth: reproduce the fd-reuse MISROUTE the exec sweep prevents, end
// to end, through the REAL handle_alloc / handle_close_on_exec the exec path
// runs -- not just the drop function in isolation. exec_drops_cloexec_sockets
// above drives viv_socktab_drop_cloexec directly on hand-placed entries and
// proves it drops the right ones; this proves the CONSEQUENCE the drop exists
// for, by running the exact sequence sys_execve_core runs at its sweep site
// (viv_socktab_drop_cloexec THEN handle_close_on_exec) and asking what a
// post-exec socket() then sees through viv_socktab_get.
//
// The geometry a fresh-fork phenotype child actually has is clean: the socktab
// starts NULL (it is never copied at fork; freed only at proc_free), so the
// child's first socket() lands at socktab slot 0. The misroute, concretely: a
// cloexec TCP socket at fd F, execve, then a fresh UDP socket that handle_alloc
// hands the SAME F (the lowest free fd once the cloexec close frees it). WITHOUT
// the sweep the stale TCP entry survives at slot 0 and SHADOWS the fresh UDP
// entry that claim() is forced into slot 1, so viv_socktab_get(F) returns the
// STALE TCP connection -- connect would dial /net/tcp/<n> for a number netd has
// freed. WITH the sweep, slot 0 is cleared first, the fresh UDP entry claims it,
// and find(F) returns UDP -- the correct one. Two Procs, identical up to the ONE
// sweep line, so the observed delta is the sweep and nothing else.
//
// This is the runtime proof the guest different-proto probe was reaching for,
// deterministic here because the socktab geometry is controlled rather than
// inherited from a probe's prior socket history. It does NOT exercise the
// sys_execve_core call site itself (it invokes the sweep helper directly), so it
// is not the literal "delete line 8455 and watch a test go red" guard; it is the
// proof that the sweep is load-bearing and that a real cloexec-exec+socket in a
// fresh-fork child does surface the stale entry the fix removes.
//
// RE-AIMED at the Design D audit close (F2, 2026-09-01). viv_socktab_claim now
// REPLACES any row already keyed on its fd, so the original control -- "without
// the sweep, a fresh UDP socket() on the reused number reads the stale TCP
// row" -- asserted a misroute that no longer exists: the bug arm went UDP for
// the new reason and the assertion went red (the #240 shape: a new guard
// hollows an old test of the same negative). What the sweep still UNIQUELY
// prevents is the fd number recycled to a NON-socket: an open() takes the
// freed number, no claim ever runs, and every socket arm in the dispatcher
// looks the table up by number (ENOTSOCK on a miss) -- so a connect() on that
// FILE fd would find the stale TCP row and dial /net/tcp/<n>. The control now
// recycles the number as a plain handle first (the sweep's job: bug arm sees
// the stale TCP row, fix arm sees no row), THEN claims a UDP socket on it (the
// F2 witness through the real handle_alloc geometry: BOTH arms read UDP, the
// bug arm because replace-on-claim evicted the stale row). Two negatives, each
// with its positive one variable away.
void test_vivarium_exec_sweep_prevents_fd_reuse_misroute(void) {
    // ---- ARM 1: WITH the sweep (the fix). ----
    struct Proc *pf = proc_alloc();
    TEST_ASSERT(pf != NULL, "proc_alloc (fix arm)");
    pf->phenotype = PHENO_LINUX;
    pf->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(pf->socktab != NULL, "socktab alloc (fix arm)");

    hidx_t f_a = handle_alloc(pf, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(f_a >= 0, "socket_A handle (fix arm)");
    viv_socktab_claim(pf->socktab, (s32)f_a, VIV_NET_TCP, 100, VIV_SOCK_FRESH, NULL);
    handle_set_cloexec(pf, f_a, true);

    // the exec sweep, exactly as sys_execve_core orders it (syscall.c:8455 then
    // :8467): drop the cloexec entries while the fds are still open, THEN close.
    viv_socktab_drop_cloexec(pf);
    handle_close_on_exec(pf);            // frees f_a

    // The post-exec image's first fd-creating call is an open(): it is handed
    // the freed number and claims NOTHING -- the case only the sweep covers.
    hidx_t f_b = handle_alloc(pf, KOBJ_THREAD, RIGHT_READ, NULL);
    bool fix_reused = (f_b == f_a);
    struct viv_sock ef;
    int fix_file_proto = viv_socktab_get(pf->socktab, (s32)f_b, &ef) ? (int)ef.proto : -1;
    // Then a socket() claim on the same number (the replace-on-claim witness).
    viv_socktab_claim(pf->socktab, (s32)f_b, VIV_NET_UDP, 200, VIV_SOCK_FRESH, NULL);
    int fix_sock_proto = viv_socktab_get(pf->socktab, (s32)f_b, &ef) ? (int)ef.proto : -1;

    pf->state = PROC_STATE_ZOMBIE;
    proc_free(pf);

    // ---- ARM 2: WITHOUT the sweep (the bug -- the deleted-8455 world). ----
    // Identical to ARM 1 but for the single missing viv_socktab_drop_cloexec.
    struct Proc *pb = proc_alloc();
    TEST_ASSERT(pb != NULL, "proc_alloc (bug arm)");
    pb->phenotype = PHENO_LINUX;
    pb->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(pb->socktab != NULL, "socktab alloc (bug arm)");

    hidx_t b_a = handle_alloc(pb, KOBJ_THREAD, RIGHT_READ, NULL);
    TEST_ASSERT(b_a >= 0, "socket_A handle (bug arm)");
    viv_socktab_claim(pb->socktab, (s32)b_a, VIV_NET_TCP, 100, VIV_SOCK_FRESH, NULL);
    handle_set_cloexec(pb, b_a, true);

    // NO viv_socktab_drop_cloexec here -- this arm IS the missing-call world.
    handle_close_on_exec(pb);            // frees b_a but leaves its stale entry

    hidx_t b_b = handle_alloc(pb, KOBJ_THREAD, RIGHT_READ, NULL);
    bool bug_reused = (b_b == b_a);
    struct viv_sock eb;
    int bug_file_proto = viv_socktab_get(pb->socktab, (s32)b_b, &eb) ? (int)eb.proto : -1;
    viv_socktab_claim(pb->socktab, (s32)b_b, VIV_NET_UDP, 200, VIV_SOCK_FRESH, NULL);
    int bug_sock_proto = viv_socktab_get(pb->socktab, (s32)b_b, &eb) ? (int)eb.proto : -1;

    pb->state = PROC_STATE_ZOMBIE;
    proc_free(pb);

    // ---- assert after teardown (TEST_ASSERT returns; proc_free freed both). ----
    TEST_ASSERT(fix_reused,
                "control: the post-exec open() reuses the cloexec-freed fd (fix arm)");
    TEST_ASSERT(bug_reused,
                "control: the post-exec open() reuses the cloexec-freed fd (bug arm)");
    TEST_EXPECT_EQ(fix_file_proto, -1,
                   "WITH the sweep: the recycled FILE fd has no socktab row");
    TEST_EXPECT_EQ(bug_file_proto, (int)VIV_NET_TCP,
                   "WITHOUT the sweep: the STALE tcp row shadows the recycled FILE fd -- "
                   "a connect() on it would dial /net/tcp/<n>; the misroute only the "
                   "exec sweep prevents");
    TEST_EXPECT_EQ(fix_sock_proto, (int)VIV_NET_UDP,
                   "WITH the sweep: a socket() on the number reads its own FRESH udp row");
    TEST_EXPECT_EQ(bug_sock_proto, (int)VIV_NET_UDP,
                   "WITHOUT the sweep: a socket() on the number ALSO reads udp -- "
                   "replace-on-claim (Design D audit F2) evicted the stale row");
}

// =============================================================================
// #50: the path-mutation family decides (VIVARIUM.md section 6.24). Pure
// domain tests; the kernel-core semantics live in test_stalk.c (fixture) +
// test_dev9p.c (loopback errno legs).
// =============================================================================

void test_vivarium_openat_create_domain(void) {
    u32 omode = 0, perm = 0;
    bool cx = false;
    const u64 FDCWD_SX = 0xFFFFFFFFFFFFFF9Cull;   // sign-extended -100
    const u64 FDCWD_ZX = 0x00000000FFFFFF9Cull;   // zero-extended -100

    // The served shape git issues constantly: O_CREAT|O_WRONLY|O_TRUNC 0644.
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 01 | 01000,
                                              0644, &omode, &perm, &cx)
                    == VIV_TRANSLATED,
                "O_CREAT|O_WRONLY|O_TRUNC is served");
    TEST_EXPECT_EQ((u64)omode, (u64)(1u | 0x10u), "OWRITE|OTRUNC");
    TEST_EXPECT_EQ((u64)perm, (u64)0644, "mode passes as the low-9 perm");

    // O_EXCL maps to the OEXCL omode bit (the lockfile shape:
    // O_CREAT|O_EXCL|O_WRONLY 0600). Both AT_FDCWD encodings are one point.
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_ZX, 0100 | 0200 | 01,
                                              0600, &omode, &perm, &cx)
                    == VIV_TRANSLATED,
                "the lockfile shape is served (zero-extended AT_FDCWD)");
    TEST_ASSERT((omode & SYS_WALK_OPEN_OEXCL) != 0, "O_EXCL -> OEXCL");

    // O_CLOEXEC reports through the third output, as the plain row.
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 01 | 02000000,
                                              0644, &omode, &perm, &cx)
                    == VIV_TRANSLATED && cx,
                "O_CLOEXEC reported for the shell to apply post-open");

    // Declines: a real dirfd (handle state, 6.20 Correction 2); a mode with
    // setuid bits (a silent strip would record less restrictive metadata);
    // accmode 3 (Linux EINVAL); an O_PATH bit that leaked past the shell's
    // routing (defensive: the admitted set excludes it). (O_APPEND MOVED to the
    // admitted set at the git 6.27 arm -- asserted just below.)
    TEST_ASSERT(vivarium_openat_create_decide(3, 0100 | 01, 0644,
                                              &omode, &perm, &cx) == VIV_FORWARD,
                "a real dirfd declines");
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 01, 04644,
                                              &omode, &perm, &cx) == VIV_FORWARD,
                "setuid mode bits decline (never silently stripped)");
    // O_CREAT|O_WRONLY|O_APPEND: the git 6.27 arm -- a fresh reflog is exactly
    // this shape (git's first ref update creates + appends .git/logs/HEAD), so
    // it is ADMITTED and sets the OAPPEND omode bit (was a V-2b decline before).
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 01 | 02000,
                                              0644, &omode, &perm, &cx) == VIV_TRANSLATED,
                "O_CREAT|O_WRONLY|O_APPEND is admitted (git 6.27)");
    TEST_EXPECT_EQ((u64)omode, (u64)(1u | SYS_WALK_OPEN_OAPPEND),
                   "O_CREAT|O_APPEND -> OWRITE|OAPPEND omode");
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 03, 0644,
                                              &omode, &perm, &cx) == VIV_FORWARD,
                "accmode 3 declines");
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 010000000 | 01,
                                              0644, &omode, &perm, &cx) == VIV_FORWARD,
                "O_PATH in the flag word declines here (the shell routes it away)");
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 01, 0644,
                                              NULL, &perm, &cx) == VIV_FORWARD,
                "NULL output fails toward the supervisor");

    // The file-TYPE field is masked, not refused. busybox `tar` passes
    // `file_header->mode` unnarrowed, so a regular file arrives as
    // S_IFREG|0644 -- which the pre-mask gate refused, failing every
    // extraction with ENOSYS ("tar: can't open ...: Function not implemented").
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 01 | 01000,
                                              0100644, &omode, &perm, &cx)
                    == VIV_TRANSLATED,
                "S_IFREG in the mode is masked, not refused (busybox tar)");
    TEST_EXPECT_EQ((u64)perm, (u64)0644, "S_IFREG masked off; low-9 survives");

    // The mask must not reach the 07000 field. Same S_IFREG, setuid added:
    // still declines. (Without this the mask could be written as `& 0777`,
    // which would silently strip setuid instead of refusing it.)
    TEST_ASSERT(vivarium_openat_create_decide(FDCWD_SX, 0100 | 01, 0104644,
                                              &omode, &perm, &cx) == VIV_FORWARD,
                "S_IFREG|setuid still declines -- the mask spares 07000");
}

void test_vivarium_mkdirat_domain(void) {
    u32 perm = 0;
    const u64 FDCWD_SX = 0xFFFFFFFFFFFFFF9Cull;

    TEST_ASSERT(vivarium_mkdirat_decide(FDCWD_SX, 0755, &perm) == VIV_TRANSLATED,
                "mkdirat(AT_FDCWD, 0755) is served");
    TEST_EXPECT_EQ((u64)perm, (u64)(SYS_WALK_CREATE_DMDIR | 0755u),
                   "perm = mode | DMDIR");
    TEST_ASSERT(vivarium_mkdirat_decide(FDCWD_SX, 02755, &perm) == VIV_FORWARD,
                "a setgid dir mode declines (git core.sharedRepository shape)");
    TEST_ASSERT(vivarium_mkdirat_decide(5, 0755, &perm) == VIV_FORWARD,
                "a real dirfd declines");
    TEST_ASSERT(vivarium_mkdirat_decide(FDCWD_SX, 0755, NULL) == VIV_FORWARD,
                "NULL output fails toward the supervisor");

    // The tar shape: busybox selects its directory branch on S_IFMT and then
    // passes the mode word unnarrowed, so mkdir arrives as S_IFDIR|0755. The
    // pre-mask gate refused it -- "tar: can't make dir X: Function not
    // implemented" -- which is the whole reason `tar -x` could not extract.
    TEST_ASSERT(vivarium_mkdirat_decide(FDCWD_SX, 040755, &perm) == VIV_TRANSLATED,
                "S_IFDIR in the mode is masked, not refused (busybox tar)");
    TEST_EXPECT_EQ((u64)perm, (u64)(SYS_WALK_CREATE_DMDIR | 0755u),
                   "S_IFDIR masked off; perm = low-9 | DMDIR");

    // The mask spares 07000: the same S_IFDIR with setgid still declines, so
    // git's core.sharedRepository shape keeps its census-visible refusal.
    TEST_ASSERT(vivarium_mkdirat_decide(FDCWD_SX, 042755, &perm) == VIV_FORWARD,
                "S_IFDIR|setgid still declines -- the mask spares 07000");

    // Sticky is the third 07000 bit and was the only one left to inference.
    // It is worth pinning explicitly because S_IFDIR|01777 is the `/tmp` entry
    // every real rootfs tarball carries -- i.e. the exact shape a tar-extract
    // of a distro image still declines on. Pinned, that residue is documented
    // behaviour rather than a surprise the next extraction discovers.
    TEST_ASSERT(vivarium_mkdirat_decide(FDCWD_SX, 041777, &perm) == VIV_FORWARD,
                "S_IFDIR|sticky (the rootfs /tmp shape) still declines");
}

void test_vivarium_unlinkat_domain(void) {
    u32 tf = 0xdeadbeefu;
    const u64 FDCWD_SX = 0xFFFFFFFFFFFFFF9Cull;

    TEST_ASSERT(vivarium_unlinkat_decide(FDCWD_SX, 0, &tf) == VIV_TRANSLATED,
                "unlinkat(file) is served");
    TEST_EXPECT_EQ((u64)tf, (u64)0, "flags 0 -> SYS_UNLINK 0");
    TEST_ASSERT(vivarium_unlinkat_decide(FDCWD_SX, 0x200, &tf) == VIV_TRANSLATED,
                "AT_REMOVEDIR is served");
    TEST_EXPECT_EQ((u64)tf, (u64)SYS_UNLINK_REMOVEDIR,
                   "AT_REMOVEDIR -> SYS_UNLINK_REMOVEDIR");
    TEST_ASSERT(vivarium_unlinkat_decide(FDCWD_SX, 0x400, &tf) == VIV_FORWARD,
                "AT_SYMLINK_FOLLOW declines");
    TEST_ASSERT(vivarium_unlinkat_decide(7, 0, &tf) == VIV_FORWARD,
                "a real dirfd declines");
}

void test_vivarium_renameat_domain(void) {
    const u64 FDCWD_SX = 0xFFFFFFFFFFFFFF9Cull;
    const u64 FDCWD_ZX = 0x00000000FFFFFF9Cull;

    TEST_ASSERT(vivarium_renameat_decide(FDCWD_SX, FDCWD_ZX, 0) == VIV_TRANSLATED,
                "renameat(AT_FDCWD, AT_FDCWD) is served (mixed encodings)");
    TEST_ASSERT(vivarium_renameat_decide(FDCWD_SX, FDCWD_SX, 1) == VIV_FORWARD,
                "renameat2 RENAME_NOREPLACE declines (census-visible)");
    TEST_ASSERT(vivarium_renameat_decide(3, FDCWD_SX, 0) == VIV_FORWARD,
                "a real old dirfd declines");
    TEST_ASSERT(vivarium_renameat_decide(FDCWD_SX, 3, 0) == VIV_FORWARD,
                "a real new dirfd declines");
}

// =============================================================================
// The getdents64 chunk: the 9P-dirent -> linux_dirent64 re-encode, pinned as
// a PURE byte transform (the format row a real busybox `ls` stands on; the
// E2E witnesses the whole shell, this pins the layout math).
// =============================================================================

// Append one 9P2000.L dirent (qid.type/qid.path + cookie + d_type + name) at
// *pos; qid.version is zeroed (the encode never reads it).
static void gd_put(u8 *b, u64 *pos, u8 qtype, u64 qpath, u64 cookie,
                   u8 dtype, const char *name) {
    u64 p = *pos;
    u32 nlen = 0; while (name[nlen]) nlen++;
    b[p] = qtype;
    for (int i = 0; i < 4; i++) b[p + 1 + i] = 0;
    for (int i = 0; i < 8; i++) b[p + 5 + i]  = (u8)(qpath  >> (8 * i));
    for (int i = 0; i < 8; i++) b[p + 13 + i] = (u8)(cookie >> (8 * i));
    b[p + 21] = dtype;
    b[p + 22] = (u8)(nlen & 0xFF);
    b[p + 23] = (u8)(nlen >> 8);
    for (u32 i = 0; i < nlen; i++) b[p + 24 + i] = (u8)name[i];
    *pos = p + 24 + nlen;
}

static u64 gd_rd64(const u8 *b) {
    u64 v = 0;
    for (int i = 0; i < 8; i++) v |= (u64)b[i] << (8 * i);
    return v;
}

void test_vivarium_dirent64_encode(void) {
    u8 src[256]; u64 sl = 0;
    // "notes" (5 chars) exercises the WORST alignment case (align8(20+5)=32,
    // pad 7); "a" the short case. qid.path values are distinct sentinels.
    gd_put(src, &sl, 0x00, 0x1111, 101, 8 /*DT_REG*/, "notes");
    gd_put(src, &sl, 0x80, 0x2222, 102, 4 /*DT_DIR*/, "a");

    u8 dst[128]; u64 ck = 0;
    u64 n = viv_dirent64_encode_run(src, sl, dst, sizeof(dst), &ck);
    // reclen("notes") = align8(19+5+1) = 32; reclen("a") = align8(19+1+1) = 24.
    TEST_EXPECT_EQ(n, (u64)(32 + 24), "two records, aligned sizes");
    TEST_EXPECT_EQ(ck, (u64)102, "last cookie = the second entry's");
    TEST_EXPECT_EQ(gd_rd64(dst + 0), (u64)0x1111, "d_ino <- qid.path");
    TEST_EXPECT_EQ(gd_rd64(dst + 8), (u64)101, "d_off <- the entry's cookie");
    TEST_EXPECT_EQ((u64)(dst[16] | (dst[17] << 8)), (u64)32, "d_reclen");
    TEST_EXPECT_EQ((u64)dst[18], (u64)8, "d_type passes through");
    TEST_ASSERT(dst[19] == 'n' && dst[23] == 's' && dst[24] == '\0',
                "d_name + NUL");
    TEST_ASSERT(dst[25] == 0 && dst[31] == 0, "alignment pad is zeroed");
    TEST_EXPECT_EQ(gd_rd64(dst + 32), (u64)0x2222, "second record follows");
    TEST_EXPECT_EQ((u64)dst[32 + 18], (u64)4, "second d_type (DT_DIR)");

    // Partial fit: room for record 1 only -> stops there, cookie anchors the
    // resume at the FIRST UNCONSUMED entry (the caller commits the cursor to
    // exactly this, so nothing is skipped and nothing re-delivered).
    ck = 0;
    n = viv_dirent64_encode_run(src, sl, dst, 40, &ck);
    TEST_EXPECT_EQ(n, (u64)32, "partial fit emits whole records only");
    TEST_EXPECT_EQ(ck, (u64)101, "partial-fit cookie = last EMITTED entry's");

    // First record does not fit -> 0 emitted (the shell's EINVAL row).
    n = viv_dirent64_encode_run(src, sl, dst, 31, &ck);
    TEST_EXPECT_EQ(n, (u64)0, "no room for one record emits nothing");

    // A truncated source tail is not emitted (the run guard's twin).
    n = viv_dirent64_encode_run(src, sl - 1, dst, sizeof(dst), &ck);
    TEST_EXPECT_EQ(n, (u64)32, "a truncated trailing source entry is dropped");
    TEST_EXPECT_EQ(ck, (u64)101, "its cookie is not consumed");
}

// getdents64 holotype F1 [P0]: the shell must validate the user `dirp` BEFORE
// any store -- the copy-out writes via uaccess_store_u8, whose fault fixup does
// NOT engage for a kernel-half VA, so an unprivileged phenotype passing a
// kernel dirp would extinct the kernel (or, at a writable kernel VA, corrupt
// it). Driven through the REAL arm (viv_getdents64_for_test -> viv_tier2), the
// same shape as the getsockopt uaccess-guard test. The guard runs before the
// fd lookup, so this needs no live directory -- the FAULT is the buffer check.
void test_vivarium_getdents64_guards_uaccess(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;

    // Same VAs as the getsockopt guard test: user_ok passes the pure validate
    // (in range, non-NULL, need not be mapped); kern_va is the first rejected
    // VA (== UACCESS_USER_VA_TOP).
    const u64 user_ok = 0x40000ull;
    const u64 kern_va = 0x0000800000000000ull;

    // F1: a kernel-range dirp is rejected -T_E_FAULT because the buffer guard
    // runs BEFORE the fd lookup. Fails-without-fix (MEASURED, guard disabled):
    // pre-fix the arm reaches the lookup with this unhandled fd 3 and returns
    // -T_E_BADF, so this EFAULT assertion fails cleanly (the harness survives --
    // the destructive store-path extinction needs a VALID directory fd, which
    // the kthread harness cannot stage; the viv-run E2E's live `ls` covers it).
    // So this leg pins the guard's PRESENCE and its position-before-lookup; the
    // control below confirms a user-ok buffer passes the guard to the lookup.
    s64 r_fault = viv_getdents64_for_test(p, 3, kern_va, 4096);
    TEST_EXPECT_EQ(r_fault, -(s64)T_E_FAULT,
                   "kernel-range dirp rejected EFAULT before the fd lookup");

    // Control: a user_ok dirp with a nonexistent fd reaches the lookup and
    // answers EBADF -- proving the EFAULT above came from the BUFFER guard
    // (validation passed for user_ok) and the arm is genuinely reached.
    s64 r_badf = viv_getdents64_for_test(p, 3, user_ok, 4096);
    TEST_EXPECT_EQ(r_badf, -(s64)T_E_BADF,
                   "a user-ok dirp with a bad fd reaches the lookup (EBADF)");

    // Ordering: count==0 is EINVAL, decided before the buffer guard -- a
    // kern_va dirp with count 0 still answers EINVAL, not EFAULT.
    s64 r_zero = viv_getdents64_for_test(p, 3, kern_va, 0);
    TEST_EXPECT_EQ(r_zero, -(s64)T_E_INVAL, "count==0 is EINVAL before the guard");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// A Dev that counts what it is asked: a vector is one read or one write of it however
// many entries there are. It stands in for a peer thread too, which changes the
// vector, or ends the Proc, while the call is inside the Dev.
#define VC_CALLS 6u
static struct {
    u32  calls;
    long len[VC_CALLS];
    u8   first[VC_CALLS], last[VC_CALLS], head[16];
    u64  moved;              // the stream's position: what a read's bytes say
    s64  off[VC_CALLS];      // the offset each call was asked at
    long take;               // != 0: each call moves so many at most
    u64  size;               // != 0: a read ends there
    bool stored;             // what the Dev says of its files (Dev.stored)
    u32  fail_at;            // this call answers EIO (1: the first)
    u64  poke_va, poke;      // != 0: the first call stores `poke` there
    bool kill;               // the first call dooms the caller's Proc
} g_vc;

static u8 vc_byte(u64 q) { return (u8)(q ^ (q >> 8) ^ (q >> 16)); }

static long vc_io(u8 *in, const u8 *out, long n, s64 off) {
    u32 k = g_vc.calls++;
    if (k == 0 && g_vc.poke_va)
        (void)uaccess_copy_out(g_vc.poke_va, &g_vc.poke, sizeof(g_vc.poke));
    if (k == 0 && g_vc.kill) current_thread()->proc->group_exit_msg = "vector";
    if (k < VC_CALLS) g_vc.off[k] = off;
    if (g_vc.fail_at == k + 1u) return -T_E_IO;
    if (g_vc.take && n > g_vc.take) n = g_vc.take;
    if (in && g_vc.size && (u64)n > g_vc.size - g_vc.moved) n = (long)(g_vc.size - g_vc.moved);
    for (long i = 0; in && i < n; i++) in[i] = vc_byte(g_vc.moved + (u64)i);
    const u8 *b = in ? in : out;
    if (k < VC_CALLS && n > 0) {
        g_vc.len[k]   = n;
        g_vc.first[k] = b[0];
        g_vc.last[k]  = b[n - 1];
    }
    for (long i = 0; k == 0 && i < n && i < (long)sizeof(g_vc.head); i++) g_vc.head[i] = b[i];
    g_vc.moved += (u64)n;
    return n;
}
static long vc_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c;
    return vc_io((u8 *)buf, NULL, n, off);
}
static long vc_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)c;
    return vc_io(NULL, (const u8 *)buf, n, off);
}
static bool vc_stored(struct Spoor *c) { (void)c; return g_vc.stored; }
static struct Dev g_vc_dev = { .dc = 'v', .name = "vec", .read = vc_read, .write = vc_write,
                               .seekable = true, .stored = vc_stored };

static void vc_reset(void) {
    for (size_t i = 0; i < sizeof(g_vc); i++) ((u8 *)&g_vc)[i] = 0;
}

static hidx_t vc_open(struct Proc *p, u8 type, rights_t rights, u32 flag) {
    struct Spoor *c = spoor_alloc(&g_vc_dev);
    if (!c) return -1;
    c->qid.type = type;
    c->flag |= flag;
    hidx_t h = handle_alloc(p, KOBJ_SPOOR, rights, c);
    if (h < 0) spoor_clunk(c);
    return h;
}

// N-5 F1: the iovec ARRAY's own span is checked before any copy_in of it, in both
// twins. The uaccess fixup recovers ONLY a user-half fault, so an unvalidated
// kernel-range iov_va ended the kernel (an unprivileged DoS, the getdents64 P0
// class on the array read), and without the check this test does not fail but
// extinct: the count>=1 kern_va legs reach copy_in at 2^47. Before the vector comes
// the descriptor, as on Linux: a bad one is EBADF whatever the vector is.
void test_vivarium_readv_writev_guard_iovec_array(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    vc_reset();
    const u64 fd  = (u64)vc_open(p, QTFILE, RIGHT_READ | RIGHT_WRITE, 0);
    const u64 nav = (u64)vc_open(p, QTFILE, RIGHT_READ | RIGHT_WRITE, CWALKONLY);   // O_PATH
    const u64 rd  = (u64)vc_open(p, QTFILE, RIGHT_READ, 0);
    const u64 wronly = (u64)vc_open(p, QTFILE, RIGHT_WRITE, 0);

    // user_ok passes the range check and need not be mapped: here it is not, so its
    // copy_in faults and lands in the fixup. kern_va is the first rejected address
    // (== UACCESS_USER_VA_TOP).
    const u64 user_ok = 0x40000ull;
    const u64 kern_va = 0x0000800000000000ull;
    const u64 closed  = 60;
    s64 r[2][10];
    for (u32 w = 0; w < 2; w++) {
        s64 (*io)(struct Proc *, u64, u64, u64) = w ? viv_writev_for_test : viv_readv_for_test;
        r[w][0] = io(p, fd, kern_va, 1);
        r[w][1] = io(p, fd, user_ok, 1);
        r[w][2] = io(p, fd, kern_va, 0);
        r[w][3] = io(p, fd, user_ok, VIV_UIO_MAXIOV + 1u);
        r[w][4] = io(p, closed, kern_va, 1);
        r[w][5] = io(p, closed, user_ok, VIV_UIO_MAXIOV + 1u);
        r[w][6] = io(p, closed, 0, 0);
        r[w][7] = io(p, w ? rd : wronly, kern_va, 1);
        r[w][8] = io(p, nav, 0, 0);
        r[w][9] = io(p, nav, kern_va, 1);
    }
    const u32 calls = g_vc.calls;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT((s64)fd >= 0 && (s64)nav >= 0 && (s64)rd >= 0 && (s64)wronly >= 0, "four files");
    for (u32 w = 0; w < 2; w++) {
        TEST_EXPECT_EQ(r[w][0], -(s64)T_E_FAULT, "a kernel-range array, before any copy_in");
        TEST_EXPECT_EQ(r[w][1], -(s64)T_E_FAULT, "an unmapped one, at its copy_in");
        TEST_EXPECT_EQ(r[w][2], 0, "with no entries the array is not looked at");
        TEST_EXPECT_EQ(r[w][3], -(s64)T_E_INVAL, "one entry too many");
        TEST_EXPECT_EQ(r[w][4], -(s64)T_E_BADF, "a closed number comes before a bad array");
        TEST_EXPECT_EQ(r[w][5], -(s64)T_E_BADF, "and before a bad count");
        TEST_EXPECT_EQ(r[w][6], -(s64)T_E_BADF, "and with no entries at all");
        TEST_EXPECT_EQ(r[w][7], -(s64)T_E_BADF, "so does a file not open for it");
        TEST_EXPECT_EQ(r[w][8], -(s64)T_E_BADF, "and one open for its name alone");
        TEST_EXPECT_EQ(r[w][9], -(s64)T_E_BADF, "that too before a bad array");
    }
    TEST_EXPECT_EQ(calls, 0u, "none of it reached the file");
}

// The rest needs a vector that can be read, so it runs on a thread of a Linux Proc
// with pages of its own. First page: the array at 0, small buffers from 0x400 on.
// Behind it VT_AREA bytes, which the long vectors take as two entries, the second
// half first: {area + 50K, 100K}, {area, 50K}, so that a step of SYS_RW_MAX ends
// 28K into the second entry. `fd` is a file, `conv` a conversation, whose steps hold
// one datagram.
#define VT_K     1024ull
#define VT_AREA  (150u * VT_K)
#define VT_STEP  ((s64)SYS_RW_MAX)
#define VT_CONV  ((s64)P9_DATA_ADDR_LEN + P9_DATAGRAM_MAX + 1)
#define VT_GOES_ON  ((s64)(P9_DATA_ASK | P9_DATA_REST))
enum { VT_GATHER, VT_SCATTER, VT_WLONG, VT_RLONG, VT_WPIECES, VT_RPIECES, VT_RONCE, VT_CWLONG,
       VT_CRLONG, VT_LATE_EIO, VT_EIO, VT_WSHRUNK, VT_RSHRUNK, VT_TSHRUNK, VT_CRSHRUNK, VT_RNOWHERE,
       VT_WMOVED, VT_DOOMED, VT_EMPTY, VT_KBASE, VT_PIPE, VT_LEGS };
static struct {
    struct Proc  *p;
    u64           va, fd, conv, pipe_rd;
    volatile u32  done;
    volatile bool exited;
    s64           rc[VT_LEGS];
    u32           calls[VT_LEGS];
    long          len[VT_LEGS][VC_CALLS];
    s64           off[VT_LEGS][VC_CALLS];
    s64           moved[VT_LEGS];       // how far the call took the file's cursor
    u8            first[VT_LEGS][VC_CALLS], last[VT_LEGS][VC_CALLS], head[8];
    u8            seen[VT_LEGS][8];     // of the small buffers, or of the area
    bool          filled;
} g_vt;
static u8 g_vt_kernel[64];              // what no entry may name

static void vt_vec(u32 i, u64 base, u64 len) {
    struct viv_linux_iovec e = { .base = base, .len = len };
    if (uaccess_copy_out(g_vt.va + i * sizeof(e), &e, sizeof(e)) != 0) g_vt.filled = false;
}
static void vt_long_vec(void) {
    const u64 area = g_vt.va + PAGE_SIZE;
    vt_vec(0, area + 50 * VT_K, 100 * VT_K);
    vt_vec(1, area, 50 * VT_K);
}
static s64 vt_cursor(u64 fd) {
    struct Handle h;
    if (handle_get(g_vt.p, (hidx_t)fd, &h) < 0) return -1;
    s64 at = ((struct Spoor *)h.obj)->offset;
    handle_put(&h);
    return at;
}
static void vt_saw(u32 leg, u64 fd, s64 rc, s64 at) {
    g_vt.rc[leg]    = rc;
    g_vt.moved[leg] = vt_cursor(fd) - at;
    g_vt.calls[leg] = g_vc.calls;
    for (u32 k = 0; k < VC_CALLS; k++) {
        g_vt.len[leg][k]   = g_vc.len[k];
        g_vt.off[leg][k]   = g_vc.off[k];
        g_vt.first[leg][k] = g_vc.first[k];
        g_vt.last[leg][k]  = g_vc.last[k];
    }
}
static void vt_run(u32 leg, bool write, u64 fd, u64 count) {
    const s64 at = vt_cursor(fd);
    vt_saw(leg, fd, write ? viv_writev_for_test(g_vt.p, fd, g_vt.va, count)
                          : viv_readv_for_test(g_vt.p, fd, g_vt.va, count), at);
}
static u8 vt_peek(u64 at) {
    u8 b = 0xEE;
    if (uaccess_copy_in(&b, at, 1) != 0) g_vt.filled = false;
    return b;
}

static void vt_entry(void) {
    const u64 va = g_vt.va, area = va + PAGE_SIZE, a = va + 0x400, b = va + 0x500;
    static u8 fill[1024];
    g_vt.filled = true;

    if (uaccess_copy_out(a, "abc", 3) != 0 || uaccess_copy_out(b, "defgh", 5) != 0)
        g_vt.filled = false;
    vc_reset();
    vt_vec(0, a, 3); vt_vec(1, 0, 0); vt_vec(2, b, 5);
    vt_run(VT_GATHER, true, g_vt.fd, 3);
    for (u32 i = 0; i < 8; i++) g_vt.head[i] = g_vc.head[i];

    vc_reset();
    g_vc.moved = 0x21;                                  // the bytes are 21 to 28
    vt_run(VT_SCATTER, false, g_vt.fd, 3);
    const u64 at[6] = { a, a + 2, a + 3, b, b + 4, b + 5 };
    for (u32 i = 0; i < 6; i++) g_vt.seen[VT_SCATTER][i] = vt_peek(at[i]);

    for (u64 q = 0; q < VT_AREA; q += sizeof(fill)) {
        for (u32 i = 0; i < sizeof(fill); i++) fill[i] = vc_byte(q + i);
        if (uaccess_copy_out(area + q, fill, sizeof(fill)) != 0) g_vt.filled = false;
    }
    vc_reset();
    vt_long_vec();
    vt_run(VT_WLONG, true, g_vt.fd, 2);
    vc_reset(); g_vc.take = 50 * VT_K;
    vt_run(VT_WPIECES, true, g_vt.fd, 2);
    vc_reset();
    vt_run(VT_CWLONG, true, g_vt.conv, 2);
    vc_reset(); g_vc.fail_at = 2;
    vt_run(VT_LATE_EIO, true, g_vt.fd, 2);
    vc_reset(); g_vc.fail_at = 1;
    vt_run(VT_EIO, true, g_vt.fd, 2);
    vc_reset(); g_vc.kill = true;
    vt_run(VT_DOOMED, true, g_vt.fd, 2);
    g_vt.p->group_exit_msg = NULL;

    // A peer thread: entry 1 has no length any more, or names kernel memory.
    const u64 base1 = va + sizeof(struct viv_linux_iovec);
    const u64 len1  = base1 + offsetof(struct viv_linux_iovec, len);
    vc_reset(); g_vc.poke_va = len1;
    vt_run(VT_WSHRUNK, true, g_vt.fd, 2);
    vc_reset(); vt_long_vec(); g_vc.poke_va = base1; g_vc.poke = (u64)g_vt_kernel;
    vt_vec(1, area, sizeof(g_vt_kernel)); vt_vec(0, area, SYS_RW_MAX);
    vt_run(VT_WMOVED, true, g_vt.fd, 2);
    vc_reset(); vt_long_vec(); g_vc.poke_va = len1; g_vc.stored = true;
    vt_run(VT_RSHRUNK, false, g_vt.fd, 2);
    vc_reset(); vt_long_vec(); g_vc.poke_va = len1;
    vt_run(VT_TSHRUNK, false, g_vt.fd, 2);
    vc_reset(); vt_long_vec(); g_vc.poke_va = g_vt.va + offsetof(struct viv_linux_iovec, len);
    g_vc.poke = 10;
    vt_run(VT_CRSHRUNK, false, g_vt.conv, 1);
    // One buffer, which the range check passes and nothing is mapped at.
    vc_reset();
    const s64 at0 = vt_cursor(g_vt.fd);
    vt_saw(VT_RNOWHERE, g_vt.fd,
           sys_read_staged(g_vt.p, (hidx_t)g_vt.fd, 0x40000ull, 100, false, 0), at0);

    vc_reset(); vt_long_vec();
    vt_run(VT_RONCE, false, g_vt.fd, 2);
    vc_reset();
    vt_run(VT_CRLONG, false, g_vt.conv, 2);
    vc_reset(); g_vc.stored = true; g_vc.take = 50 * VT_K; g_vc.size = 120 * VT_K;
    vt_run(VT_RPIECES, false, g_vt.fd, 2);
    vc_reset(); g_vc.stored = true;
    vt_run(VT_RLONG, false, g_vt.fd, 2);
    const u64 al[5] = { area + 50 * VT_K, area + 150 * VT_K - 1, area, area + 28 * VT_K,
                        area + 50 * VT_K - 1 };
    for (u32 i = 0; i < 5; i++) g_vt.seen[VT_RLONG][i] = vt_peek(al[i]);

    vc_reset();
    vt_vec(0, 0, 0); vt_vec(1, (u64)g_vt_kernel, 0);
    vt_run(VT_EMPTY, true, g_vt.fd, 2);
    vt_vec(0, a, 3); vt_vec(1, (u64)g_vt_kernel, 1);
    vt_run(VT_KBASE, false, g_vt.fd, 2);

    // Last, as it sleeps for good in a kernel that asks once for each entry.
    vt_vec(0, a, 4); vt_vec(1, b, 4);
    g_vt.done = 1;
    vt_run(VT_PIPE, false, g_vt.pipe_rd, 2);
    g_vt.seen[VT_PIPE][0] = vt_peek(a);
    g_vt.seen[VT_PIPE][1] = vt_peek(a + 3);
    g_vt.done = 2;
    test_thread_park_terminal(&g_vt.exited);
}

void test_vivarium_a_vector_is_one_transfer(void) {
    for (size_t i = 0; i < sizeof(g_vt); i++) ((u8 *)&g_vt)[i] = 0;
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    g_vt.p = p;
    hidx_t fd   = vc_open(p, QTFILE, RIGHT_READ | RIGHT_WRITE, 0), rd = -1, wr = -1;
    hidx_t conv = vc_open(p, QTPOLL, RIGHT_READ | RIGHT_WRITE, 0);
    s64  va   = sys_burrow_attach_for_proc(p, PAGE_SIZE + ((VT_AREA + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)));
    bool pipe = sys_pipe_for_proc(p, &rd, &wr) == 0 &&
                sys_write_for_proc(p, wr, (const u8 *)"WXYZ", 4) == 4;
    g_vt.fd = (u64)fd;
    g_vt.conv = (u64)conv;
    g_vt.va = (u64)va;
    g_vt.pipe_rd = (u64)rd;
    struct Thread *t = (fd >= 0 && conv >= 0 && va > 0 && pipe) ? thread_create(p, vt_entry)
                                                               : NULL;
    bool slept = false;
    if (t) {
        ready(t);
        TEST_YIELD_UNTIL_SOFT(g_vt.done == 2);
        // The end of the pipe lets go of a read that waits for the second entry.
        slept = g_vt.done == 1;
        if (slept) (void)handle_close(p, wr);
        test_thread_join_last(p, &g_vt.exited);
    }
    test_proc_free_drained(p);

    TEST_ASSERT(t != NULL, "two files, pages, a pipe with four bytes and a thread");
    TEST_ASSERT(g_vt.filled, "the vectors and the buffers were there");
    TEST_EXPECT_EQ(g_vt.rc[VT_GATHER], 8, "three entries, one of them empty");
    TEST_EXPECT_EQ(g_vt.calls[VT_GATHER], 1u, "are one write");
    for (u32 i = 0; i < 8; i++)
        TEST_EXPECT_EQ(g_vt.head[i], (u8)('a' + (char)i), "of their bytes in order");
    TEST_EXPECT_EQ(g_vt.rc[VT_SCATTER], 8, "and one read");
    TEST_EXPECT_EQ(g_vt.calls[VT_SCATTER], 1u, "fills them");
    const u8 *sc = g_vt.seen[VT_SCATTER];
    TEST_ASSERT(sc[0] == 0x21 && sc[1] == 0x23 && sc[2] == 0, "the first to its end, not past it");
    TEST_ASSERT(sc[3] == 0x24 && sc[4] == 0x28 && sc[5] == 0, "the last from its start");

    for (u32 k = 0; k < 2; k++) {
        const u32 leg = k ? VT_RLONG : VT_WLONG;
        TEST_EXPECT_EQ(g_vt.rc[leg], (s64)VT_AREA, "a long vector is moved whole");
        TEST_EXPECT_EQ(g_vt.calls[leg], 2u, "in two steps");
        TEST_EXPECT_EQ((s64)g_vt.len[leg][0], VT_STEP, "of what one call can stage");
        TEST_EXPECT_EQ((s64)g_vt.len[leg][1], (s64)VT_AREA - VT_STEP, "and the rest");
        TEST_EXPECT_EQ(g_vt.off[leg][1] - g_vt.off[leg][0], VT_STEP, "from where that step ended");
        TEST_EXPECT_EQ(g_vt.moved[leg], (s64)VT_AREA, "and the cursor stands behind it");
    }
    TEST_EXPECT_EQ(g_vt.first[VT_WLONG][0], vc_byte(50 * VT_K), "written from the first entry's start");
    TEST_EXPECT_EQ(g_vt.last[VT_WLONG][0], vc_byte(28 * VT_K - 1), "into the second");
    TEST_EXPECT_EQ(g_vt.first[VT_WLONG][1], vc_byte(28 * VT_K), "going on where that step ended");
    TEST_EXPECT_EQ(g_vt.last[VT_WLONG][1], vc_byte(50 * VT_K - 1), "to the second's end");
    const u8 *rl = g_vt.seen[VT_RLONG];
    TEST_EXPECT_EQ(rl[0], vc_byte(0), "read into the first entry's start");
    TEST_EXPECT_EQ(rl[1], vc_byte(100 * VT_K - 1), "to its end");
    TEST_EXPECT_EQ(rl[2], vc_byte(100 * VT_K), "into the second");
    TEST_EXPECT_EQ(rl[3], vc_byte(128 * VT_K), "going on where the step ended");
    TEST_EXPECT_EQ(rl[4], vc_byte(150 * VT_K - 1), "to its end");

    TEST_EXPECT_EQ(g_vt.rc[VT_WPIECES], (s64)VT_AREA, "a file that takes less at a time gets all");
    TEST_EXPECT_EQ(g_vt.calls[VT_WPIECES], 3u, "in as many steps as that needs");
    TEST_EXPECT_EQ(g_vt.first[VT_WPIECES][1], vc_byte(100 * VT_K), "each from where the last ended");
    TEST_EXPECT_EQ(g_vt.first[VT_WPIECES][2], vc_byte(0), "the third in the second entry");
    TEST_EXPECT_EQ(g_vt.rc[VT_RPIECES], (s64)(120 * VT_K), "a stored file is read to its end");
    TEST_EXPECT_EQ(g_vt.calls[VT_RPIECES], 4u, "past every short count but the last, of nothing");
    TEST_EXPECT_EQ(g_vt.moved[VT_RPIECES], (s64)(120 * VT_K), "where the cursor stands");
    TEST_EXPECT_EQ(g_vt.rc[VT_RONCE], VT_STEP, "any other is asked for what one step holds");
    TEST_EXPECT_EQ(g_vt.calls[VT_RONCE], 1u, "once, as the next could sleep");

    const u32 cs = (u32)((VT_AREA + (u64)VT_CONV - 1u) / (u64)VT_CONV);
    TEST_EXPECT_EQ(g_vt.rc[VT_CWLONG], (s64)VT_AREA, "a conversation takes a long write whole");
    TEST_EXPECT_EQ(g_vt.calls[VT_CWLONG], cs, "in steps of one datagram's worth");
    TEST_ASSERT(cs <= VC_CALLS, "of which all are seen");
    for (u32 k = 0; k < cs && k < VC_CALLS; k++) {
        const s64 left = (s64)VT_AREA - (s64)k * VT_CONV;
        TEST_EXPECT_EQ((s64)g_vt.len[VT_CWLONG][k], left < VT_CONV ? left : VT_CONV, "each full");
        TEST_EXPECT_EQ(g_vt.off[VT_CWLONG][k], k ? VT_GOES_ON : 0, "each but the first marked as the rest");
    }
    TEST_EXPECT_EQ(g_vt.rc[VT_CRLONG], VT_CONV, "and is read in one question");
    TEST_EXPECT_EQ(g_vt.calls[VT_CRLONG], 1u, "of that size");
    TEST_EXPECT_EQ(g_vt.rc[VT_LATE_EIO], VT_STEP, "bytes that moved win over a later error");
    TEST_EXPECT_EQ(g_vt.calls[VT_LATE_EIO], 2u, "which did happen");
    TEST_EXPECT_EQ(g_vt.rc[VT_EIO], -(s64)T_E_IO, "the first step's error is the call's");
    TEST_EXPECT_EQ(g_vt.rc[VT_DOOMED], VT_STEP, "a caller that is to die");
    TEST_EXPECT_EQ(g_vt.calls[VT_DOOMED], 1u, "does so between two steps");

    TEST_EXPECT_EQ(g_vt.rc[VT_WSHRUNK], VT_STEP, "an entry a peer thread shrank");
    TEST_EXPECT_EQ(g_vt.calls[VT_WSHRUNK], 1u, "gathers no second step");
    TEST_EXPECT_EQ(g_vt.rc[VT_WMOVED], VT_STEP, "one it pointed at the kernel");
    TEST_EXPECT_EQ(g_vt.calls[VT_WMOVED], 1u, "gives nothing of it");
    TEST_EXPECT_EQ(g_vt.rc[VT_RSHRUNK], (s64)(100 * VT_K), "of a file's bytes those that had room count");
    TEST_EXPECT_EQ(g_vt.moved[VT_RSHRUNK], (s64)(100 * VT_K), "and the cursor stands behind them");
    TEST_EXPECT_EQ(g_vt.rc[VT_TSHRUNK], -(s64)T_E_FAULT, "of a terminal's, which is as seekable, none does");
    TEST_EXPECT_EQ(g_vt.calls[VT_TSHRUNK], 1u, "for the rest of them are gone");
    TEST_EXPECT_EQ(g_vt.moved[VT_TSHRUNK], 0, "and the cursor goes by what was answered");
    TEST_EXPECT_EQ(g_vt.rc[VT_CRSHRUNK], -(s64)T_E_FAULT, "a conversation's are gone, which is a fault");
    TEST_EXPECT_EQ(g_vt.calls[VT_CRSHRUNK], 1u, "found when they had come");
    TEST_EXPECT_EQ(g_vt.rc[VT_RNOWHERE], -(s64)T_E_FAULT, "with room for none a file's read is one");
    TEST_EXPECT_EQ(g_vt.calls[VT_RNOWHERE], 1u, "though the file answered");
    TEST_EXPECT_EQ(g_vt.moved[VT_RNOWHERE], 0, "and the cursor is where it was");

    TEST_EXPECT_EQ(g_vt.rc[VT_EMPTY], 0, "entries of no bytes name no memory");
    TEST_EXPECT_EQ(g_vt.rc[VT_KBASE], -(s64)T_E_FAULT, "one byte of the kernel");
    TEST_EXPECT_EQ(g_vt.calls[VT_KBASE], 0u, "stops the whole vector beforehand");

    TEST_ASSERT(!slept, "a pipe with the first entry's bytes does not wait for the second's");
    TEST_EXPECT_EQ(g_vt.rc[VT_PIPE], 4, "it gives what it has");
    TEST_ASSERT(g_vt.seen[VT_PIPE][0] == 'W' && g_vt.seen[VT_PIPE][1] == 'Z', "all of it");
}

// C2-k1b: the phenotype terminal ioctl shell (interactive git + `viv sh`). The
// error-prone logic is the two PURE helpers -- the cons 5-flag <-> Linux termios
// map and the deterministic consctl grammar -- unit-tested here with plain
// structs and a behavioral round-trip through the real setter (the
// getdents64-transform precedent). The full cons SERVE (a uaccess copy of a live
// termios/winsize to a MAPPED user buffer on a real cons fd) needs staging the
// kthread harness cannot do -- like the readv serve path -- and is covered by
// the in-guest viv-run E2E (isatty()/tcgetattr on /dev/cons).

// F1: the pure cons-flags -> Linux termios map. Each cons flag lands in the right
// Linux register and bit; ONLCR pulls OPOST (Linux translates NL only under it);
// the c_cflag baseline + the c_cc control chars are present (a zero c_cflag reads
// as B0/hang-up, and a zero VMIN/VINTR would break single-char input).
void test_vivarium_ioctl_termios_map(void) {
    struct viv_linux_termios tio;

    // All cons flags clear -> all mode registers 0, baseline c_cflag, c_cc set.
    viv_cons_to_linux_termios(0u, &tio);
    TEST_EXPECT_EQ((int)tio.c_iflag, 0, "no ICRNL -> c_iflag 0");
    TEST_EXPECT_EQ((int)tio.c_oflag, 0, "no ONLCR -> c_oflag 0");
    TEST_EXPECT_EQ((int)tio.c_lflag, 0, "no lflags -> c_lflag 0");
    TEST_EXPECT_EQ((int)tio.c_cflag,
                   (int)(VIV_LINUX_B38400 | VIV_LINUX_CS8 | VIV_LINUX_CREAD),
                   "c_cflag baseline B38400|CS8|CREAD");
    TEST_EXPECT_EQ((int)tio.c_cc[0], 0x03, "VINTR ^C");
    TEST_EXPECT_EQ((int)tio.c_cc[6], 0x01, "VMIN 1");
    TEST_EXPECT_EQ((int)tio.c_cc[5], 0x00, "VTIME 0");
    TEST_EXPECT_EQ((int)tio.c_cc[2], 0x7f, "VERASE DEL");
    TEST_EXPECT_EQ((int)tio.c_line,  0,    "c_line N_TTY (0)");

    // All five set -> the matching Linux bits; ONLCR pulls OPOST.
    viv_cons_to_linux_termios(CONS_ICANON | CONS_ECHO | CONS_ISIG |
                              CONS_ICRNL | CONS_ONLCR, &tio);
    TEST_EXPECT_EQ((int)tio.c_lflag,
                   (int)(VIV_LINUX_ICANON | VIV_LINUX_ECHO | VIV_LINUX_ISIG),
                   "all lflags -> ICANON|ECHO|ISIG");
    TEST_EXPECT_EQ((int)tio.c_iflag, (int)VIV_LINUX_ICRNL, "ICRNL -> c_iflag ICRNL");
    TEST_EXPECT_EQ((int)tio.c_oflag, (int)(VIV_LINUX_OPOST | VIV_LINUX_ONLCR),
                   "ONLCR -> c_oflag OPOST|ONLCR");

    // Isolate each -> only its bit, no cross-register leak.
    viv_cons_to_linux_termios(CONS_ECHO, &tio);
    TEST_EXPECT_EQ((int)tio.c_lflag, (int)VIV_LINUX_ECHO, "ECHO alone");
    viv_cons_to_linux_termios(CONS_ISIG, &tio);
    TEST_EXPECT_EQ((int)tio.c_lflag, (int)VIV_LINUX_ISIG, "ISIG alone");
    viv_cons_to_linux_termios(CONS_ICANON, &tio);
    TEST_EXPECT_EQ((int)tio.c_lflag, (int)VIV_LINUX_ICANON, "ICANON alone");
    viv_cons_to_linux_termios(CONS_ICRNL, &tio);
    TEST_EXPECT_EQ((int)tio.c_iflag, (int)VIV_LINUX_ICRNL, "ICRNL alone -> c_iflag");
    TEST_EXPECT_EQ((int)tio.c_lflag, 0, "ICRNL does not leak into c_lflag");
}

// F2: the Linux termios -> consctl grammar, proven BEHAVIORALLY by round-tripping
// through the ONE production setter. A mode set on g_cons, mapped to a Linux
// termios, turned into grammar, and applied back must reproduce the five flags --
// so get->map->grammar->set composes. Plus the ONLCR-requires-OPOST gate, tested
// by its effect on the applied mode (no string parsing).
void test_vivarium_ioctl_grammar_roundtrip(void) {
    struct viv_linux_termios tio;
    char g[64];
    int n;

    // This test MUTATES the global g_cons.termios. Per the shared-fixture lesson
    // (ASSERT AFTER TEARDOWN): observe every leg into a local, RESTORE the saved
    // mode, and only THEN assert -- so a failing leg cannot leave the live
    // console in a wrong mode for the next cons test.
    u32 saved = cons_test_termios();

    // Round-trip two distinct values through the full pure pipeline + real setter.
    const u32 want1 = CONS_ICANON | CONS_ISIG;         // cooked + signals, no echo
    cons_test_set_termios(want1);
    viv_cons_to_linux_termios(cons_termios_get(), &tio);
    n = viv_linux_termios_to_grammar(&tio, g);
    long apply1 = cons_set_mode_cmd(g, n, true);
    u32 got1 = cons_termios_get();

    const u32 want2 = CONS_TERMIOS_ALL;                // all five set
    cons_test_set_termios(want2);
    viv_cons_to_linux_termios(cons_termios_get(), &tio);
    n = viv_linux_termios_to_grammar(&tio, g);
    long apply2 = cons_set_mode_cmd(g, n, true);
    u32 got2 = cons_termios_get();

    // ONLCR requires OPOST: a Linux termios with ONLCR but NOT OPOST must NOT turn
    // native ONLCR on; with both, it must. Proven by the applied mode, each leg
    // started from a known state.
    for (u64 i = 0; i < sizeof(tio); i++) ((u8 *)&tio)[i] = 0;
    tio.c_oflag = VIV_LINUX_ONLCR;                      // ONLCR without OPOST
    n = viv_linux_termios_to_grammar(&tio, g);
    cons_test_set_termios(CONS_ONLCR);                 // start ON to prove it clears
    (void)cons_set_mode_cmd(g, n, true);
    u32 onlcr_off = cons_termios_get() & CONS_ONLCR;
    tio.c_oflag = VIV_LINUX_OPOST | VIV_LINUX_ONLCR;
    n = viv_linux_termios_to_grammar(&tio, g);
    cons_test_set_termios(0u);                          // start OFF to prove it sets
    (void)cons_set_mode_cmd(g, n, true);
    u32 onlcr_on = cons_termios_get() & CONS_ONLCR;

    cons_test_set_termios(saved);                       // RESTORE before any assert

    TEST_ASSERT(apply1 >= 0, "grammar applies cleanly (want1)");
    TEST_EXPECT_EQ((int)got1, (int)want1,
                   "get->map->grammar->set round-trips (cooked+isig)");
    TEST_ASSERT(apply2 >= 0, "grammar applies cleanly (want2)");
    TEST_EXPECT_EQ((int)got2, (int)want2, "round-trips all five set");
    TEST_ASSERT(onlcr_off == 0u, "ONLCR without OPOST leaves native ONLCR OFF");
    TEST_ASSERT(onlcr_on  != 0u, "OPOST|ONLCR turns native ONLCR ON");
}

// F3: the ioctl shell dispatch, driven through the REAL viv_tier2 arm. The
// kthread harness has no fds, so this pins the fd-first ordering: a served
// request (TCGETS) on a bad fd is EBADF, and -- the discriminating leg -- an
// UNKNOWN request on the SAME bad fd is STILL EBADF, not ENOTTY. Were the pure
// classify done before the fd lookup, the unknown request would answer ENOTTY on
// a bad fd; EBADF must beat ENOTTY (Linux checks the fd first). The full cons
// serve (a real cons fd) is the in-guest E2E's job.
void test_vivarium_ioctl_dispatch_ebadf(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    const u64 user_ok = 0x40000ull;

    s64 r_badf = viv_ioctl_for_test(p, 3, VIV_TCGETS, user_ok);
    TEST_EXPECT_EQ(r_badf, -(s64)T_E_BADF, "TCGETS on a bad fd -> EBADF");

    s64 r_ord = viv_ioctl_for_test(p, 3, 0xDEADBEEFull, user_ok);
    TEST_EXPECT_EQ(r_ord, -(s64)T_E_BADF,
                   "unknown request on a bad fd -> EBADF (fd checked before classify)");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// C2-k2: the phenotype session/pgrp shells (`viv sh` job control). setsid/setpgid
// are TIER2 shells ONLY to remap the native T_E_ACCES "EPERM contour" to the
// Linux EPERM a guest's errno check keys on; the INVAL/SRCH paths and the success
// value pass through. getpgid/getsid are pure renumbers (no remap; the native
// SYS_GETPGID/GETSID handlers + the E2E cover them). This drives the two shells
// on an explicit Proc whose session/group state is staged to hit each contour.
void test_vivarium_session_errno_remap(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->state = PROC_STATE_ALIVE;

    // setsid on a group leader (pgid == pid) fails: native T_E_ACCES, which the
    // shell must present as Linux EPERM.
    p->pgid = (u32)p->pid;
    s64 r_sid_perm = viv_session_for_test(p, VIV_LINUX_SETSID, 0, 0);
    TEST_EXPECT_EQ(r_sid_perm, -(s64)T_E_PERM,
                   "setsid on a group leader -> EPERM (native ACCES remapped)");

    // setsid success: a non-leader gets a new session; the return is the new sid
    // (== pid, positive), never touched by the remap -- proving it is
    // failure-specific, not a blanket rewrite of the return.
    p->pgid = (u32)p->pid + 1u;                 // not a group leader
    s64 r_sid_ok = viv_session_for_test(p, VIV_LINUX_SETSID, 0, 0);
    TEST_EXPECT_EQ(r_sid_ok, (s64)p->pid, "setsid success -> new sid (== pid)");

    // setpgid EPERM contour: a session leader (pid == sid) cannot setpgid itself.
    // Native T_E_ACCES -> EPERM.
    p->sid   = (u32)p->pid;
    p->pgid  = (u32)p->pid;
    p->state = PROC_STATE_ALIVE;
    s64 r_pgid_perm = viv_session_for_test(p, VIV_LINUX_SETPGID, 0, 0);
    TEST_EXPECT_EQ(r_pgid_perm, -(s64)T_E_PERM,
                   "setpgid by a session leader -> EPERM (native ACCES remapped)");

    // setpgid INVAL passes through UNCHANGED (pgid < 0): the discriminating leg,
    // proving the remap targets ACCES specifically and does not rewrite every
    // negative into EPERM.
    s64 r_pgid_inval = viv_session_for_test(p, VIV_LINUX_SETPGID, 0, (u64)-1);
    TEST_EXPECT_EQ(r_pgid_inval, -(s64)T_E_INVAL,
                   "setpgid pgid<0 -> EINVAL (not remapped to EPERM)");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// C2-k1b audit F1 + F2 (Fable 5). F1: the cons-fd predicate keys on UNFORGEABLE
// device identity, not the CONS_STAT_QID_FLAG bit -- a dev9p server sets qid_path
// verbatim, and tapestryd's PANE_FLAG is the same bit 41, so a bit-only test
// would let a server-backed fd flip the global console. F2: a phenotype TCSETS
// (the global-mode flip) is gated on the caller's session OWNING the console, so
// a non-owner-session / post-SAK proc is refused -- while reads (isatty's
// TIOCGWINSZ) stay ungated for any cons-fd holder.
void test_vivarium_ioctl_cons_identity_and_gate(void) {
    // F1: spoor_is_console by device identity (spoor_is_console only reads
    // sp->dev + sp->qid.path -- a zeroed stack Spoor is a valid probe).
    struct Spoor s;
    for (u64 i = 0; i < sizeof(s); i++) ((u8 *)&s)[i] = 0;
    s.dev = &devcons;
    TEST_ASSERT(spoor_is_console(&s), "devcons spoor -> is console (F1 true-path)");
    // THE FORGERY: a foreign Dev with CONS_STAT_QID_FLAG (bit 41) forged in its
    // qid must NOT be mistaken for the console (the tapestryd PANE_FLAG == bit 41
    // case). Fails on the pre-fix bit-only predicate.
    s.dev = &devramfs;
    s.qid.path = CONS_STAT_QID_FLAG | 0x5u;
    TEST_ASSERT(!spoor_is_console(&s),
                "foreign Dev with forged bit 41 -> NOT console (F1 forgery closed)");
    TEST_ASSERT(!spoor_is_console(NULL), "NULL spoor -> not console");

    // F2: the pure session-gate logic. owner_sid 0 = no owner (post-SAK) -> never.
    TEST_ASSERT(console_session_match(5u, 5u), "same sid -> in the owner's session");
    TEST_ASSERT(!console_session_match(5u, 6u), "different sid -> not");
    TEST_ASSERT(!console_session_match(0u, 0u), "no owner (sid 0) -> never a match");
    TEST_ASSERT(!console_session_match(0u, 5u), "no owner -> not");

    // F2 integration: a REAL devcons fd (proving F1's true-path end to end) held
    // by a proc NOT in the console owner's session.
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->state = PROC_STATE_ALIVE;
    p->sid = 0xDEADBEEFu;                       // guaranteed NOT the owner's session
    hidx_t fd = sys_console_open_for_proc(p);
    TEST_ASSERT(fd >= 0, "console open for the test proc");
    const u64 user_ok = 0x40000ull;

    // TCSETS from a non-owner-session proc -> EPERM, and the F2 gate fires BEFORE
    // the copy_in, so the unmapped argp is never touched. Fails-without-fix: with
    // no gate, TCSETS reaches copy_in on the unmapped user_ok and returns EFAULT,
    // so this EPERM assertion is the discriminating regression for F2.
    s64 r_set = viv_ioctl_for_test(p, (u64)fd, VIV_TCSETS, user_ok);
    TEST_EXPECT_EQ(r_set, -(s64)T_E_PERM,
                   "TCSETS from a non-owner-session proc -> EPERM (F2 gate before copy)");

    // TIOCGWINSZ (isatty's probe) is a READ -- NOT session-gated. It passes the
    // identity check (a real cons fd, F1 true-path) and reaches copy_out on the
    // unmapped argp -> EFAULT. EFAULT (not EPERM) proves the read is ungated.
    s64 r_get = viv_ioctl_for_test(p, (u64)fd, VIV_TIOCGWINSZ, user_ok);
    TEST_EXPECT_EQ(r_get, -(s64)T_E_FAULT,
                   "TIOCGWINSZ ungated: reaches copy_out (EFAULT), not EPERM");

    // The owner itself gets past the gate, to the unmapped argp; confined, it does not.
    struct Proc *was = proc_test_console_owner();
    proc_set_console_owner(p);
    s64 r_own = viv_ioctl_for_test(p, (u64)fd, VIV_TCSETS, user_ok);
    p->territory = territory_alloc();
    if (p->territory) proc_confine(p);   // without one the leg is red below
    s64 r_conf = viv_ioctl_for_test(p, (u64)fd, VIV_TCSETS, user_ok);
    proc_set_console_owner(was);
    TEST_EXPECT_EQ(r_own, -(s64)T_E_FAULT, "control: TCSETS from the owner reaches copy_in");
    TEST_EXPECT_EQ(r_conf, -(s64)T_E_PERM, "a confined Proc controls no terminal");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// Design D (VIVARIUM 13.10.1): THE phenotype decision, the one function the
// three spawn thunks and execve's commit share. The full truth table, so a
// future 'simplification' to either input alone fails here.
void test_vivarium_phenotype_decide(void) {
    TEST_EXPECT_EQ((u64)phenotype_decide(false, false), (u64)PHENO_NATIVE,
                   "no crossing + no declaration -> native (rule 3, the fail-safe)");
    TEST_EXPECT_EQ((u64)phenotype_decide(true,  false), (u64)PHENO_LINUX,
                   "an MPHENO_LINUX crossing -> Linux (by location, /viv/bin)");
    TEST_EXPECT_EQ((u64)phenotype_decide(false, true),  (u64)PHENO_LINUX,
                   "a declared Territory -> Linux (the container, no crossing)");
    TEST_EXPECT_EQ((u64)phenotype_decide(true,  true),  (u64)PHENO_LINUX,
                   "both -> Linux");
}

// ARCH 8.8.3 (signal(7)'s list): the pure half of the rule. Each class is
// asserted by name, so a row moving between classes is a visible diff here.
void test_vivarium_intr_class(void) {
    u64 a[VIV_NARGS] = { 0, 0, 0, 0, 0, 0 };

    static const u64 always[] = {
        VIV_LINUX_ACCEPT, VIV_LINUX_ACCEPT4, VIV_LINUX_CONNECT,
        VIV_LINUX_RECVFROM, VIV_LINUX_RECVMSG, VIV_LINUX_SENDTO,
        VIV_LINUX_SENDMSG, VIV_LINUX_WAIT4, VIV_LINUX_PPOLL,
        VIV_LINUX_PSELECT6, VIV_LINUX_FUTEX, VIV_LINUX_NANOSLEEP,
        VIV_LINUX_CLOCK_NANOSLEEP, VIV_LINUX_RT_SIGSUSPEND,
        VIV_LINUX_RT_SIGTIMEDWAIT,
    };
    for (u32 i = 0; i < sizeof(always) / sizeof(always[0]); i++)
        TEST_EXPECT_EQ((u64)vivarium_intr_class(always[i], a), (u64)VIV_INTR_ALWAYS,
                       "a slow call on any fd is interruptible");

    static const u64 if_slow[] = {
        VIV_LINUX_READ, VIV_LINUX_READV, VIV_LINUX_WRITE, VIV_LINUX_WRITEV,
        VIV_LINUX_PREAD64, VIV_LINUX_PWRITE64, VIV_LINUX_IOCTL,
    };
    for (u32 i = 0; i < sizeof(if_slow) / sizeof(if_slow[0]); i++)
        TEST_EXPECT_EQ((u64)vivarium_intr_class(if_slow[i], a), (u64)VIV_INTR_IF_SLOW,
                       "the read/write family is interruptible only on a slow file");

    // socket() is the call NP-5's SMP gate caught failing with EINTR; the rest
    // are its neighbours on the same 9P waits.
    static const u64 never[] = {
        VIV_LINUX_SOCKET, VIV_LINUX_BIND, VIV_LINUX_LISTEN, VIV_LINUX_OPENAT,
        VIV_LINUX_CLOSE, VIV_LINUX_NEWFSTATAT, VIV_LINUX_FSTAT,
        VIV_LINUX_GETDENTS64, VIV_LINUX_MKDIRAT, VIV_LINUX_UNLINKAT,
        VIV_LINUX_FACCESSAT, VIV_LINUX_CLONE, VIV_LINUX_EXECVE, VIV_LINUX_MMAP,
        VIV_LINUX_LSEEK, VIV_LINUX_DUP, VIV_LINUX_DUP3,
    };
    for (u32 i = 0; i < sizeof(never) / sizeof(never[0]); i++)
        TEST_EXPECT_EQ((u64)vivarium_intr_class(never[i], a), (u64)VIV_INTR_NEVER,
                       "a call off the list rides a caught note out");

    // fcntl depends on its command: only the blocking lock waits are slow.
    a[1] = VIV_F_SETLKW;
    TEST_EXPECT_EQ((u64)vivarium_intr_class(VIV_LINUX_FCNTL, a), (u64)VIV_INTR_ALWAYS,
                   "fcntl F_SETLKW is interruptible");
    a[1] = VIV_F_OFD_SETLKW;
    TEST_EXPECT_EQ((u64)vivarium_intr_class(VIV_LINUX_FCNTL, a), (u64)VIV_INTR_ALWAYS,
                   "fcntl F_OFD_SETLKW is interruptible");
    a[1] = VIV_F_SETFL;
    TEST_EXPECT_EQ((u64)vivarium_intr_class(VIV_LINUX_FCNTL, a), (u64)VIV_INTR_NEVER,
                   "fcntl F_SETFL is not");
    a[1] = VIV_F_SETLKW | (1ull << 32);
    TEST_EXPECT_EQ((u64)vivarium_intr_class(VIV_LINUX_FCNTL, a), (u64)VIV_INTR_ALWAYS,
                   "fcntl's cmd is an int: the high word is ignored, as Linux does");
    a[1] = 0;

    TEST_EXPECT_EQ((u64)vivarium_intr_class(VIV_LINUX_READ, NULL), (u64)VIV_INTR_NEVER,
                   "NULL args fail safe to NEVER");
    TEST_EXPECT_EQ((u64)vivarium_intr_class(0x10000u, a), (u64)VIV_INTR_NEVER,
                   "an unknown number is NEVER");
}

// ARCH 8.8.3: the dispatcher's half of VIV_INTR_IF_SLOW. A pipe or character
// device is slow and a regular file is not, learned ONCE per open file from
// the Dev's stat and cached on the Spoor. A stat that fails answers "not slow"
// and is NOT cached, so a stat cut short by a group exit cannot pin a
// fork-shared pts as uninterruptible for the Proc that survives.
static int g_intr_stat_calls = 0;
static int g_intr_stat_fail  = 0;
static u32 g_intr_stat_mode  = 0;

static int intr_test_stat(struct Spoor *c, struct t_stat *out) {
    (void)c;
    g_intr_stat_calls++;
    if (g_intr_stat_fail) return -1;
    out->mode = g_intr_stat_mode;
    return 0;
}

static struct Dev g_intr_test_dev = {
    .dc          = '?',
    .name        = "intrtest",
    .stat_native = intr_test_stat,
};

static bool intr_test_stored(struct Spoor *c) { (void)c; return true; }

// The same Dev, whose files are stored or made up.
static struct Dev g_intr_stored_dev = {
    .dc          = '?',
    .name        = "intrstored",
    .stat_native = intr_test_stat,
    .stored      = intr_test_stored,
};

static hidx_t intr_install_of(struct Proc *p, struct Dev *dev) {
    struct Spoor *s = spoor_alloc(dev);
    if (!s) return (hidx_t)-1;
    return handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, s);
}

static hidx_t intr_install(struct Proc *p) {
    return intr_install_of(p, &g_intr_test_dev);
}

void test_vivarium_fd_is_slow_cached(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;

    // A real pipe: devpipe's stat says S_IFIFO.
    hidx_t rd = -1, wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &rd, &wr), 0, "pipe");
    TEST_ASSERT(file_is_slow_for_test(p, (u64)rd), "a pipe's read end is slow");
    TEST_ASSERT(file_is_slow_for_test(p, (u64)wr), "a pipe's write end is slow");

    // A regular file: stat once, cached, never again.
    g_intr_stat_fail  = 0;
    g_intr_stat_mode  = T_S_IFREG | 0644u;
    g_intr_stat_calls = 0;
    hidx_t reg = intr_install(p);
    TEST_ASSERT(reg >= 0, "install a regular file");
    TEST_ASSERT(!file_is_slow_for_test(p, (u64)reg), "a regular file is not slow");
    TEST_ASSERT(!file_is_slow_for_test(p, (u64)reg), "still not slow");
    TEST_EXPECT_EQ(g_intr_stat_calls, 1, "the type was learned once and cached");

    // A character device (a pts, the console): slow, and cached the same way.
    g_intr_stat_mode  = T_S_IFCHR | 0620u;
    g_intr_stat_calls = 0;
    hidx_t chr = intr_install(p);
    TEST_ASSERT(chr >= 0, "install a character device");
    TEST_ASSERT(file_is_slow_for_test(p, (u64)chr), "a character device is slow");
    TEST_ASSERT(file_is_slow_for_test(p, (u64)chr), "still slow");
    TEST_EXPECT_EQ(g_intr_stat_calls, 1, "learned once");

    // One whose bytes are made up (/dev/zero, /dev/random) is not, and is not asked.
    g_intr_stat_calls = 0;
    hidx_t made = intr_install_of(p, &g_intr_stored_dev);
    TEST_ASSERT(made >= 0, "install a file whose bytes are made up");
    TEST_ASSERT(!file_is_slow_for_test(p, (u64)made), "made-up bytes never wait");
    TEST_EXPECT_EQ(g_intr_stat_calls, 0, "and no stat is asked");

    // A byte connection stats as a socket (ARCH 8.8.3): netd's data file, devsrv's
    // open connection.
    g_intr_stat_mode  = T_S_IFSOCK | 0666u;
    g_intr_stat_calls = 0;
    hidx_t sock = intr_install(p);
    TEST_ASSERT(sock >= 0, "install a socket file");
    TEST_ASSERT(file_is_slow_for_test(p, (u64)sock), "a socket file is slow");
    TEST_ASSERT(file_is_slow_for_test(p, (u64)sock), "still slow");
    TEST_EXPECT_EQ(g_intr_stat_calls, 1, "learned once");

    // A failing stat: not slow, NOT cached -- the next call asks again and
    // learns the truth once the stat succeeds.
    g_intr_stat_fail  = 1;
    g_intr_stat_mode  = T_S_IFCHR | 0620u;
    g_intr_stat_calls = 0;
    hidx_t flaky = intr_install(p);
    TEST_ASSERT(flaky >= 0, "install a file whose stat fails");
    TEST_ASSERT(!file_is_slow_for_test(p, (u64)flaky), "a failed stat answers not slow");
    TEST_ASSERT(!file_is_slow_for_test(p, (u64)flaky), "and again");
    TEST_EXPECT_EQ(g_intr_stat_calls, 2, "a failure is not cached");
    g_intr_stat_fail = 0;
    TEST_ASSERT(file_is_slow_for_test(p, (u64)flaky),
                "once the stat succeeds, the device is slow");
    TEST_EXPECT_EQ(g_intr_stat_calls, 3, "and the answer is now cached");
    TEST_ASSERT(file_is_slow_for_test(p, (u64)flaky), "cached slow");
    TEST_EXPECT_EQ(g_intr_stat_calls, 3, "no further stat");

    TEST_ASSERT(!file_is_slow_for_test(p, 60u), "a closed fd is not slow");
    TEST_ASSERT(!file_is_slow_for_test(p, ~0ull), "a garbage fd is not slow");

    // A socket is slow because it has a socktab row, whatever its Dev's stat
    // says, and the row is asked before any handle lookup: fd 41 has a row
    // and no handle at all.
    struct viv_socktab *st = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    TEST_ASSERT(st != NULL, "kzalloc socktab");
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) st->s[i].fd = -1;
    TEST_ASSERT(viv_socktab_claim(st, 41, VIV_NET_TCP, 3, VIV_SOCK_CONNECTED, NULL),
                "claim a socket row for fd 41");
    __atomic_store_n(&p->socktab, st, __ATOMIC_RELEASE);
    TEST_ASSERT(file_is_slow_for_test(p, 41u), "a socket (a socktab row) is slow");
    TEST_ASSERT(!file_is_slow_for_test(p, 42u), "a neighbour with no row and no handle is not");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// ---------------------------------------------------------------------------
// The close-by-number sweep (vault dec-2026-10-14-descriptor-slot-reservation):
// every call that can fail after it knows its descriptor's number reserves the
// number, does the failing work, and installs last. Each leg drives a failure
// past the reservation and checks the call published nothing (the table's
// install count), returned its number, and left no row behind.
// ---------------------------------------------------------------------------

static int viv_reserved_count(struct Proc *p) {
    int n = 0;
    for (hidx_t i = 0; i < HANDLE_TEST_LIMIT; i++)
        if (handle_is_reserved(p, i)) n++;
    return n;
}

static u32 viv_row_count(const struct viv_socktab *tab) {
    u32 n = 0;
    for (u32 i = 0; i < VIV_SOCK_MAX; i++)
        if (tab->s[i].state != VIV_SOCK_FREE) n++;
    return n;
}

void test_vivarium_unwinds_publish_nothing(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    if (!p->socktab) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
        TEST_ASSERT(false, "socktab alloc");
    }
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) p->socktab->s[i].fd = -1;

    // pipe2 into an in-range, unmapped array: both numbers are reserved, the
    // copy-out faults, and nothing was installed (the old flow installed both
    // ends and closed them by number: two installs).
    u64 i0     = handle_table_installs(p);
    s64 p2     = viv_pipe2_for_test(p, 0x40000ull, 0);
    u64 i_p2   = handle_table_installs(p) - i0;
    int res_p2 = viv_reserved_count(p);

    // dup and F_DUPFD of a source that carries a socket row but may not be
    // duplicated (a hardware kind): the row is copied onto the reserved
    // number, the dup refuses, and the unwind drops that row and returns the
    // number.
    // The control, one variable away: a duplicable source with a row dups,
    // installs once and gains an alias row -- so the fixture's table has room
    // and the refusals below come from the dup, not an earlier gate.
    hidx_t ls = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
    struct viv_sock le;
    bool ls_row = ls >= 0 &&
                  viv_socktab_claim(p->socktab, (s32)ls, VIV_NET_TCP, 301, VIV_SOCK_FRESH, NULL) &&
                  viv_socktab_get(p->socktab, (s32)ls, &le) &&
                  viv_socktab_set_state(p->socktab, (s32)ls, le.epoch, VIV_SOCK_LISTENING);
    u32 rows_c0 = viv_row_count(p->socktab);
    u64 ic      = handle_table_installs(p);
    s64 d_ok    = viv_dup_for_test(p, (u64)ls);
    u64 i_ok    = handle_table_installs(p) - ic;
    u32 rows_ok = viv_row_count(p->socktab) - rows_c0;

    hidx_t mm = handle_alloc(p, KOBJ_MMIO, RIGHT_READ, NULL);
    bool   mm_row = mm >= 0 && viv_socktab_claim(p->socktab, (s32)mm, VIV_NET_TCP,
                                                 300, VIV_SOCK_FRESH, NULL);
    u32 rows_pre = viv_row_count(p->socktab);
    u64 i1      = handle_table_installs(p);
    s64 d_dup   = viv_dup_for_test(p, (u64)mm);
    s64 d_fcntl = viv_fcntl_for_test(p, (u64)mm, VIV_F_DUPFD, 5);
    u64 i_dup   = handle_table_installs(p) - i1;
    int res_dup = viv_reserved_count(p);
    u32 rows_dup = viv_row_count(p->socktab);

    // accept on the listening row with no /net: the number is reserved before
    // the block, the open fails with its own -1 (no territory; every gate
    // before the reservation answers an errno), and the number comes back.
    u64 i2     = handle_table_installs(p);
    s64 acc    = viv_accept_for_test(p, (u64)ls);
    u64 i_acc  = handle_table_installs(p) - i2;
    int res_acc = viv_reserved_count(p);

    // dup3 onto another call's reserved number: Linux's EBUSY, and the
    // reservation untouched.
    hidx_t rsv   = handle_reserve(p, 0);
    s64    d3    = viv_dup3_for_test(p, (u64)ls, (u64)rsv, 0);
    bool   rsv_k = handle_is_reserved(p, rsv);
    if (rsv_k) handle_unreserve(p, rsv);

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_EXPECT_EQ(p2, -(s64)T_E_FAULT, "pipe2: the copy-out faults");
    TEST_EXPECT_EQ(i_p2, (u64)0, "pipe2: a faulted copy-out installed nothing");
    TEST_EXPECT_EQ(res_p2, 0, "pipe2: and returned both numbers");
    TEST_ASSERT(ls_row, "a listening row");
    TEST_ASSERT(d_ok >= 0, "dup control: a duplicable socket source dups");
    TEST_EXPECT_EQ(i_ok, (u64)1, "dup control: one install");
    TEST_EXPECT_EQ(rows_ok, (u32)1, "dup control: one alias row");
    TEST_ASSERT(mm_row, "dup: the source carries a row");
    TEST_EXPECT_EQ(d_dup, -(s64)T_E_MFILE, "dup: a live but non-duplicable source is EMFILE");
    TEST_EXPECT_EQ(d_fcntl, -(s64)T_E_MFILE, "F_DUPFD: the same");
    TEST_EXPECT_EQ(i_dup, (u64)0, "dup, F_DUPFD: nothing installed");
    TEST_EXPECT_EQ(res_dup, 0, "dup, F_DUPFD: the numbers returned");
    TEST_EXPECT_EQ(rows_dup, rows_pre, "dup, F_DUPFD: the alias rows dropped, the source's kept");
    TEST_EXPECT_EQ(acc, (s64)-1, "accept: past the reservation, the open's own -1");
    TEST_EXPECT_EQ(i_acc, (u64)0, "accept: nothing installed");
    TEST_EXPECT_EQ(res_acc, 0, "accept: the number returned");
    TEST_EXPECT_EQ(d3, -(s64)T_E_BUSY, "dup3 onto a reserved number is EBUSY");
    TEST_ASSERT(rsv_k, "and the reservation is untouched");
}

// vivarium.pipe2_full_table_and_failed_pipe_answer_apart: Linux's pipe2 answers
// EMFILE for a full table and ENFILE, Linux's own answer, for a pipe that cannot
// be made; neither leaves a reserved number behind.
void test_vivarium_pipe2_full_table_and_failed_pipe_answer_apart(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->socktab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    if (!p->socktab) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
        TEST_ASSERT(false, "socktab alloc");
    }
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) p->socktab->s[i].fd = -1;

    u32 was    = pipe_fail_creates_for_test(1);
    s64 failed = viv_pipe2_for_test(p, 0x40000ull, 0);
    u32 left   = pipe_fail_creates_for_test(was);
    int res_f  = viv_reserved_count(p);

    int filled = 0;
    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) filled++;
    s64 full   = viv_pipe2_for_test(p, 0x40000ull, 0);
    int res_m  = viv_reserved_count(p);
    for (int i = 0; i < PROC_HANDLE_LIMIT_LINUX; i++) (void)handle_close(p, (hidx_t)i);

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_EXPECT_EQ(was, 0u, "premise: no pipe refusal was armed");
    TEST_EXPECT_EQ(left, 0u, "premise: the armed refusal was the one this pipe2 met");
    TEST_EXPECT_EQ(failed, -(s64)T_E_NFILE, "a pipe that cannot be made is ENFILE, not EMFILE");
    TEST_EXPECT_EQ(res_f, 0, "and it holds no reserved number");
    TEST_EXPECT_EQ(filled, PROC_HANDLE_LIMIT_LINUX, "premise: the fill took every slot");
    TEST_EXPECT_EQ(full, -(s64)T_E_MFILE, "control: a full table is EMFILE");
    TEST_EXPECT_EQ(res_m, 0, "and it holds no reserved number either");
}

// close() of a reserved number, through the real dispatcher: the hook must not
// drop the row the reserving call has claimed on it (close answers EBADF, as
// Linux's does for a reserved fd). The control, one variable away: the same
// number returned, the close drops the row. bind on the reserved number is
// EBADF too, though its row is FRESH; the control is a live slot with the same
// row, which passes the slot, the row and the state gate and reaches bind's
// address copy (a NULL address: EFAULT, which no earlier gate answers).
static void viv_close_reserved_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    u32 bad = 0;
    self->phenotype = PHENO_LINUX;

    struct viv_socktab *tab = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    if (!tab) { self->phenotype = PHENO_NATIVE; exits("fail"); }
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) tab->s[i].fd = -1;
    __atomic_store_n(&self->socktab, tab, __ATOMIC_RELEASE);

    hidx_t r = handle_reserve(self, 0);
    if (r < 0 || !viv_socktab_claim(tab, (s32)r, VIV_NET_TCP, 400, VIV_SOCK_FRESH, NULL))
        bad |= 1u << 0;

    struct exception_context c;
    struct viv_sock e;

    hidx_t live = handle_alloc(self, KOBJ_MMIO, RIGHT_READ, NULL);
    if (live < 0 || !viv_socktab_claim(tab, (s32)live, VIV_NET_TCP, 401, VIV_SOCK_FRESH, NULL))
        bad |= 1u << 6;
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = VIV_LINUX_BIND;
    c.regs[0] = (u64)live;
    c.regs[2] = 16;
    TEST_SYSCALL_DISPATCH(&c);
    if (c.regs[0] != (u64)-(s64)T_E_FAULT)           bad |= 1u << 7;
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = VIV_LINUX_BIND;
    c.regs[0] = (u64)r;
    c.regs[2] = 16;
    TEST_SYSCALL_DISPATCH(&c);
    if (c.regs[0] != (u64)-(s64)T_E_BADF)            bad |= 1u << 8;
    if (live >= 0) {
        viv_socktab_drop(tab, (s32)live);
        (void)handle_close(self, live);
    }
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = VIV_LINUX_CLOSE;
    c.regs[0] = (u64)r;
    TEST_SYSCALL_DISPATCH(&c);
    if (c.regs[0] != (u64)-(s64)T_E_BADF)            bad |= 1u << 1;
    if (!viv_socktab_get(tab, (s32)r, &e))           bad |= 1u << 2;
    bool still = handle_is_reserved(self, r);
    if (!still)                                      bad |= 1u << 3;

    if (still) handle_unreserve(self, r);
    for (int i = 0; i < 31; i++) c.regs[i] = 0;
    c.regs[8] = VIV_LINUX_CLOSE;
    c.regs[0] = (u64)r;
    TEST_SYSCALL_DISPATCH(&c);
    if (c.regs[0] != (u64)-(s64)T_E_BADF)            bad |= 1u << 4;
    if (viv_socktab_get(tab, (s32)r, &e))            bad |= 1u << 5;

    self->phenotype = PHENO_NATIVE;
    if (bad) {
        uart_puts("    viv_close_reserved_child: failed checks mask ");
        uart_puthex64(bad);
        uart_puts("\n");
    }
    exits(bad ? "fail" : "ok");
}

void test_vivarium_close_keeps_a_reserved_row(void) {
    int pid = rfork(RFPROC, viv_close_reserved_child, NULL);
    TEST_ASSERT(pid > 0, "rfork for the Linux-guest child");
    int status = -1;
    int reaped = wait_pid(&status);
    TEST_EXPECT_EQ(reaped, pid, "wait_pid returned the child");
    TEST_EXPECT_EQ(status, 0,
        "a reserved number: close keeps its row, bind is EBADF; a free one's close drops it");
}

// ARCH 8.8.3, signal(7)'s restart list. A positive list: a call nobody thought about
// answers EINTR, which POSIX allows, rather than re-running with stale arguments.
void test_vivarium_call_restartable(void) {
    u64 args[6] = { 0, 0, 0, 0, 0, 0 };
    static const u64 restarts[] = {
        VIV_LINUX_ACCEPT, VIV_LINUX_ACCEPT4, VIV_LINUX_CONNECT, VIV_LINUX_RECVFROM,
        VIV_LINUX_RECVMSG, VIV_LINUX_SENDTO, VIV_LINUX_SENDMSG, VIV_LINUX_WAIT4,
        VIV_LINUX_READ, VIV_LINUX_READV, VIV_LINUX_WRITE, VIV_LINUX_WRITEV,
        VIV_LINUX_PREAD64, VIV_LINUX_PWRITE64, VIV_LINUX_IOCTL,
    };
    for (u32 i = 0; i < sizeof(restarts) / sizeof(restarts[0]); i++)
        TEST_ASSERT(vivarium_call_restartable(restarts[i], args), "on the list: restarts");

    static const u64 never[] = {
        VIV_LINUX_PPOLL, VIV_LINUX_PSELECT6, VIV_LINUX_NANOSLEEP,
        VIV_LINUX_CLOCK_NANOSLEEP, VIV_LINUX_RT_SIGSUSPEND, VIV_LINUX_RT_SIGTIMEDWAIT,
        VIV_LINUX_CLOSE, 0xfffffu,
    };
    for (u32 i = 0; i < sizeof(never) / sizeof(never[0]); i++)
        TEST_ASSERT(!vivarium_call_restartable(never[i], args), "never restarts");

    TEST_ASSERT(vivarium_call_restartable(VIV_LINUX_FUTEX, args),
                "a futex wait with no timeout re-issues as it stands");
    args[3] = 0x1000u;
    TEST_ASSERT(!vivarium_call_restartable(VIV_LINUX_FUTEX, args),
                "a timed one would owe a restart block with what time is left");
    args[3] = 0;

    args[1] = VIV_F_SETLKW;
    TEST_ASSERT(vivarium_call_restartable(VIV_LINUX_FCNTL, args), "F_SETLKW waits");
    args[1] = VIV_F_OFD_SETLKW;
    TEST_ASSERT(vivarium_call_restartable(VIV_LINUX_FCNTL, args), "F_OFD_SETLKW waits");
    args[1] = VIV_F_GETFD;
    TEST_ASSERT(!vivarium_call_restartable(VIV_LINUX_FCNTL, args), "F_GETFD does not");

    TEST_ASSERT(!vivarium_call_restartable(VIV_LINUX_READ, NULL), "no arguments, no answer");
}

// The guest's poll around the native one, on a call its frame holds and on one it
// does not (K-F6): a disabled entry is inert, a socket is asked through its
// readiness Spoor, and every answer comes back to the entry it belongs to with the
// caller's fd in it. The socket's own fd is a pipe with nothing in it, so an entry
// that lost its readiness Spoor on the way reads 0.
#define VPT_MAX 100u
static struct pollfd g_vpt[VPT_MAX];

static void vpt_fill(u32 n, hidx_t idle, hidx_t full, hidx_t sock) {
    for (u32 i = 0; i < n; i++)
        g_vpt[i] = (struct pollfd){ .fd = i % 7u == 3u ? -1 - (s32)i : idle, .events = POLLIN,
                                    .revents = 0x55 };
    g_vpt[1].fd      = full;                      // below every disabled entry
    g_vpt[8].fd      = full;
    g_vpt[n - 6].fd  = sock;
    g_vpt[n - 1].fd  = 500;                       // not open
}

void test_vivarium_poll_translated_long_and_short(void) {
    static const u32 lengths[2] = { POLL_FEW_NFDS, VPT_MAX };
    struct Proc  *p = proc_alloc();
    struct Spoor *rd[3] = { 0 }, *wr[3] = { 0 };   // idle, with a byte, the socket's readiness
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->phenotype = PHENO_LINUX;
    p->socktab   = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    bool made = p->socktab != NULL;
    for (u32 k = 0; made && k < 3; k++) made = pipe_create(&rd[k], &wr[k]) == 0;
    hidx_t fd[3] = { -1, -1, -1 };
    s64  r[2] = { 0 }, refused = 0, fits = 0, past = 0;
    u32  counted = 0;
    u32  wrong[2] = { 0 }, back[2] = { 0 }, kept = 0, pool0 = 0, pool1 = 0;
    int  refs = 0;
    if (made) {
        for (u32 i = 0; i < VIV_SOCK_MAX; i++) p->socktab->s[i].fd = -1;
        for (u32 k = 0; k < 2; k++) {
            spoor_ref(rd[k]);
            fd[k] = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, rd[k]);
        }
        spoor_ref(rd[0]);
        fd[2] = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, rd[0]);
        static const u8 byte = 1;
        (void)wr[1]->dev->write(wr[1], &byte, 1, 0);
        (void)wr[2]->dev->write(wr[2], &byte, 1, 0);
        struct viv_sock e;
        viv_socktab_claim(p->socktab, (s32)fd[2], VIV_NET_TCP, 9, VIV_SOCK_CONNECTED, NULL);
        viv_socktab_ready_get(p->socktab, (s32)fd[2], &e, NULL);
        spoor_ref(rd[2]);                          // the table's
        made = viv_socktab_ready_install(p->socktab, (s32)fd[2], e.epoch, rd[2]);
        (void)image_cache_evict_idle_for_test();
        pool0 = capacity_pool_charged();
        for (u32 k = 0; k < 2; k++) {
            const u32 n = lengths[k];
            vpt_fill(n, fd[0], fd[1], fd[2]);
            r[k] = viv_poll_translated(p, g_vpt, n, 0);
            for (u32 i = 0; i < n; i++) {
                s16 want = i == 1u || i == 8u || i == n - 6u ? POLLIN : i == n - 1u ? POLLNVAL : 0;
                s32 mine = i == 1u || i == 8u ? fd[1] : i == n - 6u ? fd[2] : i == n - 1u ? 500
                                   : i % 7u == 3u ? -1 - (s32)i : fd[0];
                wrong[k] += g_vpt[i].revents != want;
                back[k]  += g_vpt[i].fd == mine;
            }
        }
        refs  = viv_ready_refs(rd[2]);
        pool1 = capacity_pool_charged();
        const u32 room = capacity_pool_pages() - pool0;
        capacity_pool_park_for_test(room);
        vpt_fill(VPT_MAX, fd[0], fd[1], fd[2]);
        refused = viv_poll_translated(p, g_vpt, VPT_MAX, 0);
        capacity_pool_unpark_for_test(room);
        for (u32 i = 0; i < VPT_MAX; i++) kept += g_vpt[i].revents == 0x55;
        // A page each for the readiness files, the numbers, the slots past the frame and their list.
        const u32 whole = p->page_budget;
        p->page_budget  = 4;
        fits = viv_poll_translated(p, g_vpt, VPT_MAX, 0);
        p->page_budget  = 3;
        past = viv_poll_translated(p, g_vpt, VPT_MAX, 0);
        p->page_budget  = whole;
        counted         = p->call_pages;
    }
    int refs_end = made ? viv_ready_refs(rd[2]) : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    for (u32 k = 0; k < 3; k++) { spoor_clunk(rd[k]); spoor_clunk(wr[k]); }

    TEST_ASSERT(made, "three pipes and a socket");
    for (u32 k = 0; k < 2; k++) {
        TEST_EXPECT_EQ(r[k], 4ll, "the pipe with a byte twice, the ready socket, the number not open");
        TEST_EXPECT_EQ(wrong[k], 0u, "each answer at its own entry, the disabled ones 0");
        TEST_EXPECT_EQ(back[k], lengths[k], "and every fd as the caller gave it");
    }
    TEST_EXPECT_EQ(refs, 2, "the readiness Spoor: the table's reference and this test's");
    TEST_EXPECT_EQ(pool1, pool0, "nothing of the pool is kept");
    TEST_EXPECT_EQ(refused, -(s64)T_E_NOMEM, "without room for its arrays a call is refused");
    TEST_EXPECT_EQ(kept, VPT_MAX, "with the caller's entries untouched");
    TEST_EXPECT_EQ(fits, 4ll, "a page budget of its four pages serves it");
    TEST_EXPECT_EQ(past, -(s64)T_E_NOMEM, "and one of three does not");
    TEST_EXPECT_EQ(counted, 0u, "nothing stays counted");
    TEST_EXPECT_EQ(refs_end, 2, "and no reference taken");
}

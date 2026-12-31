// SYS_PIPE integration tests (P5-fd-pipe).
//
// Exercises the syscall handler's integration of pipe_create +
// handle_alloc + KOBJ_SPOOR release-path discipline. Calls
// `sys_pipe_for_proc(p, ...)` (the SVC handler's core) with a test
// Proc; verifies the resulting handles are
// well-formed KOBJ_SPOOR slots; verifies proc_free's
// handle_table_free walks the table and spoor_clunks each entry
// end-to-end.
//
// Coverage:
//
//   sys_pipe.allocates_two_distinct_spoor_handles
//     Returns 0; two distinct fds; both KOBJ_SPOOR; both have
//     RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER. spoor_total_allocated
//     incremented by 2.
//
//   sys_pipe.proc_free_releases_handles
//     pipe_create's ring + Spoors are released when the Proc is
//     dropped — verifies pipe_total_freed increments by 1 AND
//     spoor_total_freed increments by 2.
//
//   sys_pipe.handle_close_releases_one_end
//     Explicit handle_close on one fd releases that Spoor (drops
//     the ring's ref from 2 to 1) but the other end stays alive.
//     Closing the second fd frees the ring.

#include "test.h"
#include <thylacine/burrow.h>

#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>
#include <thylacine/pipe.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/thread.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>   // #148: struct t_stat + the T_S_IF* type bits
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/seat.h>

#include "../../arch/arm64/exception.h"
#include <thylacine/vma.h>
#include <thylacine/weft.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_wire.h>
#include <thylacine/dev9p.h>
#include <thylacine/image.h>

#include "../../mm/phys.h"
#include "../../arch/arm64/uaccess.h"   // a caller's memory, by its own rights

#include "../../mm/phys.h"

// The boot ramfs Dev — the seekable known-content FS the #37 positioned-I/O
// tests read (/welcome is pinned by tools/build.sh).

// Local copy of the proc-test helpers used by test_handle.c. Kept
// independent so the two test files can be reordered without import
// coupling.
static struct Proc *make_test_proc(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    return p;
}

static void drop_test_proc(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

void test_sys_pipe_allocates_two_distinct_spoor_handles(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 spoor_allocated_before = spoor_total_allocated();

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0,
        "sys_pipe_for_proc returns 0");
    TEST_ASSERT(fd_rd >= 0 && fd_wr >= 0,
        "both fds allocated");
    TEST_ASSERT(fd_rd != fd_wr, "distinct fds");
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_allocated_before, 2ull,
        "two Spoors allocated");

    struct Handle h_rd, h_wr;
    int got_rd = handle_get(p, fd_rd, &h_rd);
    int got_wr = handle_get(p, fd_wr, &h_wr);
    TEST_ASSERT(got_rd == 0 && got_wr == 0,
        "handles installed");
    TEST_EXPECT_EQ((int)h_rd.kind, (int)KOBJ_SPOOR, "rd is KOBJ_SPOOR");
    TEST_EXPECT_EQ((int)h_wr.kind, (int)KOBJ_SPOOR, "wr is KOBJ_SPOOR");
    rights_t expected_rights = RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER;
    TEST_EXPECT_EQ(h_rd.rights, expected_rights, "rd rights");
    TEST_EXPECT_EQ(h_wr.rights, expected_rights, "wr rights");
    TEST_ASSERT(h_rd.obj != h_wr.obj,
        "rd and wr point at distinct Spoors");
    handle_put(&h_rd);
    handle_put(&h_wr);

    drop_test_proc(p);
}

void test_sys_pipe_proc_free_releases_handles(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 pipe_freed_before  = pipe_total_freed();
    u64 spoor_freed_before = spoor_total_freed();

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0,
        "sys_pipe");

    // Drop the Proc. handle_table_free walks both slots; per-kind
    // release calls spoor_clunk for each KOBJ_SPOOR. spoor_clunk
    // routes through devpipe_close which drops the ring's per-end
    // ref. When both refs hit 0, the ring is freed.
    drop_test_proc(p);

    TEST_EXPECT_EQ(pipe_total_freed() - pipe_freed_before, 1ull,
        "proc_free released the pipe ring");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, 2ull,
        "proc_free released both Spoors");
}

// A pipe's ring is user memory: counted in the pool until both ends have gone, whoever
// keeps them, and refused when the pool is full, to all but the system's own.
void test_sys_pipe_ring_comes_out_of_the_pool(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->principal_id = 0x1234u;
    (void)image_cache_evict_idle_for_test();
    hidx_t rd = -1, wr = -1;
    bool warm = sys_pipe_for_proc(p, &rd, &wr) == 0 && handle_close(p, rd) == 0 &&
                handle_close(p, wr) == 0;           // the handle table is there now
    u32  was  = capacity_pool_charged();
    int  mk   = sys_pipe_for_proc(p, &rd, &wr);
    u32  two  = capacity_pool_charged() - was;
    if (mk == 0) (void)handle_close(p, rd);
    u32  one  = capacity_pool_charged() - was;
    if (mk == 0) (void)handle_close(p, wr);
    u32  none = capacity_pool_charged() - was;

    u32  park = capacity_pool_pages() - was - 1u;
    capacity_pool_park_for_test(park);
    u64  made = pipe_total_allocated();
    hidx_t a = -1, b = -1;
    int  full = sys_pipe_for_proc(p, &a, &b);
    bool kept = pipe_total_allocated() == made && capacity_pool_charged() == was + park &&
                !handle_is_reserved(p, 0) && !handle_is_reserved(p, 1);
    p->principal_id = PRINCIPAL_SYSTEM;
    int  tcb  = sys_pipe_for_proc(p, &a, &b);
    p->principal_id = 0x1234u;
    capacity_pool_unpark_for_test(park);
    int  room = sys_pipe_for_proc(p, &rd, &wr);
    drop_test_proc(p);

    TEST_ASSERT(warm && mk == 0 && two == 2, "a ring is two pages of the pool");
    TEST_ASSERT(one == 2 && none == 0, "they go back when the second end closes");
    TEST_EXPECT_EQ(full, -T_E_NOMEM, "with one page left in the pool: ENOMEM");
    TEST_ASSERT(kept, "and nothing was made, charged or reserved");
    TEST_EXPECT_EQ(tcb, 0, "the system's own is never refused");
    TEST_EXPECT_EQ(room, 0, "control: with room, nobody is");
}

// What a program reads in x0 and x1, through the dispatcher.
static volatile s64 g_sp_said[4][2];
static void sp_pipe(volatile s64 *r) {
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[1] = 77;
    x.regs[8] = SYS_PIPE;
    TEST_SYSCALL_DISPATCH(&x);
    r[0] = (s64)x.regs[0];
    r[1] = (s64)x.regs[1];
}
static void sp_asks(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    sp_pipe(g_sp_said[0]);
    u32 was = pipe_fail_creates_for_test(1);
    sp_pipe(g_sp_said[1]);
    (void)pipe_fail_creates_for_test(was);
    hidx_t last = 0, h;
    while ((h = handle_dup(self, (hidx_t)g_sp_said[0][0], RIGHT_READ)) >= 0) last = h;
    sp_pipe(g_sp_said[2]);
    (void)handle_close(self, last);
    sp_pipe(g_sp_said[3]);
    exits("ok");
}

void test_sys_pipe_a_program_reads_the_errno(void) {
    for (int i = 0; i < 8; i++) g_sp_said[i / 2][i % 2] = -7777;
    int pid = rfork(RFPROC, sp_asks, NULL), status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    TEST_ASSERT(g_sp_said[0][0] >= 0 && g_sp_said[0][1] >= 0 && g_sp_said[0][0] != g_sp_said[0][1],
                "control: two ends in x0 and x1");
    TEST_EXPECT_EQ(g_sp_said[1][0], (s64)-T_E_NOMEM, "no memory for the pipe");
    TEST_EXPECT_EQ(g_sp_said[2][0], (s64)-T_E_MFILE, "a full table");
    TEST_EXPECT_EQ(g_sp_said[3][0], (s64)-T_E_MFILE, "or one with a single number left");
    TEST_ASSERT(g_sp_said[1][1] == 77 && g_sp_said[2][1] == 77 && g_sp_said[3][1] == 77,
                "a refusal leaves x1 alone");
}

void test_sys_rw_write_then_read_round_trip(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe");

    // Write a payload through the write fd.
    const u8 payload[] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    s64 wrote = sys_write_for_proc(p, fd_wr, payload, sizeof(payload));
    TEST_EXPECT_EQ(wrote, (s64)sizeof(payload),
        "sys_write_for_proc accepts full payload");

    // Read it back through the read fd.
    u8 got[16] = { 0 };
    s64 nread = sys_read_for_proc(p, fd_rd, got, sizeof(got));
    TEST_EXPECT_EQ(nread, (s64)sizeof(payload),
        "sys_read_for_proc returns payload-length bytes");
    for (size_t i = 0; i < sizeof(payload); i++) {
        TEST_ASSERT(got[i] == payload[i],
            "bytes round-trip in FIFO order");
    }

    drop_test_proc(p);
}

void test_sys_rw_rights_check(void) {
    // sys_lookup_spoor requires RIGHT_READ for read / RIGHT_WRITE
    // for write. SYS_PIPE grants both on both ends, so to test the
    // check we'd need to construct a handle with reduced rights —
    // not possible at v1.0 from kernel test (no sys_handle_reduce
    // syscall). Instead: pass an INVALID fd (out-of-range) and
    // verify both handlers reject it. #100 (ER-3): the code is now EBADF,
    // which is the whole point -- an out-of-range fd is the canonical EBADF.
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    u8 buf[4] = { 0 };
    TEST_EXPECT_EQ(sys_write_for_proc(p, 9999, buf, 4), (s64)(-T_E_BADF),
        "write on out-of-range fd returns -T_E_BADF");
    TEST_EXPECT_EQ(sys_read_for_proc(p, 9999, buf, 4), (s64)(-T_E_BADF),
        "read on out-of-range fd returns -T_E_BADF");

    drop_test_proc(p);
}

void test_sys_rw_zero_length_validates_fd(void) {
    // Zero-length read/write on a valid fd → 0; on a bad fd → -1.
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe");

    TEST_EXPECT_EQ(sys_write_for_proc(p, fd_wr, NULL, 0), 0L,
        "zero-length write returns 0");
    TEST_EXPECT_EQ(sys_read_for_proc(p, fd_rd, NULL, 0), 0L,
        "zero-length read returns 0");

    drop_test_proc(p);
}

void test_sys_rw_read_after_close_returns_eof(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe");

    // Close the write end first. devpipe_close sets write_eof + wakes
    // any sleeping reader; no waiter at this point.
    TEST_EXPECT_EQ(handle_close(p, fd_wr), 0, "close wr");

    // Subsequent read on the (now-empty) pipe with write_eof set
    // returns 0 (EOF) immediately without blocking.
    u8 got[8];
    s64 nread = sys_read_for_proc(p, fd_rd, got, sizeof(got));
    TEST_EXPECT_EQ(nread, 0L, "read returns 0 (EOF) after write end closed");

    drop_test_proc(p);
}

// #100 (ER-3) -- the mirror of read_after_close_returns_eof, and the reason
// this file needs <thylacine/errno.h>.
//
// It asserts the VALUE, not merely "an error": the whole defect was that the
// value was -1. T_E_PIPE (32) has been defined and ABI-pinned since the errno
// scripture landed, but until #100 NOTHING IN THE TREE EMITTED IT -- devpipe_write
// returned a flat -1 beneath a comment claiming "musl's write wrapper translates
// to errno", which no such wrapper does. -1 is what pouch's __syscall_ret treats
// as the generic flat-error sentinel (-> EIO), and what a stock-musl vivarium
// guest reads as errno=1 (-> EPERM). So `!= -1` here would have passed on the
// broken code, and `< 0` would too: only the exact value discriminates.
void test_sys_rw_write_after_read_close_returns_epipe(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe");

    // Close the READ end -- devpipe_close sets read_eof. The write end stays
    // open and valid, so the write reaches devpipe_write's read_eof arm rather
    // than failing at any handle gate (which would answer EBADF and pass a
    // weaker assertion for the wrong reason).
    TEST_EXPECT_EQ(handle_close(p, fd_rd), 0, "close rd");

    const u8 msg[4] = { 'a', 'b', 'c', 'd' };
    TEST_EXPECT_EQ(sys_write_for_proc(p, fd_wr, msg, sizeof(msg)),
        (s64)(-T_E_PIPE),
        "write to a closed-read-end pipe returns -T_E_PIPE, not the flat -1");

    // The value has to survive spoor_write_common's negative-return clamp
    // intact -- that clamp maps anything below -4095 to -T_E_IO, so a Dev
    // errno only reaches EL0 unchanged while it stays inside the window.
    TEST_ASSERT(-T_E_PIPE > -4095,
        "T_E_PIPE is inside the [-4095,-2] errno window the boundary decodes");

    drop_test_proc(p);
}

void test_sys_pipe_dup_spoor_handle_acquires_ref(void) {
    // P5-fd-syscalls: verify handle_dup of a KOBJ_SPOOR exercises the
    // acquire path (spoor_ref) — the dup'd handle has its own
    // reference; closing one doesn't free the underlying Spoor while
    // the other is alive.
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe");

    struct Handle h_rd;
    TEST_ASSERT(handle_get(p, fd_rd, &h_rd) == 0, "handle_get(rd)");
    struct Spoor *rd_spoor = (struct Spoor *)h_rd.obj;
    handle_put(&h_rd);                    // #844: release the borrow before reading ref
    int ref_before = rd_spoor->ref;

    // Dup the read end with reduced rights (RIGHT_READ only — subset
    // of READ|WRITE|TRANSFER granted by SYS_PIPE).
    hidx_t dup_fd = handle_dup(p, fd_rd, RIGHT_READ);
    TEST_ASSERT(dup_fd >= 0 && dup_fd != fd_rd, "handle_dup returned new fd");
    TEST_EXPECT_EQ(rd_spoor->ref, ref_before + 1,
        "handle_dup bumped the Spoor refcount via handle_acquire_obj");

    // Verify the dup'd handle is a KOBJ_SPOOR pointing at the same Spoor.
    struct Handle h_dup;
    TEST_ASSERT(handle_get(p, dup_fd, &h_dup) == 0, "handle_get(dup)");
    TEST_EXPECT_EQ((int)h_dup.kind, (int)KOBJ_SPOOR, "dup'd handle is KOBJ_SPOOR");
    TEST_ASSERT(h_dup.obj == rd_spoor, "dup'd handle points at same Spoor");
    TEST_EXPECT_EQ(h_dup.rights, (rights_t)RIGHT_READ,
        "dup'd handle has reduced rights");
    handle_put(&h_dup);                   // #844: release before the ref==ref_before check

    // Rights elevation must be rejected: dup the reduced-rights dup
    // back to READ|WRITE → -1.
    hidx_t bad = handle_dup(p, dup_fd, RIGHT_READ | RIGHT_WRITE);
    TEST_EXPECT_EQ(bad, -1, "rights elevation in handle_dup is rejected");

    // Close the dup'd handle. The Spoor's ref drops by 1 but stays
    // alive (the original handle still holds a ref).
    TEST_EXPECT_EQ(handle_close(p, dup_fd), 0, "close dup");
    TEST_EXPECT_EQ(rd_spoor->ref, ref_before,
        "close of dup'd handle dropped refcount back to original");

    drop_test_proc(p);
}

// ---------------------------------------------------------------------------
// SYS_ATTACH_9P through its inner (sys_attach_9p_for_proc). The replies wait in
// the server-to-client pipe before the call -- Rversion, then Rattach on tag 0,
// the first tag a fresh session allocates -- and the transport reads exactly one
// frame at a time, so the handshake needs no responder thread. The staging also
// guards the refusal legs: a refusal that regressed would attach and fail its
// assertion instead of blocking the suite on a handshake nobody answers. What
// the attach sent is read back non-blocking, so "nothing sent" is a measured 0.
// ---------------------------------------------------------------------------

enum pa_ends { PA_PIPES, PA_BOGUS_TX, PA_BOGUS_RX, PA_DEVNONE_TX };

struct pa_seen {
    s64  ret;
    bool attached, cape, remote;
    s64  sent;       // bytes written to the client-to-server pipe; < 0: fixture failed
    bool origin, origin_named;   // the root's /proc/<pid>/ns name (dev9p_spoor_origin)
    char origin_dc;
    u32  client_end, server_end; // the session's create ends (M7)
    bool pooled;                 // its cache and its tables are user memory
    u32  cost, left;             // pages the pool counts for it: open, and closed
};
static u32  g_pa_principal = 0x1234u;
static bool g_pa_pool_full;      // the attach finds a pool with nothing left

static int pa_stage(struct Proc *p, hidx_t wr, u8 type, u16 tag) {
    u8 req[P9_HDR_LEN] = { P9_HDR_LEN, 0, 0, 0, type,
                           (u8)(tag & 0xff), (u8)((tag >> 8) & 0xff) };
    u8 resp[64];
    int rlen = canonical_responder(NULL, req, sizeof(req), resp, sizeof(resp));
    if (rlen <= 0) return -1;
    return sys_write_for_proc(p, wr, resp, (u64)rlen) == (s64)rlen ? 0 : -1;
}

static s64 pa_drain(struct Proc *p, hidx_t rd) {
    struct Handle h;
    if (handle_get(p, rd, &h) != 0) return -2;
    spoor_flag_set((struct Spoor *)h.obj, CNONBLOCK);
    handle_put(&h);
    s64 total = 0;
    u8 buf[128];
    for (;;) {
        s64 n = sys_read_for_proc(p, rd, buf, sizeof(buf));
        if (n == -(s64)T_E_AGAIN) return total;
        if (n <= 0) return -3;
        total += n;
    }
}

static const u8 g_pa_aname[SYS_ATTACH_ANAME_MAX + 8] = { '/' };

static struct pa_seen pipe_attach_ex(u64 flags, u64 n_uname, u64 aname_len,
                                     bool null_aname, enum pa_ends ends) {
    struct pa_seen r = { 0x7BAD, false, false, false, -1, false, false, 0, 0xBADu, 0xBADu, false, 0, 0 };
    struct Proc *p = make_test_proc();
    if (!p) return r;
    p->principal_id = g_pa_principal;
    p->primary_gid  = 0x5678u;
    hidx_t c2s_rd = -1, c2s_wr = -1, s2c_rd = -1, s2c_wr = -1;
    if (sys_pipe_for_proc(p, &c2s_rd, &c2s_wr) == 0 &&
        sys_pipe_for_proc(p, &s2c_rd, &s2c_wr) == 0 &&
        pa_stage(p, s2c_wr, P9_TVERSION, P9_NOTAG) == 0 &&
        pa_stage(p, s2c_wr, P9_TATTACH, 0) == 0) {
        u64 tx = (u64)c2s_wr, rx = (u64)s2c_rd;
        if (ends == PA_BOGUS_TX) tx = 9999;
        if (ends == PA_BOGUS_RX) rx = 9999;
        if (ends == PA_DEVNONE_TX) {
            struct Spoor *dn = spoor_alloc(&devnone);
            hidx_t h = dn ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, dn) : -1;
            if (h < 0) { if (dn) spoor_unref(dn); drop_test_proc(p); return r; }
            tx = (u64)h;
        }
        u32 was = capacity_pool_charged(), park = g_pa_pool_full ? capacity_pool_pages() - was : 0;
        if (park) capacity_pool_park_for_test(park);
        r.ret = sys_attach_9p_for_proc(p, tx, rx, null_aname ? NULL : g_pa_aname,
                                       aname_len, n_uname, flags);
        if (park) capacity_pool_unpark_for_test(park);
        r.cost = capacity_pool_charged() - was;
        struct Handle h;
        if (r.ret >= 0 && handle_get(p, (hidx_t)r.ret, &h) == 0) {
            struct dev9p_priv *rp = h.kind == KOBJ_SPOOR
                                        ? dev9p_priv_of((struct Spoor *)h.obj) : NULL;
            r.attached = rp != NULL && rp->client != NULL;
            if (r.attached) {
                r.cape       = rp->client->cape;
                r.remote     = rp->client->remote;
                r.client_end = rp->client->client_end;
                r.server_end = rp->client->server_end;
                r.pooled     = rp->client->larder.pooled && rp->client->session.pooled;
                const struct Path *on = NULL;
                r.origin = dev9p_spoor_origin((struct Spoor *)h.obj, &on, &r.origin_dc);
                r.origin_named = on != NULL;
            }
            handle_put(&h);
        }
        r.sent = pa_drain(p, c2s_rd);
        // The server's end goes first, so the root's Tclunk meets EOF rather
        // than waiting on a reply nobody will send.
        handle_close(p, s2c_wr);
        if (r.ret >= 0) handle_close(p, (hidx_t)r.ret);
        r.left = capacity_pool_charged() - was;
    }
    drop_test_proc(p);
    return r;
}

static struct pa_seen pipe_attach(u64 flags) {
    return pipe_attach_ex(flags, 0, 1, false, PA_PIPES);
}

// Operator vote 2026-09-28 (ARCH 9.6.9): the root a pipe attach mints is named,
// on /proc/<pid>/ns, by the file its session came over -- a pipe, which has no
// name, so the pipe device's spec. Stamped before the fd exists.
void test_sys_attach_9p_names_root_by_its_pipe(void) {
    struct pa_seen r = pipe_attach(0);
    TEST_ASSERT(r.ret >= 0 && r.attached, "a pipe attach attaches");
    TEST_ASSERT(r.origin, "its root carries the name of the file it came over");
    TEST_ASSERT(!r.origin_named, "a pipe has no name");
    TEST_EXPECT_EQ((u64)(u8)r.origin_dc, (u64)(u8)DEVPIPE_DC, "so the root reads the pipe's device spec");
}

// What a user's server is trusted with is a user's memory (larder.a_users_is_user_memory).
void test_sys_attach_9p_whose_cache(void) {
    struct pa_seen user = pipe_attach(0);
    g_pa_principal = PRINCIPAL_SYSTEM;
    struct pa_seen system = pipe_attach(0);
    struct pa_seen caped  = pipe_attach(SYS_ATTACH_9P_CAPE);
    struct pa_seen remote = pipe_attach(SYS_ATTACH_9P_REMOTE);
    g_pa_principal = 0x1234u;
    TEST_ASSERT(user.attached && system.attached && caped.attached && remote.attached, "each attaches");
    TEST_ASSERT(user.pooled, "a user's session caches in the user pool");
    TEST_ASSERT(caped.pooled && remote.pooled, "so does the system's with a server it calls foreign");
    TEST_ASSERT(!system.pooled, "control: the system's own in the reserve");
}

// The session itself, some 70 KiB of the kernel's memory, is the attacher's to pay for.
void test_sys_attach_9p_session_is_paid_for(void) {
    (void)image_cache_evict_idle_for_test();     // a full pool strips them first, and the count drops
    struct pa_seen user = pipe_attach(0);
    g_pa_principal = PRINCIPAL_SYSTEM;
    struct pa_seen system = pipe_attach(0);
    g_pa_principal = 0x1234u;
    g_pa_pool_full = true;
    struct pa_seen full = pipe_attach(0);
    g_pa_pool_full = false;
    TEST_ASSERT(user.attached && system.attached, "both attach");
    TEST_ASSERT(user.cost > (sizeof(struct p9_client) + 4096u) / PAGE_SIZE + THREAD_POOL_PAGES,
                "the pool counts the client, its buffer and a closer's thread");
    TEST_EXPECT_EQ(user.left, 0u, "and has them back when the session ends");
    TEST_EXPECT_EQ(system.cost, 0u, "control: the system's is the reserve's");
    TEST_EXPECT_EQ(full.ret, -(s64)T_E_NOMEM, "with none left the attach is refused");
    TEST_EXPECT_EQ(full.cost, 0u, "and costs nothing");
}

// M7 (IDENTITY-DESIGN 9.7): the kernel does not know the server behind a
// caller-supplied transport, so the session has one recorded end, the attacher.
void test_sys_attach_9p_stamps_attacher_end(void) {
    struct pa_seen r = pipe_attach(0);
    TEST_ASSERT(r.ret >= 0 && r.attached, "a pipe attach attaches");
    TEST_EXPECT_EQ((u64)r.client_end, 0x1234ull, "client end = the attacher");
    TEST_EXPECT_EQ((u64)r.server_end, (u64)PRINCIPAL_INVALID, "no server end");
}

// A program can be its own 9P server, over two pipes, and then answers its own
// Tweft with any id it likes. The kernel knows no Proc behind such a session, so
// a live share the reply names is not claimed and stays its owner's. The control
// is the same session, the same share and the same reply, with the owner stamped
// in as the serving Proc. The owner is the seat service and there is no compositor,
// so nobody's stripes, 0, are the compositor's as well as the session's: the relay
// must not take the one for the other.
void test_sys_attach_9p_claims_no_share(void) {
    proc_test_seat_reset();
    struct Proc *p = make_test_proc(), *owner = make_test_proc();
    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    hidx_t c2s_rd = -1, c2s_wr = -1, s2c_rd = -1, s2c_wr = -1;
    s64 root = -1, guessed = 0, mapped = 0;
    int pins = 0;
    bool unknown = false, stamped = false;
    if (p && owner && v && proc_set_seat_service(owner) == 0) {
        struct p9_weft_geom geom = { weft_share_register(owner, v), (u32)PAGE_SIZE, 8 };
        u8 rweft[64];
        int n = p9_build_rweft(rweft, sizeof(rweft), 0, &geom);   // tag 0: one op at a time
        if (geom.share_id != 0 && n > 0 &&
            sys_pipe_for_proc(p, &c2s_rd, &c2s_wr) == 0 &&
            sys_pipe_for_proc(p, &s2c_rd, &s2c_wr) == 0 &&
            pa_stage(p, s2c_wr, P9_TVERSION, P9_NOTAG) == 0 &&
            pa_stage(p, s2c_wr, P9_TATTACH, 0) == 0)
            root = sys_attach_9p_for_proc(p, (u64)c2s_wr, (u64)s2c_rd, g_pa_aname, 1, 0, 0);
        struct Handle h;
        if (root >= 0 && handle_get(p, (hidx_t)root, &h) == 0) {
            struct dev9p_priv *rp = dev9p_priv_of((struct Spoor *)h.obj);
            unknown = rp != NULL && rp->client->server_stripes == 0;
            if (unknown && sys_write_for_proc(p, s2c_wr, rweft, (u64)n) == n) {
                guessed = sys_weft_map_for_proc(p, (hidx_t)root, 0);
                pins = burrow_handle_count(v);
                p9_client_set_server(rp->client, proc_stripes(owner));
                stamped = sys_write_for_proc(p, s2c_wr, rweft, (u64)n) == n;
                if (stamped) mapped = sys_weft_map_for_proc(p, (hidx_t)root, 0);
            }
            handle_put(&h);
        }
        if (s2c_wr >= 0) handle_close(p, s2c_wr);   // EOF, so the root's Tclunk ends
        if (root >= 0) handle_close(p, (hidx_t)root);
        weft_share_release_owner(owner);
        vma_drain(p);
    }
    proc_test_seat_reset();
    drop_test_proc(p);
    drop_test_proc(owner);
    if (v) burrow_unref(v);
    TEST_ASSERT(unknown, "a session over the caller's pipes has no serving Proc");
    TEST_EXPECT_EQ(guessed, -1, "a live share named by the caller's own reply is refused");
    TEST_EXPECT_EQ(pins, 2, "and is not consumed: the test's reference and the registry's");
    TEST_ASSERT(stamped, "premise: the same reply again");
    TEST_ASSERT(mapped > 0, "control: with its owner as the serving Proc it maps");
}

// SYS_ATTACH_9P's refusals, each before a byte reaches the wire. The admitted
// control is the same call one variable away.
void test_sys_attach_9p_rejection_paths(void) {
    struct pa_seen r = pipe_attach(0);
    TEST_ASSERT(r.ret >= 0 && r.attached, "control: a pipe attach with good arguments attaches");
    TEST_ASSERT(r.sent > 0, "control: the handshake reached the wire");

    r = pipe_attach_ex(0, 0, 1, false, PA_BOGUS_TX);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "a bogus tx fd -> -1, nothing sent");
    r = pipe_attach_ex(0, 0, 1, false, PA_BOGUS_RX);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "a bogus rx fd -> -1, nothing sent");
    r = pipe_attach_ex(0, 0, 1, false, PA_DEVNONE_TX);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "a tx that is not a pipe -> -1, nothing sent");
    r = pipe_attach_ex(0, 0, SYS_ATTACH_ANAME_MAX + 1, false, PA_PIPES);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "an aname over the cap -> -1, nothing sent");
    r = pipe_attach_ex(0, 0, 1, true, PA_PIPES);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "a NULL aname with a length -> -1, nothing sent");
    r = pipe_attach_ex(0, 0x100000000ull, 1, false, PA_PIPES);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "F239: an n_uname past u32 -> -1, nothing sent");
}

// The declarations are the mounter's on the pipe attach (IDENTITY-DESIGN 3.2,
// HAUL-DESIGN 4.8): each flag word marks the session it names and nothing else,
// and every other bit is refused before the wire.
void test_sys_attach_9p_declarations(void) {
    struct pa_seen r = pipe_attach(0);
    TEST_ASSERT(r.ret >= 0 && r.attached, "no flags: attached");
    TEST_ASSERT(!r.cape && !r.remote, "no flags: neither caped nor remote");

    r = pipe_attach(SYS_ATTACH_9P_REMOTE);
    TEST_ASSERT(r.ret >= 0 && r.attached, "REMOTE: attached");
    TEST_ASSERT(r.remote, "REMOTE: the session is declared remote");
    TEST_ASSERT(!r.cape, "REMOTE alone is not the cape");

    r = pipe_attach(SYS_ATTACH_9P_CAPE);
    TEST_ASSERT(r.ret >= 0 && r.attached && r.cape, "CAPE: attached, caped");
    TEST_ASSERT(!r.remote, "CAPE alone does not declare the session remote");

    r = pipe_attach(SYS_ATTACH_9P_CAPE | SYS_ATTACH_9P_REMOTE);
    TEST_ASSERT(r.ret >= 0 && r.attached, "CAPE|REMOTE: attached");
    TEST_ASSERT(r.cape && r.remote, "CAPE|REMOTE: caped and remote (Haul's direct form)");

    r = pipe_attach(SYS_ATTACH_9P_LOOSE);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "LOOSE is /srv-only: refused, nothing sent");
    r = pipe_attach(SYS_ATTACH_9P_LOOSE | SYS_ATTACH_9P_REMOTE);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "REMOTE does not carry LOOSE in");
    r = pipe_attach(0x8u);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "an unknown bit: refused, nothing sent");
    r = pipe_attach(1ull << 32);
    TEST_ASSERT(r.ret == -1 && r.sent == 0, "a high bit is not truncated away");
}

void test_sys_pipe_handle_close_releases_one_end(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 pipe_freed_before  = pipe_total_freed();
    u64 spoor_freed_before = spoor_total_freed();

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe");

    // Close the read end. devpipe_close sets write_eof (no — read_eof;
    // closing the read end means read_eof = true) + walks the poll_list
    // (no waiter; no-op) + drops the ring's per-endpoint ref (2 → 1).
    // Ring is NOT freed yet.
    TEST_EXPECT_EQ(handle_close(p, fd_rd), 0, "close rd");
    TEST_EXPECT_EQ(pipe_total_freed() - pipe_freed_before, 0ull,
        "ring NOT freed after one end close");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, 1ull,
        "one Spoor freed (the rd-end)");

    // Close the write end. Drops the ring's last per-endpoint ref;
    // ring is freed.
    TEST_EXPECT_EQ(handle_close(p, fd_wr), 0, "close wr");
    TEST_EXPECT_EQ(pipe_total_freed() - pipe_freed_before, 1ull,
        "ring freed after second end close");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, 2ull,
        "both Spoors freed");

    drop_test_proc(p);
}

// =============================================================================
// SYS_PREAD / SYS_PWRITE (#37) — positioned byte I/O.
//
// The positioned inners share spoor_read_common / spoor_write_common with the
// cursor path; these tests pin the FOUR properties the sharing must uphold:
// (a) the cursor is never read or advanced by a positioned op, (b) the
// caller's offset is what the Dev sees (asserted against devramfs's known
// /welcome content; the dev9p wire-offset twin lives in test_dev9p.c),
// (c) positioned I/O on a non-seekable Dev is rejected up front (the POSIX
// ESPIPE shape -- a pread on a pipe must NOT silently consume stream data),
// (d) the rights + #81 CWALKONLY gates carry over unchanged.
// =============================================================================

// Walk a file out of the boot ramfs and open it. Returns a REF-OWNED Spoor
// (the caller transfers it to handle_alloc, which ADOPTS the ref).
static struct Spoor *prw_open_ramfs(const char *name) {
    struct Spoor *root = devramfs.attach("");
    if (!root) return NULL;
    const char *names[2] = { "bin", name };
    struct Walkqid *wq = devramfs.walk(root, NULL, names, 2);
    spoor_unref(root);
    if (!wq) return NULL;
    if (wq->nqid != 2) { walkqid_free(wq); return NULL; }
    struct Spoor *f = wq->spoor;
    walkqid_free(wq);
    if (!devramfs.open(f, 0)) { spoor_unref(f); return NULL; }
    return f;
}

void test_sys_prw_pipe_not_seekable(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe");

    u8 buf[8] = { 0 };
    // devpipe has no byte offsets (dev->seekable == false): positioned I/O
    // fails up front instead of silently acting as a cursor-free stream op.
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fd_wr, buf, 8, 0), -1L,
        "pwrite on a pipe rejected (not seekable)");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd_rd, buf, 8, 0), -1L,
        "pread on a pipe rejected (not seekable)");
    // The seekable gate sits BEFORE the len==0 short-circuit, so even the
    // zero-length probe reports the ESPIPE-shaped reject.
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fd_wr, NULL, 0, 0), -1L,
        "zero-length pwrite on a pipe still rejected");
    // A request to a conversation: a pipe is none, and says so rather than ESPIPE.
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fd_wr, buf, 8, (s64)P9_DATA_ASK), (s64)(-T_E_NOTSOCK),
        "a marked pwrite on a pipe");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd_rd, buf, 8, (s64)P9_DATA_ASK), (s64)(-T_E_NOTSOCK),
        "a marked pread on a pipe");

    // The rejects perturbed nothing: the cursor path round-trips.
    const u8 payload[4] = { 1, 2, 3, 4 };
    TEST_EXPECT_EQ(sys_write_for_proc(p, fd_wr, payload, 4), 4L, "write OK");
    u8 got[4] = { 0 };
    TEST_EXPECT_EQ(sys_read_for_proc(p, fd_rd, got, 4), 4L, "read OK");
    TEST_ASSERT(got[0] == 1 && got[3] == 4, "payload intact");

    drop_test_proc(p);
}

// A long transfer whose Proc has used up its bounce budget (K-F2). It is staged out
// of the user pool, whole, for a file and for a conversation. With the pool full a
// file's goes in pieces of the frame's size, a write to its end and a read, which is
// one question here, to the first. A conversation's may be one datagram and is refused
// before the Dev sees it: cut, its tail would be lost and the caller told that all
// went.
#define NR_LEN  ((u64)P9_DATAGRAM_MAX + P9_DATA_ADDR_LEN)
static struct {
    struct Proc *p;
    struct Spoor *file;
    u64    va;
    hidx_t fd[2];                       // a file, a conversation
    s64    budgeted[4], pooled[2][4], full[2][4], few[2][4], unwaited, closed, before, staged;
    u32    budget_held, pool_held, pool_back, cut, unseen, whole, counted, fits, call_end, unwaited_calls;
    u64    bounce_end;
    bool   there, past, last, on;
} g_nr;
static u32  g_nr_calls, g_nr_charged, g_nr_pages;
static long g_nr_len, g_nr_most;
static s64  g_nr_off;

static long nr_io(void *buf, long n, s64 off, bool fill) {
    g_nr_calls++;
    g_nr_len     = n;
    if (n > g_nr_most) g_nr_most = n;
    g_nr_off     = off;
    g_nr_charged = capacity_pool_charged();
    g_nr_pages   = __atomic_load_n(&g_nr.p->call_pages, __ATOMIC_RELAXED);
    if (fill) ((u8 *)buf)[n - 1] = 0x5A;
    return n;
}
static long nr_read(struct Spoor *c, void *buf, long n, s64 off) { (void)c; return nr_io(buf, n, off, true); }
static long nr_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)c;
    return nr_io((void *)buf, n, off, false);
}
static struct Dev g_nr_dev = { .dc = 'n', .name = "noroom", .read = nr_read, .write = nr_write,
                               .seekable = true };

// The four calls on `fd`: SYS_READ, SYS_PREAD, SYS_WRITE, SYS_PWRITE's stages.
static s64 nr_call(hidx_t fd, u32 k) {
    g_nr_calls = 0;
    g_nr_len   = g_nr_most = 0;
    bool at = (k & 1u) != 0;
    return k < 2 ? sys_read_staged(g_nr.p, fd, g_nr.va, NR_LEN, at, at ? 7 : 0)
                 : sys_write_staged(g_nr.p, fd, g_nr.va, NR_LEN, at, at ? 7 : 0);
}

static long nr_legs(void *arg) {
    (void)arg;
    struct Proc *p = g_nr.p;
    const u64 end = g_nr.va + NR_LEN - 1u;
    g_nr.there = test_user_pages_in(g_nr.va, NR_LEN);
    g_nr.past = g_nr.last = g_nr.on = true;
    (void)image_cache_evict_idle_for_test();
    const u32 pool0 = capacity_pool_charged();
    const u32 block = 8u;                // the largest datagram and its header: 32 KiB
    _Static_assert(NR_LEN > 4u * PAGE_SIZE && NR_LEN <= 8u * PAGE_SIZE, "that block");
    // One page short of that block: a write goes on by the frame until what is left
    // fits the next smaller one, and that goes in one.
    const u64 half   = 4u * PAGE_SIZE;
    const u32 frames = (u32)((NR_LEN - half + SYS_RW_STACK - 1u) / SYS_RW_STACK);
    const u64 rest   = NR_LEN - (u64)frames * SYS_RW_STACK;
    _Static_assert(NR_LEN > 4u * PAGE_SIZE + SYS_RW_STACK, "more than one frame before it");
    for (u32 k = 0; k < 4; k++) {
        g_nr.budgeted[k]  = nr_call(g_nr.fd[1], k);
        g_nr.budget_held += g_nr_charged == pool0 && p->bounce_bytes == 0;
    }
    p->bounce_bytes = PROC_BOUNCE_MAX;
    for (u32 i = 0; i < 2; i++)
        for (u32 k = 0; k < 4; k++) {
            u8 z = 0;
            g_nr.there &= uaccess_copy_out(end, &z, 1) == 0;
            g_nr.pooled[i][k] = nr_call(g_nr.fd[i], k);
            g_nr.pool_held += g_nr_charged == pool0 + block;
            g_nr.counted   += g_nr_pages == block && p->call_pages == 0;
            g_nr.pool_back += capacity_pool_charged() == pool0;
            g_nr.whole     += (u64)g_nr_len == NR_LEN;
            g_nr.past      &= g_nr_off == ((k & 1u) ? 7 : g_nr_off);
            g_nr.there     &= uaccess_copy_in(&z, end, 1) == 0;
            g_nr.last      &= k >= 2 || z == 0x5A;
        }
    const u32 room = capacity_pool_pages() - pool0 - (block - 1u);
    capacity_pool_park_for_test(room);
    for (u32 i = 0; i < 2; i++)
        for (u32 k = 0; k < 4; k++) {
            g_nr.full[i][k] = nr_call(g_nr.fd[i], k);
            if (i == 0) g_nr.cut    += g_nr_calls == (k < 2 ? 1u : frames + 1u) &&
                                       g_nr_most == (long)(k < 2 ? SYS_RW_STACK : rest);
            else        g_nr.unseen += g_nr_calls == 0;
            if (i == 0 && k == 3)
                g_nr.on = g_nr_off == 7 + (s64)frames * SYS_RW_STACK;
        }
    capacity_pool_unpark_for_test(room);
    // Room in the pool, and the Proc's calls allowed the block and no more; then less.
    const u32 whole = p->page_budget;
    for (u32 i = 0; i < 2; i++)
        for (u32 k = 0; k < 4; k++) {
            p->page_budget = block;
            g_nr.fits += nr_call(g_nr.fd[i], k) == (s64)NR_LEN && g_nr_calls == 1;
            p->page_budget = block - 1u;
            g_nr.few[i][k] = nr_call(g_nr.fd[i], k);
            g_nr.unseen   += i == 1 && g_nr_calls == 0;
        }
    // What the frame took is short of what was asked, and with O_NONBLOCK that is the
    // answer: the Dev may not know the flag and hold the next piece.
    spoor_flag_set(g_nr.file, CNONBLOCK);
    g_nr.unwaited       = nr_call(g_nr.fd[0], 2);
    g_nr.unwaited_calls = g_nr_calls;
    spoor_flag_clear(g_nr.file, CNONBLOCK);
    p->page_budget  = whole;
    g_nr.call_end   = p->call_pages;
    g_nr.bounce_end = p->bounce_bytes;
    p->bounce_bytes = 0;
    u8 b[8];
    g_nr.closed = sys_write_staged(p, 60, g_nr.va, NR_LEN, false, 0);
    g_nr.before = sys_pread_for_proc(p, g_nr.fd[0], b, sizeof(b), -1);
    g_nr.staged = sys_read_staged(p, g_nr.fd[0], g_nr.va, sizeof(b), true, -1);
    return 0;
}

void test_sys_prw_no_room_for_the_stage(void) {
    for (size_t i = 0; i < sizeof(g_nr); i++) ((u8 *)&g_nr)[i] = 0;
    struct Proc *p = g_nr.p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    bool open = (g_nr.va = test_user_pages(p, NR_LEN)) != 0;
    for (u32 i = 0; open && i < 2; i++) {
        struct Spoor *c = spoor_alloc(&g_nr_dev);
        if (c) c->qid.type = i == 0 ? QTFILE : QTPOLL;
        if (i == 0) g_nr.file = c;
        g_nr.fd[i] = c ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, c) : -1;
        open = g_nr.fd[i] >= 0;
    }
    struct test_caught_leg leg = test_caught_run(open ? p : NULL, nr_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);

    TEST_ASSERT(open, "a file and a conversation, and pages");
    TEST_ASSERT(leg.joined && g_nr.there, "a thread of the Proc's own on them");
    for (u32 k = 0; k < 4; k++) {
        TEST_EXPECT_EQ(g_nr.budgeted[k], (s64)NR_LEN, "within its budget a transfer is whole");
        TEST_EXPECT_EQ(g_nr.pooled[0][k], (s64)NR_LEN, "past it a file's is whole");
        TEST_EXPECT_EQ(g_nr.pooled[1][k], (s64)NR_LEN, "and a conversation's");
        TEST_EXPECT_EQ(g_nr.full[0][k], k < 2 ? (s64)SYS_RW_STACK : (s64)NR_LEN,
                       "with the pool full a file is read in part and written whole");
        TEST_EXPECT_EQ(g_nr.full[1][k], -(s64)T_E_NOMEM, "and a conversation's is refused");
        TEST_EXPECT_EQ(g_nr.few[0][k], g_nr.full[0][k],
                       "past what the Proc's calls may hold a file's is as with the pool full");
        TEST_EXPECT_EQ(g_nr.few[1][k], g_nr.full[1][k], "and so is a conversation's");
    }
    TEST_EXPECT_EQ(g_nr.counted, 8u, "the block is counted on the Proc for as long as the Dev has it");
    TEST_EXPECT_EQ(g_nr.fits, 8u, "a page budget of just that block is enough");
    TEST_EXPECT_EQ(g_nr.call_end, 0u, "and none of it stays counted");
    TEST_EXPECT_EQ(g_nr.budget_held, 4u, "the budget pays, the pool does not, and it is given back");
    TEST_EXPECT_EQ(g_nr.pool_held, 8u, "the pool pays for the block while the Dev has it");
    TEST_EXPECT_EQ(g_nr.pool_back, 8u, "and gets it back");
    TEST_EXPECT_EQ(g_nr.whole, 8u, "the Dev is asked once, for all of it");
    TEST_ASSERT(g_nr.past, "at the caller's offset");
    TEST_ASSERT(g_nr.last, "the last byte read reaches the caller");
    TEST_EXPECT_EQ(g_nr.cut, 4u, "the file's Dev is asked for no more than there is room for");
    TEST_ASSERT(g_nr.on, "each piece where the last one ended");
    TEST_EXPECT_EQ(g_nr.unseen, 8u, "the conversation's sees nothing");
    TEST_EXPECT_EQ(g_nr.bounce_end, (u64)PROC_BOUNCE_MAX, "no budget was taken past its bound");
    TEST_EXPECT_EQ(g_nr.unwaited, (s64)SYS_RW_STACK, "with O_NONBLOCK the first piece is the answer");
    TEST_EXPECT_EQ(g_nr.unwaited_calls, 1u, "and the Dev is not asked for the next");
    TEST_EXPECT_EQ(g_nr.closed, -(s64)T_E_BADF, "a number that is not open");
    TEST_EXPECT_EQ(g_nr.staged, g_nr.before, "a negative offset is what it is without a stage");
}

// A Dev that moves one byte of whatever it is asked for. A write goes on after it, a
// read only of a stored file; and with O_NONBLOCK the count is the answer, for the Dev
// may not know the flag and hold the next one. A file's write is whole there too.
#define SA_LEN 8u
static u32  g_sa_calls;
static u32  g_sa_stop_at;           // its caller's Proc is stopped in this call
static bool g_sa_stored, g_sa_ask;
static struct {
    struct Proc  *p;
    struct Spoor *c;
    hidx_t        fd;
    u64           va;
    s64           rc[8];
    u32           calls[8];
} g_sa;

static void sa_job(bool stopped) {
    irq_state_t s = proc_table_lock_acquire();
    if (stopped) (void)proc_job_stop_proc(g_sa.p);
    else         proc_job_cont_proc(g_sa.p);
    proc_table_lock_release(s);
}

static long sa_io(void) {
    g_sa_calls++;
    if (g_sa_ask) sched_set_need_resched_for_test(smp_cpu_idx_self());
    if (g_sa_calls == g_sa_stop_at) sa_job(true);
    return 1;
}
static long sa_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)n; (void)off;
    *(u8 *)buf = 0x5A;
    return sa_io();
}
static long sa_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)c; (void)buf; (void)n; (void)off;
    return sa_io();
}
static bool sa_stored(struct Spoor *c) { (void)c; return g_sa_stored; }
static struct Dev g_sa_dev = { .dc = 'b', .name = "byter", .read = sa_read, .write = sa_write,
                               .stored = sa_stored };

static bool sa_open(void) {
    for (size_t i = 0; i < sizeof(g_sa); i++) ((u8 *)&g_sa)[i] = 0;
    g_sa.p  = test_caught_proc(/*linux_pheno=*/false);
    g_sa.c  = g_sa.p ? spoor_alloc(&g_sa_dev) : NULL;
    g_sa.fd = g_sa.c ? handle_alloc(g_sa.p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, g_sa.c) : -1;
    g_sa.va = g_sa.fd >= 0 ? test_user_pages(g_sa.p, SA_LEN) : 0;
    return g_sa.va != 0;
}

static long sa_legs(void *arg) {
    (void)arg;
    for (u32 k = 0; k < 8; k++) {
        g_sa_stored = (k & 4u) != 0;
        if (k & 2u) spoor_flag_set(g_sa.c, CNONBLOCK);
        else        spoor_flag_clear(g_sa.c, CNONBLOCK);
        g_sa_calls = 0;
        g_sa.rc[k] = (k & 1u) ? sys_write_staged(g_sa.p, g_sa.fd, g_sa.va, SA_LEN, false, 0)
                              : sys_read_staged(g_sa.p, g_sa.fd, g_sa.va, SA_LEN, false, 0);
        g_sa.calls[k] = g_sa_calls;
    }
    return 0;
}

void test_sys_prw_a_short_answer_goes_on(void) {
    const bool up = sa_open();
    struct test_caught_leg leg = test_caught_run(up ? g_sa.p : NULL, sa_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(g_sa.p, &leg);

    TEST_ASSERT(up && leg.joined, "a Spoor of that Dev, a page and a thread");
    static const u32 want[8] = { 1, SA_LEN, 1, 1, SA_LEN, SA_LEN, SA_LEN, SA_LEN };
    static const char *const what[8] = {
        "a read is one question", "a write goes on to its end",
        "a read with O_NONBLOCK too", "a write with it ends where the room did",
        "a stored file's read goes on", "and its write",
        "O_NONBLOCK is nothing to a file's read", "nor to its write",
    };
    for (u32 k = 0; k < 8; k++) {
        TEST_EXPECT_EQ(g_sa.rc[k], (s64)want[k], what[k]);
        TEST_EXPECT_EQ(g_sa.calls[k], want[k], what[k]);
    }
}

// A call of many steps that never sleeps gives way between them when its CPU is asked
// to reschedule: a syscall body is not preempted (ARCH 8.12), and one call may move
// 2 GiB. The peer is pinned here, so it runs only if the call lets it.
static volatile u32   g_gw_ran;
static volatile bool  g_gw_stop, g_gw_exited;
static struct Thread *g_gw_peer;
static u32            g_gw_seen;

static void gw_peer(void) {
    while (!__atomic_load_n(&g_gw_stop, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&g_gw_ran, 1u, __ATOMIC_RELAXED);
        sched();
    }
    test_kthread_park_terminal(&g_gw_exited);
}

static long gw_call(void *arg) {
    (void)arg;
    struct Thread *me = current_thread();
    const bool there = test_user_pages_in(g_sa.va, SA_LEN);   // no fault may let it in
    me->cpu_pinned        = true;
    g_gw_peer->cpu_pinned = true;
    g_sa_ask       = true;
    me->in_syscall = 1u;                // no preemption from here on
    ready_on(smp_cpu_idx_self(), g_gw_peer);
    s64 rc = sys_write_staged(g_sa.p, g_sa.fd, g_sa.va, SA_LEN, false, 0);
    g_gw_seen = __atomic_load_n(&g_gw_ran, __ATOMIC_RELAXED);
    me->in_syscall = 0u;
    g_sa_ask       = false;
    me->cpu_pinned = false;
    __atomic_store_n(&g_gw_stop, true, __ATOMIC_RELEASE);
    return there ? (long)rc : -99;
}

void test_sys_prw_a_long_call_gives_way(void) {
    const bool up = sa_open();
    g_gw_ran    = g_gw_seen = 0;
    g_gw_stop   = g_gw_exited = false;
    g_sa_stored = false;
    g_gw_peer   = up ? test_kthread_create(gw_peer) : NULL;
    struct test_caught_leg leg = test_caught_run(g_gw_peer ? g_sa.p : NULL, gw_call, NULL, NULL, NULL, false);
    if (leg.joined) TEST_KTHREAD_JOIN(g_gw_peer, &g_gw_exited);
    test_caught_proc_free(g_sa.p, &leg);
    TEST_ASSERT(up && leg.joined, "a Spoor, a page, a peer and a thread");
    TEST_EXPECT_EQ(leg.rc, (long)SA_LEN, "the write is whole");
    TEST_ASSERT(g_gw_seen > 0, "a thread that waits for this CPU ran beside it");
}

// A stop finds a call of many steps between two of them, whatever the Dev did about it:
// a held write's flush puts one off (Thread.stop_held), and a Dev that never sleeps meets
// none. The rest of the call waits for the program to be continued, and is not cut short.
#define SP_AT 3u
static int                     g_sp_tid;
static u32                     g_sp_calls;
static u64                     g_sp_staged;
static struct test_thread_view g_sp_view;

static long sp_call(void *arg) {
    g_sp_tid = current_thread()->tid;
    return (long)(arg ? sys_read_staged(g_sa.p, g_sa.fd, g_sa.va, SA_LEN, false, 0)
                      : sys_write_staged(g_sa.p, g_sa.fd, g_sa.va, SA_LEN, false, 0));
}

static bool sp_look(void *arg) {
    (void)arg;
    g_sp_calls  = g_sa_calls;
    g_sp_staged = __atomic_load_n(&g_sa.p->bounce_bytes, __ATOMIC_RELAXED);
    g_sp_view   = test_thread_view(g_sa.p, g_sp_tid);
    return false;                       // no note: a stop park takes none
}

static void sp_go_on(void *arg) { (void)arg; sa_job(false); }

void test_sys_prw_a_long_call_parks_for_a_stop(void) {
    for (u32 k = 0; k < 2; k++) {
        const bool up = sa_open();
        g_sa_calls   = g_sp_calls = 0;
        g_sa_stored  = k != 0;          // a read goes on only then
        g_sa_stop_at = SP_AT;
        g_sp_view    = (struct test_thread_view){0};
        struct test_caught_leg leg = test_caught_run(up ? g_sa.p : NULL, sp_call, sp_look, sp_go_on,
                                                     k ? (void *)1 : NULL, false);
        g_sa_stop_at = 0;
        const u32 calls = g_sa_calls;
        test_caught_proc_free(g_sa.p, &leg);

        TEST_ASSERT(up && leg.joined, "a Spoor of that Dev, a page and a thread");
        TEST_ASSERT(leg.parked, "the call parks");
        TEST_ASSERT(g_sp_view.on_debug_rendez, "for the stop");
        TEST_EXPECT_EQ(g_sp_calls, SP_AT, "behind the step in which it came");
        TEST_EXPECT_EQ(leg.rc, (long)SA_LEN, "continued, it moves the rest");
        TEST_EXPECT_EQ(calls, SA_LEN, "one step after the other");
    }
}

// A server with a small message takes a long write in many steps. The bytes are staged
// once for all of them: each step is asked of the same block, where the last one ended,
// and for all that is left of it. A stop in between gives the block back, and what is left
// is staged again behind it. A Dev that refuses the rest is asked once, and a caller that
// is to die asks no more. A call longer than a stage takes a second one, and no step of
// it asks for so little that 9P would hold it back, but the last ones.
#define SI_LEN  (5u * PAGE_SIZE + 77u)
#define SI_LONG (SYS_RW_MAX + 10u * PAGE_SIZE)
#define SI_TAKE 3000u
#define SI_FAIL (~0u)
static struct {
    u32 calls, blocks, wrong, short_asks, stop_at, fail_at, die_at;
    u64 len, taken;
    s64 next_off;
    const u8 *next;
} g_si;

static u8 si_byte(u64 i) { return (u8)(i * 7u + (i >> 8)); }

static long si_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)c;
    const u8 *b = buf;
    g_si.calls++;
    if (b != g_si.next) g_si.blocks++;
    const bool last = g_si.taken + (u64)n == g_si.len;
    if (!last && (g_si.len <= SYS_RW_MAX || (u64)n <= DEV9P_WB_STAGE_MAX)) g_si.short_asks++;
    if (off != g_si.next_off) g_si.short_asks++;
    if (g_si.calls == g_si.fail_at) return -T_E_NOSPC;
    const long take = n < (long)SI_TAKE ? n : (long)SI_TAKE;
    for (long i = 0; i < take; i++) g_si.wrong += b[i] != si_byte(g_si.taken + (u64)i);
    g_si.taken   += (u64)take;
    g_si.next     = b + take;
    g_si.next_off = off + take;
    if (g_si.calls == g_si.stop_at) sa_job(true);
    if (g_si.calls == g_si.die_at) g_sa.p->group_exit_msg = "sipper";
    return take;
}
static struct Dev g_si_dev = { .dc = 's', .name = "sipper", .write = si_write, .seekable = true };

static long si_call(void *arg) {
    g_sp_tid = current_thread()->tid;
    for (u64 i = 0; i < g_si.len; i++) {
        const u8 z = si_byte(i);
        if (uaccess_copy_out(g_sa.va + i, &z, 1) != 0) return -99;
    }
    const bool at = arg != NULL;
    g_si.next_off = at ? 7 : 0;
    const s64 rc = sys_write_staged(g_sa.p, g_sa.fd, g_sa.va, g_si.len, at, at ? 7 : 0);
    g_sa.p->group_exit_msg = NULL;      // its thread has to come back to the test
    return (long)rc;
}

void test_sys_prw_a_long_write_is_staged_once(void) {
    static const char *const what[6] = { "at the cursor", "at an offset", "stopped in between", "refused in between",
                                         "to die in between", "longer than a stage" };
    for (u32 k = 0; k < 6; k++) {
        for (size_t i = 0; i < sizeof(g_sa); i++) ((u8 *)&g_sa)[i] = 0;
        for (size_t i = 0; i < sizeof(g_si); i++) ((u8 *)&g_si)[i] = 0;
        g_si.stop_at = k == 2 ? SP_AT : 0u;
        g_si.fail_at = k == 3 ? SP_AT : SI_FAIL;
        g_si.die_at  = k == 4 ? SP_AT : SI_FAIL;
        g_si.len     = k == 5 ? SI_LONG : SI_LEN;
        g_sp_staged  = ~0ull;
        const u32 steps = (u32)((g_si.len + SI_TAKE - 1u) / SI_TAKE);
        g_sa.p  = test_caught_proc(/*linux_pheno=*/false);
        g_sa.c  = g_sa.p ? spoor_alloc(&g_si_dev) : NULL;
        g_sa.fd = g_sa.c ? handle_alloc(g_sa.p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, g_sa.c) : -1;
        g_sa.va = g_sa.fd >= 0 ? test_user_pages(g_sa.p, g_si.len) : 0;
        const bool up = g_sa.va != 0;
        struct test_caught_leg leg = test_caught_run(up ? g_sa.p : NULL, si_call, k == 2 ? sp_look : NULL,
                                                     k == 2 ? sp_go_on : NULL, k == 1 ? (void *)1 : NULL, false);
        test_caught_proc_free(g_sa.p, &leg);

        TEST_ASSERT(up && leg.joined, "a Spoor of that Dev, its pages and a thread");
        TEST_EXPECT_EQ(leg.rc, (long)(k == 3 ? (SP_AT - 1u) * SI_TAKE : k == 4 ? SP_AT * SI_TAKE : g_si.len), what[k]);
        TEST_EXPECT_EQ(g_si.calls, k == 3 || k == 4 ? SP_AT : steps, what[k]);
        TEST_EXPECT_EQ(g_si.wrong, 0u, "each byte once and in its place");
        TEST_EXPECT_EQ(g_si.short_asks, 0u, "each step is asked for all that is left, where the last one ended");
        TEST_EXPECT_EQ(g_si.blocks, k == 2 || k == 5 ? 2u : 1u, "from one stage, and one more behind a stop or its end");
        if (k == 2) TEST_ASSERT(leg.parked, "premise: it was stopped");
        if (k == 2) TEST_EXPECT_EQ(g_sp_staged, 0ull, "and held no stage while it was");
    }
}

// A buffer outside the user half is EFAULT for the positioned twins exactly as
// for SYS_READ / SYS_WRITE (#100); it used to be a flat -1, which a Linux-shaped
// caller reads as EPERM and Pouch as EIO. The control is the same call with an
// in-range buffer: the guard passes it and the free fd answers instead, so an
// EFAULT from the kernel-range leg is the guard's and nobody else's.
void test_sys_prw_bad_buffer_is_efault(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u64 kern_va = 0x0000800000000000ull;   // == UACCESS_USER_VA_TOP
    const u64 user_ok = 0x40000ull;

    s64 rk = sys_pread_for_test(p, 5, kern_va, 1, 0);
    s64 wk = sys_pwrite_for_test(p, 5, kern_va, 1, 0);
    s64 rn = sys_pread_for_test(p, 5, 0, 1, 0);
    s64 wn = sys_pwrite_for_test(p, 5, 0, 1, 0);
    s64 rc = sys_pread_for_test(p, 5, user_ok, 1, 0);
    s64 wz = sys_pwrite_for_test(p, 5, kern_va, 0, 0);
    drop_test_proc(p);

    TEST_EXPECT_EQ(rk, -(s64)T_E_FAULT, "pread into the kernel half is EFAULT");
    TEST_EXPECT_EQ(wk, -(s64)T_E_FAULT, "pwrite from the kernel half is EFAULT");
    TEST_EXPECT_EQ(rn, -(s64)T_E_FAULT, "pread into NULL is EFAULT");
    TEST_EXPECT_EQ(wn, -(s64)T_E_FAULT, "pwrite from NULL is EFAULT");
    TEST_ASSERT(rc < 0 && rc != -(s64)T_E_FAULT,
                "CONTROL: an in-range buffer passes the guard; the free fd refuses");
    TEST_ASSERT(wz < 0 && wz != -(s64)T_E_FAULT,
                "CONTROL: zero length touches no buffer; the free fd refuses");
}

void test_sys_pread_devramfs_offset_and_cursor(void) {
    // /welcome content is pinned by tools/build.sh: "Welcome to Thylacine
    // ramfs.\n" (28 bytes). Offsets are asserted against it.
    struct Spoor *f = prw_open_ramfs("welcome");
    TEST_ASSERT(f != NULL, "open welcome");
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, f);   // adopts the ref
    TEST_ASSERT(fd >= 0, "handle_alloc");

    u8 buf[32];
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 7, 0), 7L, "pread @0");
    TEST_ASSERT(buf[0] == 'W' && buf[6] == 'e', "pread @0 = 'Welcome'");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 4, 2), 4L, "pread @2");
    TEST_ASSERT(buf[0] == 'l' && buf[1] == 'c' && buf[2] == 'o' && buf[3] == 'm',
        "pread @2 = 'lcom'");
    // Past-EOF -> 0. #100 (ER-3): a negative offset and an off+len past
    // INT64_MAX are both EINVAL -- a structurally invalid argument, which is
    // exactly what POSIX names EINVAL for.
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 8, 4096), 0L,
        "pread past EOF returns 0");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 8, -1), (s64)(-T_E_INVAL),
        "negative offset rejected with -T_E_INVAL");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 8,
                                      (s64)0x7FFFFFFFFFFFFFFCLL), (s64)(-T_E_INVAL),
        "off+len past INT64_MAX rejected with -T_E_INVAL");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 8, (s64)P9_DATA_ASK), (s64)(-T_E_NOTSOCK),
        "a request to a conversation finds none here");

    // The cursor is untouched by everything above: a cursor read still
    // starts at byte 0, and a pread BETWEEN cursor reads does not move it.
    TEST_EXPECT_EQ(sys_read_for_proc(p, fd, buf, 4), 4L, "cursor read");
    TEST_ASSERT(buf[0] == 'W' && buf[3] == 'c', "cursor read starts at 0");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fd, buf, 2, 11), 2L, "pread @11");
    TEST_ASSERT(buf[0] == 'T' && buf[1] == 'h', "pread @11 = 'Th'");
    TEST_EXPECT_EQ(sys_read_for_proc(p, fd, buf, 3), 3L, "cursor read 2");
    TEST_ASSERT(buf[0] == 'o' && buf[1] == 'm' && buf[2] == 'e',
        "cursor continued at 4 (pread did not move it)");

    drop_test_proc(p);   // releases the handle -> the Spoor
}

void test_sys_prw_rights_and_walkonly(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    // A WRITE-only handle cannot pread (the RIGHT_READ gate) -- the
    // omode-derived-rights shape (#46 family) applied to the positioned ops.
    struct Spoor *fw = prw_open_ramfs("welcome");
    if (!fw) {
        drop_test_proc(p);
        test_fail("open welcome (w)");
        return;
    }
    hidx_t fdw = handle_alloc(p, KOBJ_SPOOR, RIGHT_WRITE, fw);
    TEST_ASSERT(fdw >= 0, "handle_alloc W-only");
    u8 buf[8];
    // #100 (ER-3): EBADF -- POSIX answers EBADF (not EACCES) when a fd is not
    // open for the requested direction.
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fdw, buf, 8, 0), (s64)(-T_E_BADF),
        "pread on a WRITE-only handle rejected with -T_E_BADF");

    // A READ-only handle cannot pwrite.
    struct Spoor *fr = prw_open_ramfs("welcome");
    TEST_ASSERT(fr != NULL, "open welcome (r)");
    hidx_t fdr = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, fr);
    TEST_ASSERT(fdr >= 0, "handle_alloc R-only");
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fdr, buf, 8, 0), (s64)(-T_E_BADF),
        "pwrite on a READ-only handle rejected with -T_E_BADF");

    // #81: a CWALKONLY (O_PATH) handle does no byte I/O -- positioned
    // included, len 0 included.
    struct Spoor *fo = prw_open_ramfs("welcome");
    TEST_ASSERT(fo != NULL, "open welcome (opath)");
    fo->flag |= CWALKONLY;
    hidx_t fdo = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, fo);
    TEST_ASSERT(fdo >= 0, "handle_alloc walkonly");
    // #100 (ER-3): the CWALKONLY gate answers EBADF on the positioned arms too
    // -- "welcome" is a devramfs file and so IS seekable, meaning these reach
    // the O_PATH gate rather than the (still flat -1) non-seekable arm.
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fdo, buf, 8, 0), (s64)(-T_E_BADF),
        "pread on O_PATH rejected with -T_E_BADF");
    TEST_EXPECT_EQ(sys_pwrite_for_proc(p, fdo, buf, 8, 0), (s64)(-T_E_BADF),
        "pwrite on O_PATH rejected with -T_E_BADF");
    TEST_EXPECT_EQ(sys_pread_for_proc(p, fdo, NULL, 0, 0), (s64)(-T_E_BADF),
        "zero-length pread on O_PATH rejected with -T_E_BADF");

    drop_test_proc(p);
}

// #148: fstat on a pipe end.
//
// POSIX requires fstat to work on ANY valid descriptor. A pipe end is a
// KOBJ_SPOOR, so it clears sys_fstat's kind gate and then reaches its Dev's
// .stat_native -- which devpipe simply did not have, so the call returned -1.
//
// This test asserts the property a CONSUMER depends on, not that a call
// returned 0: the mode's file-type field must be S_IFIFO. `viv` probes exactly
// this to decide whether to endow a container's stdio, and musl's stdio picks
// its buffering mode from it; both need the TYPE, not merely success.
//
// Both ends are checked. They are separate Spoors over one ring, and a fix
// that reached only one would leave the read half answering -1 -- which is the
// half a container's fd 0 lands on.
void test_sys_pipe_fstat_reports_fifo(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    hidx_t fd_rd = -1, fd_wr = -1;
    TEST_EXPECT_EQ(sys_pipe_for_proc(p, &fd_rd, &fd_wr), 0, "sys_pipe_for_proc");

    struct Handle h_rd, h_wr;
    TEST_EXPECT_EQ(handle_get(p, fd_rd, &h_rd), 0, "handle_get rd");
    TEST_EXPECT_EQ(handle_get(p, fd_wr, &h_wr), 0, "handle_get wr");

    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0xAA;
    TEST_EXPECT_EQ(spoor_stat_native((struct Spoor *)h_rd.obj, &st), 0,
        "fstat the READ end succeeds (pre-#148 this returned -1)");
    TEST_EXPECT_EQ(st.mode & T_S_IFMT, T_S_IFIFO,
        "read end reports S_IFIFO");
    TEST_EXPECT_EQ(st.size, 0ull, "a FIFO has no length");
    TEST_EXPECT_EQ(st.nlink, 1u, "a FIFO has one link");

    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0xAA;
    TEST_EXPECT_EQ(spoor_stat_native((struct Spoor *)h_wr.obj, &st), 0,
        "fstat the WRITE end succeeds");
    TEST_EXPECT_EQ(st.mode & T_S_IFMT, T_S_IFIFO,
        "write end reports S_IFIFO");

    // A pipe is NOT a character device, and not a regular file. Asserting the
    // type is exactly S_IFIFO would pass if the field were left zero, so pin
    // the two neighbours a wrong constant would most plausibly land on.
    TEST_ASSERT((st.mode & T_S_IFMT) != T_S_IFCHR, "not a chardev");
    TEST_ASSERT((st.mode & T_S_IFMT) != T_S_IFREG, "not a regular file");

    handle_put(&h_rd);
    handle_put(&h_wr);
    drop_test_proc(p);
}

// A pipe that cannot get both numbers publishes neither: both are reserved
// before either end is installed. The by-number unwind this replaced installed
// the read end, then closed it -- one install, and a window in which a peer
// thread could reuse the number and have its own file closed.
void test_sys_pipe_full_table_publishes_nothing(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);

    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) {}
    int top_closed = handle_close(p, HANDLE_TEST_LIMIT - 1);

    u64    i0 = handle_table_installs(p);
    hidx_t rd = -1, wr = -1;
    int    one     = sys_pipe_for_proc(p, &rd, &wr);
    u64    i_one   = handle_table_installs(p) - i0;
    bool   top_res = handle_is_reserved(p, HANDLE_TEST_LIMIT - 1);
    hidx_t top     = handle_reserve(p, 0);
    if (top >= 0) handle_unreserve(p, top);

    int    mid_closed = handle_close(p, 7);
    u64    i1    = handle_table_installs(p);
    int    two   = sys_pipe_for_proc(p, &rd, &wr);
    u64    i_two = handle_table_installs(p) - i1;

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_EXPECT_EQ(top_closed, 0, "the top slot was freed");
    TEST_EXPECT_EQ(one, -T_E_MFILE, "one free number is not enough for a pipe: EMFILE");
    TEST_EXPECT_EQ(i_one, (u64)0, "the refused pipe installed nothing");
    TEST_ASSERT(!top_res, "and left no reservation behind");
    TEST_EXPECT_EQ((int)top, HANDLE_TEST_LIMIT - 1, "the free number is still free");
    TEST_EXPECT_EQ(mid_closed, 0, "a second number was freed");
    TEST_EXPECT_EQ(two, 0, "two free numbers make a pipe");
    TEST_EXPECT_EQ((int)rd, 7, "the read end takes the lower number");
    TEST_EXPECT_EQ((int)wr, HANDLE_TEST_LIMIT - 1, "the write end the higher");
    TEST_EXPECT_EQ(i_two, (u64)2, "two installs, one per end");
}

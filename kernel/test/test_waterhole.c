// The waterhole (kernel/waterhole.c; ARCH 18.6; docs/BROWSER-IPC-DESIGN.md section 5):
// its bytes, the one time its size is set, who pays for it and until when, and its
// mappings, each through the system calls' own cores. The futex that spaces share in
// it is test_torpor.c's.
//
// A mapping is read where a program reads it: in the leaves of the space's own tree.

#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/dev.h>
#include <thylacine/devproc.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/waterhole.h>

#include <thylacine/vivarium.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/mmu.h"
#include "../../arch/arm64/uaccess.h"
#include "../../mm/slub.h"

#define WH_R   BURROW_PROT_READ
#define WH_RW  (BURROW_PROT_READ | BURROW_PROT_WRITE)

// Kept for the life of the kernel, off its image.
struct wh_buf {
    u8 out[3 * PAGE_SIZE];
    u8 in[3 * PAGE_SIZE];
};
static struct wh_buf *wh_buf(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct wh_buf));
}

static void wh_drop(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}
static struct Proc *wh_proc(u32 budget) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = 0x1234u;
    p->page_budget  = budget;
    if (test_proc_own_account(p)) return p;
    wh_drop(p);
    return NULL;
}
// What p's table counts, what its slots add up to, and what its claims cost its account.
static bool wh_held(struct Proc *p, u32 pages) {
    return handle_held_pages(p) == pages && handle_held_recount(p) == pages &&
           test_proc_retains(p) == pages;
}
// The same for a Proc without a handle, whose mappings are of waterholes that have `pages`.
static bool wh_maps(struct Proc *p, u32 pages) {
    return handle_held_pages(p) == 0 && handle_held_recount(p) == 0 &&
           p->as->shared_map_pages == pages && test_proc_retains(p) == pages;
}
static s64 wh_size(struct Proc *p, hidx_t h, u64 size) {
    return sys_wstat_for_proc(p, h, T_WSTAT_SIZE, 0, 0, 0, size, NULL);
}
static s64 wh_map(struct Proc *p, hidx_t h, u64 off, u64 len, u64 prot) {
    return sys_burrow_map_file_for_proc(p, (u64)h, off, len, prot, BURROW_MAP_SHARED, 0);
}
static bool wh_all(const u8 *b, u32 n, u8 v) {
    for (u32 i = 0; i < n; i++) if (b[i] != v) return false;
    return true;
}
// Every leaf of [va, va + pages) is there and lets EL0 in, for a write if `write`.
static bool wh_leaves(struct AddrSpace *as, u64 va, u32 pages, bool write) {
    for (u32 i = 0; i < pages; i++)
        if (!mmu_user_pte_admits(as, va + (u64)i * PAGE_SIZE, write, false)) return false;
    return true;
}
static bool wh_no_leaf(struct AddrSpace *as, u64 va, u32 pages) {
    for (u32 i = 0; i < pages; i++)
        if (mmu_user_pte_admits(as, va + (u64)i * PAGE_SIZE, false, false)) return false;
    return true;
}

// What a refused or finished call must leave as it was.
struct wh_books {
    u64 holes, burrows, spoors, retained;
    u32 held, shared, keyed, vmas, pages, tables;
    struct test_retained claims;    // one that costs nothing more shows only here
};
static struct wh_books wh_read(struct Proc *p) {
    return (struct wh_books){
        .holes   = waterhole_total_allocated() - waterhole_total_freed(),
        .burrows = burrow_total_created() - burrow_total_destroyed(),
        .spoors  = spoor_total_allocated() - spoor_total_freed(),
        .retained = account_used(account_root(), CLASS_RETAIN),
        .held    = handle_held_pages(p),
        .shared  = p->as->shared_map_pages,
        .keyed   = vma_keyed_count_for_test(p->as),
        .vmas    = p->as->vma_count,
        .pages   = p->as->page_count,
        .tables  = p->as->pgtable_pages,
        .claims  = test_retained_now(),
    };
}
static bool wh_books_are(struct Proc *p, const struct wh_books *b) {
    struct wh_books n = wh_read(p);
    return n.holes == b->holes && n.burrows == b->burrows && n.spoors == b->spoors &&
           n.retained == b->retained &&
           n.held == b->held && n.shared == b->shared && n.keyed == b->keyed &&
           n.vmas == b->vmas && n.pages == b->pages && n.tables == b->tables &&
           handle_held_recount(p) == b->held && test_retained_same(&b->claims);
}

// =============================================================================
// Bytes and size.
// =============================================================================

void test_waterhole_bytes_at_offsets(void) {
    struct Proc *p = wh_proc(100);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u32 size = 3u * PAGE_SIZE - 100u, from = PAGE_SIZE - 7u, n = PAGE_SIZE + 20u;
    for (u32 i = 0; i < sizeof(wh_buf()->out); i++) wh_buf()->out[i] = (u8)(i * 7u + (i >> 8) + 1u);
    s64  h     = sys_waterhole_for_proc(p, size, 0);
    bool cost  = wh_held(p, 3);
    s64  zlen  = sys_pread_for_proc(p, (hidx_t)h, wh_buf()->in, size, 0);
    bool zero  = zlen == (s64)size && wh_all(wh_buf()->in, size, 0);

    // Over both page edges, neither end aligned.
    s64  wr    = sys_pwrite_for_proc(p, (hidx_t)h, wh_buf()->out, n, from);
    s64  rd    = sys_pread_for_proc(p, (hidx_t)h, wh_buf()->in, sizeof(wh_buf()->in), 0);
    bool same  = true;
    for (u32 i = 0; i < n; i++) same = wh_buf()->in[from + i] == wh_buf()->out[i] && same;
    bool round = wh_all(wh_buf()->in, from, 0) && wh_all(wh_buf()->in + from + n, size - from - n, 0);

    s64  last  = sys_pwrite_for_proc(p, (hidx_t)h, wh_buf()->out, 50, (s64)size - 10);
    s64  past  = sys_pwrite_for_proc(p, (hidx_t)h, wh_buf()->out, 1, (s64)size);
    s64  far   = sys_pwrite_for_proc(p, (hidx_t)h, wh_buf()->out, 1, (s64)1 << 40);
    s64  eof   = sys_pread_for_proc(p, (hidx_t)h, wh_buf()->in, 8, (s64)size);
    s64  tail  = sys_pread_for_proc(p, (hidx_t)h, wh_buf()->in, 50, (s64)size - 10);
    bool tails = true;
    for (u32 i = 0; i < 10; i++) tails = wh_buf()->in[i] == wh_buf()->out[i] && tails;
    hidx_t ro  = handle_dup(p, (hidx_t)h, RIGHT_READ);
    s64  row   = sys_pwrite_for_proc(p, ro, wh_buf()->out, 1, 0);
    s64  ror   = sys_pread_for_proc(p, ro, wh_buf()->in, 1, 0);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && cost, "three pages, paid for");
    TEST_ASSERT(zero, "all of it reads as zeros, and a read ends at the size");
    TEST_EXPECT_EQ(wr, (s64)n, "a write over two page edges");
    TEST_ASSERT(rd == (s64)size && same, "reads back byte for byte");
    TEST_ASSERT(round, "and nothing beside it changed");
    TEST_EXPECT_EQ(last, (s64)10, "a write that reaches the end is short");
    TEST_ASSERT(tail == 10 && tails, "with its first bytes there");
    TEST_EXPECT_EQ(past, (s64)-T_E_NOSPC, "one at the end finds no room");
    TEST_EXPECT_EQ(far, (s64)-T_E_NOSPC, "nor does one far past it");
    TEST_EXPECT_EQ(eof, (s64)0, "a read there is the end of the file");
    TEST_ASSERT(ro >= 0 && row == -T_E_BADF && ror == 1, "a read-only handle reads and does not write");
}

// A read longer than a stage goes on to the end: the bytes are there and nothing waits.
// By a buffer, at an offset, and by a Linux vector, whose end is in the second step.
#define WL_SIZE ((u64)SYS_RW_MAX + 2u * PAGE_SIZE + 5u)
#define WL_ROOM ((u64)SYS_RW_MAX + 4u * PAGE_SIZE)
struct wlr { struct Proc *p; hidx_t h; u64 va; s64 rd, eof, at, vec; u32 ends; bool in; };
static struct wlr g_wlr;

static s64 wl_call(u64 nr, u64 a, u64 b, u64 c) {
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = a;
    x.regs[1] = b;
    x.regs[2] = c;
    x.regs[8] = nr;
    TEST_SYSCALL_DISPATCH(&x);
    return (s64)x.regs[0];
}

static bool wl_ends(void) {
    u8 mid[2] = { 0, 0 }, end = 0, z[2] = { 0, 0 };
    bool ok = uaccess_copy_in(mid, g_wlr.va + SYS_RW_MAX - 1u, 2) == 0 &&
              uaccess_copy_in(&end, g_wlr.va + WL_SIZE - 1u, 1) == 0;
    ok = ok && mid[0] == 0xA1 && mid[1] == 0xA2 && end == 0xA3;
    return ok && uaccess_copy_out(g_wlr.va + SYS_RW_MAX - 1u, z, 2) == 0 &&
           uaccess_copy_out(g_wlr.va + WL_SIZE - 1u, z, 1) == 0;
}
static long wl_legs(void *arg) {
    (void)arg;
    g_wlr.in   = test_user_pages_in(g_wlr.va, WL_ROOM);
    g_wlr.rd   = sys_read_staged(g_wlr.p, g_wlr.h, g_wlr.va, WL_ROOM, false, 0);
    g_wlr.ends = wl_ends();
    g_wlr.eof  = sys_read_staged(g_wlr.p, g_wlr.h, g_wlr.va, WL_SIZE, false, 0);
    g_wlr.at   = sys_read_staged(g_wlr.p, g_wlr.h, g_wlr.va, WL_SIZE, true, 0);
    g_wlr.ends += wl_ends();
    const struct { u64 base, len; } iov[2] = { { g_wlr.va, SYS_RW_MAX - 100u },
                                               { g_wlr.va + SYS_RW_MAX - 100u, WL_SIZE } };
    const u64 at = g_wlr.va + WL_ROOM - 128u;
    g_wlr.in = g_wlr.in && uaccess_copy_out(at, iov, sizeof(iov)) == 0 &&
              wl_call(SYS_LSEEK, (u64)g_wlr.h, 0, T_SEEK_SET) == 0;
    g_wlr.p->phenotype = PHENO_LINUX;
    g_wlr.vec          = wl_call(VIV_LINUX_READV, (u64)g_wlr.h, at, 2);
    g_wlr.p->phenotype = PHENO_NATIVE;
    g_wlr.ends += wl_ends();
    return 0;
}

void test_waterhole_a_long_read_is_whole(void) {
    struct Proc *p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    static const u8 mark[3] = { 0xA1, 0xA2, 0xA3 };
    g_wlr = (struct wlr){ .p = p, .va = test_user_pages(p, WL_ROOM) };
    s64  h    = sys_waterhole_for_proc(p, WL_SIZE, 0);
    bool made = g_wlr.va != 0 && h >= 0 &&
                sys_pwrite_for_proc(p, (hidx_t)h, mark, 2, (s64)SYS_RW_MAX - 1) == 2 &&
                sys_pwrite_for_proc(p, (hidx_t)h, mark + 2, 1, (s64)WL_SIZE - 1) == 1;
    g_wlr.h = (hidx_t)h;
    struct test_caught_leg leg = test_caught_run(made ? p : NULL, wl_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);

    TEST_ASSERT(made && leg.joined && g_wlr.in, "a waterhole with three marks, and pages to read it into");
    TEST_EXPECT_EQ(g_wlr.rd, (s64)WL_SIZE, "one read is all of it");
    TEST_EXPECT_EQ(g_wlr.eof, 0ll, "and stands at its end");
    TEST_EXPECT_EQ(g_wlr.at, (s64)WL_SIZE, "at an offset too");
    TEST_EXPECT_EQ(g_wlr.vec, (s64)WL_SIZE, "and by a vector");
    TEST_EXPECT_EQ(g_wlr.ends, 3u, "each with the bytes around the step and the last");
}

// SYS_VECTOR_IO at a position and at the file's own, and what it refuses.
#define WV_AT     1000ll
#define WV_NOTES  24
static struct { struct Proc *p; hidx_t h, ro, path, pipe; u64 va; s64 r[WV_NOTES]; u32 n; bool in; } g_wv;

static int wv_dev_close(struct Spoor *c) { (void)c; return 0; }
static struct Dev g_wv_dev = { .dc = 'h', .name = "a name", .close = wv_dev_close };

static void wv_call(hidx_t fd, u64 at, u64 count, s64 off, u64 flags) {
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = (u64)fd;
    x.regs[1] = at;
    x.regs[2] = count;
    x.regs[3] = (u64)off;
    x.regs[4] = flags;
    x.regs[8] = SYS_VECTOR_IO;
    TEST_SYSCALL_DISPATCH(&x);
    if (g_wv.n < WV_NOTES) g_wv.r[g_wv.n++] = (s64)x.regs[0];
}
static bool wv_same(u64 va, u32 from, u32 n) {
    u8 b[300];
    bool ok = n <= sizeof(b) && uaccess_copy_in(b, va, n) == 0;
    for (u32 i = 0; ok && i < n; i++) ok = b[i] == wh_buf()->out[from + i];
    return ok;
}
static void wv_note(s64 v) {
    if (g_wv.n < WV_NOTES) g_wv.r[g_wv.n++] = v;
}
static long wv_legs(void *arg) {
    (void)arg;
    const u64 W = SYS_VECTOR_WRITE, A = SYS_VECTOR_AT, d = g_wv.va + PAGE_SIZE, in = d + 2048;
    const struct t_vec out[3]  = { { d, 100 }, { 1, 0 }, { d + 100, 200 } };
    const struct t_vec back[2] = { { in + 500, 50 }, { in, 250 } };
    const struct t_vec huge = { d, 1ull << 63 };
    const struct t_vec sum[2] = { { d, (1ull << 63) - 1u }, { d, 2 } };
    const u64 va = g_wv.va, vb = va + sizeof(out), vh = vb + sizeof(back), vs = vh + sizeof(huge);
    g_wv.in = test_user_pages_in(va, 8u * PAGE_SIZE) &&
              uaccess_copy_out(va, out, sizeof(out)) == 0 &&
              uaccess_copy_out(vb, back, sizeof(back)) == 0 &&
              uaccess_copy_out(vh, &huge, sizeof(huge)) == 0 &&
              uaccess_copy_out(vs, sum, sizeof(sum)) == 0 &&
              uaccess_copy_out(d, wh_buf()->out, 300) == 0;
    wv_call(g_wv.h, va, 3, WV_AT, W | A);                   // 0
    wv_call(g_wv.h, vb, 2, WV_AT, A);                       // 1
    wv_note(wv_same(in + 500, 0, 50) && wv_same(in, 50, 250)); // 2
    wv_note(wl_call(SYS_LSEEK, (u64)g_wv.h, 0, T_SEEK_CUR));   // 3
    wv_call(g_wv.h, va, 3, 0, W);                           // 4
    wv_note(wl_call(SYS_LSEEK, (u64)g_wv.h, 0, T_SEEK_CUR));   // 5
    wv_call(g_wv.h, va, 0, 0, W);                           // 6
    wv_call(g_wv.h, va, 1, 0, 4);                           // 7
    wv_call(g_wv.h, va, 1, 5, W);                           // 8
    wv_call(g_wv.h, va, 1, -1, W | A);                      // 9
    wv_call(g_wv.h, vh, 1, 0, A);                           // 10
    wv_call(g_wv.ro, va, 1, 0, W);                          // 11
    wv_call(g_wv.path, va, 1, 0, 0);                        // 12
    wv_call(g_wv.pipe, va, 1, 0, A);                        // 13
    wv_call(g_wv.pipe, va, 0, 0, A);                        // 14
    wv_call(g_wv.h, UACCESS_USER_VA_TOP, 1, 0, 0);          // 15
    // The most entries there can be, of no bytes but for the last, and one more.
    struct t_vec e = { 1, 0 };
    bool put = true;
    for (u32 i = 0; i <= SYS_VECTOR_MAX; i++) {
        if (i == SYS_VECTOR_MAX - 1u) e = (struct t_vec){ in, 7 };
        put = uaccess_copy_out(g_wv.va + 2u * PAGE_SIZE + (u64)i * sizeof(e), &e, sizeof(e)) == 0 && put;
    }
    wv_note(put);                                           // 16
    wv_call(g_wv.h, g_wv.va + 2u * PAGE_SIZE, SYS_VECTOR_MAX, WV_AT, A);      // 17
    wv_call(g_wv.h, g_wv.va + 2u * PAGE_SIZE, SYS_VECTOR_MAX + 1u, WV_AT, A); // 18
    wv_call(g_wv.h, vs, 2, 0, W);                           // 19
    wv_call(g_wv.h, vs, 1, 0, W);                           // 20
    return 0;
}

void test_waterhole_a_vector_is_one_transfer(void) {
    struct Proc *p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    for (u32 i = 0; i < 300; i++) wh_buf()->out[i] = (u8)(i * 7u + (i >> 8) + 1u);
    g_wv.p  = p;
    g_wv.n  = 0;
    g_wv.va = test_user_pages(p, 8u * PAGE_SIZE);
    for (u32 i = 0; i < WV_NOTES; i++) g_wv.r[i] = -7777;
    hidx_t rd = -1, wr = -1;
    g_wv.h    = (hidx_t)sys_waterhole_for_proc(p, 2ull * PAGE_SIZE, 0);
    g_wv.ro   = handle_dup(p, g_wv.h, RIGHT_READ);
    bool made = g_wv.va != 0 && g_wv.h >= 0 && g_wv.ro >= 0 &&
                sys_pipe_for_proc(p, &rd, &wr) == 0;
    g_wv.pipe = rd;
    // A file opened for its name alone.
    struct Spoor *c = made ? spoor_alloc(&g_wv_dev) : NULL;
    if (c) c->flag |= CWALKONLY;
    g_wv.path = c ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, c) : -1;
    made = made && g_wv.path >= 0;
    struct test_caught_leg leg = test_caught_run(made ? p : NULL, wv_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);

    const s64 *r = g_wv.r;
    TEST_ASSERT(made && leg.joined && g_wv.in, "a file, a pipe, and pages with two vectors");
    TEST_EXPECT_EQ(r[0], 300ll, "a write of three buffers at a position, one of them empty");
    TEST_EXPECT_EQ(r[1], 300ll, "a read of two there");
    TEST_EXPECT_EQ(r[2], 1ll, "each byte in its place");
    TEST_EXPECT_EQ(r[3], 0ll, "neither moved the file's own position");
    TEST_EXPECT_EQ(r[4], 300ll, "a write without one");
    TEST_EXPECT_EQ(r[5], 300ll, "goes on from there");
    TEST_EXPECT_EQ(r[6], 0ll, "no buffers at all: 0");
    TEST_EXPECT_EQ(r[7], (s64)-T_E_INVAL, "another flag");
    TEST_EXPECT_EQ(r[8], (s64)-T_E_INVAL, "a position that the flags do not ask for");
    TEST_EXPECT_EQ(r[9], (s64)-T_E_INVAL, "one below 0");
    TEST_EXPECT_EQ(r[10], (s64)-T_E_INVAL, "lengths past what an answer can say");
    TEST_EXPECT_EQ(r[11], (s64)-T_E_BADF, "a write through a read-only handle");
    TEST_EXPECT_EQ(r[12], (s64)-T_E_BADF, "a file opened for its name alone");
    TEST_EXPECT_EQ(r[13], -1ll, "a pipe has no positions, as SYS_PREAD says it");
    TEST_EXPECT_EQ(r[14], -1ll, "nor has it for no bytes");
    TEST_EXPECT_EQ(r[15], (s64)-T_E_FAULT, "an array outside the caller's half");
    TEST_ASSERT(r[16] == 1 && r[17] == 7, "SYS_VECTOR_MAX entries are read to the last");
    TEST_EXPECT_EQ(r[18], (s64)-T_E_INVAL, "and one more is too many");
    TEST_EXPECT_EQ(r[19], (s64)-T_E_INVAL, "a sum past what an answer can say, though the first buffer ends nowhere");
    TEST_EXPECT_EQ(r[20], (s64)-T_E_FAULT, "which alone is a bad address");
}

void test_waterhole_size_is_set_once(void) {
    struct Proc *p = wh_proc(100), *kid = wh_proc(100);
    if (!p || !kid) { wh_drop(p); wh_drop(kid); TEST_ASSERT(false, "proc_alloc"); return; }
    s64    h     = sys_waterhole_for_proc(p, 0, 0);
    bool   none  = wh_held(p, 0);
    s64    rd    = sys_pread_for_proc(p, (hidx_t)h, wh_buf()->in, 8, 0);
    s64    wr    = sys_pwrite_for_proc(p, (hidx_t)h, wh_buf()->out, 8, 0);
    s64    map   = wh_map(p, (hidx_t)h, 0, PAGE_SIZE, WH_R);
    s64    big   = wh_size(p, (hidx_t)h, (u64)WATERHOLE_PAGES_MAX * PAGE_SIZE + 1);
    s64    over  = wh_size(p, (hidx_t)h, 101ull * PAGE_SIZE);
    bool   still = wh_held(p, 0);
    hidx_t ro    = handle_dup(p, (hidx_t)h, RIGHT_READ);
    s64    rosz  = wh_size(p, ro, PAGE_SIZE);

    // Another table names it: that Proc would hold pages it was never counted for.
    int  copied  = handle_table_copy_into(kid, p);
    s64  busy    = wh_size(p, (hidx_t)h, 5000);
    s64  busyk   = wh_size(kid, (hidx_t)h, 5000);
    bool clean   = wh_held(p, 0) && wh_held(kid, 0);
    (void)handle_close(kid, (hidx_t)h);
    (void)handle_close(kid, ro);

    s64  set     = wh_size(p, (hidx_t)h, 5000);
    bool two     = wh_held(p, 2);
    s64  again   = wh_size(p, (hidx_t)h, 5000);
    s64  other   = wh_size(p, (hidx_t)h, 5001);
    s64  zero    = wh_size(p, (hidx_t)h, 0);
    bool two2    = wh_held(p, 2);
    s64  full    = sys_pread_for_proc(p, ro, wh_buf()->in, sizeof(wh_buf()->in), 0);
    // Both numbers joined one ring when it got its size.
    (void)handle_close(p, (hidx_t)h);
    bool one     = wh_held(p, 2);
    (void)handle_close(p, ro);
    bool gone    = wh_held(p, 0);

    s64  born    = sys_waterhole_for_proc(p, 5000, 0);
    s64  same    = wh_size(p, (hidx_t)born, 5000);
    s64  diff    = wh_size(p, (hidx_t)born, 4096);
    wh_drop(kid);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && none, "one without a size costs nothing");
    TEST_ASSERT(rd == 0 && wr == -T_E_NOSPC, "holds nothing");
    TEST_EXPECT_EQ(map, (s64)-T_E_INVAL, "and has nothing to map");
    TEST_EXPECT_EQ(big, (s64)-T_E_INVAL, "a size past the largest");
    TEST_EXPECT_EQ(over, (s64)-T_E_NOMEM, "a size past what the Proc may hold");
    TEST_ASSERT(still, "each refused, and nothing counted");
    TEST_EXPECT_EQ(rosz, (s64)-T_E_BADF, "a read-only handle sets no size");
    TEST_ASSERT(copied == 2 && busy == -T_E_BUSY && busyk == -T_E_BUSY, "nor does anyone while two Procs hold it");
    TEST_ASSERT(clean, "and neither pays");
    TEST_ASSERT(set == 0 && two, "alone again, the Proc sets it and pays, once for two numbers");
    TEST_EXPECT_EQ(again, (s64)0, "the same size again is no change");
    TEST_ASSERT(other == -T_E_INVAL && zero == -T_E_INVAL && two2, "another is refused");
    TEST_EXPECT_EQ(full, (s64)5000, "the other number sees the size");
    TEST_ASSERT(one && gone, "and pays until the last of the two closes");
    TEST_ASSERT(born >= 0 && same == 0 && diff == -T_E_INVAL, "a size given at birth is as final");
}

// =============================================================================
// Who pays, and until when.
// =============================================================================

void test_waterhole_refusals_publish_nothing(void) {
    struct Proc *p = wh_proc(10);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64  keep = sys_waterhole_for_proc(p, 4ull * PAGE_SIZE, 0);
    struct wh_books was = wh_read(p);
    u64  free0 = test_free_pages_settled();
    u64  inst  = handle_table_installs(p);
    s64  flag = sys_waterhole_for_proc(p, PAGE_SIZE, 1ull << 40);
    s64  big  = sys_waterhole_for_proc(p, (u64)WATERHOLE_PAGES_MAX * PAGE_SIZE + 1, 0);
    s64  wrap = sys_waterhole_for_proc(p, ~0ull, 0);
    s64  over = sys_waterhole_for_proc(p, 7ull * PAGE_SIZE, 0);
    bool same = wh_books_are(p, &was) && handle_table_installs(p) == inst;
    u64  free1 = test_free_pages_settled();
    s64  fits = sys_waterhole_for_proc(p, 6ull * PAGE_SIZE, SYS_HANDLE_CLOSE_ON_EXEC);
    bool ten  = wh_held(p, 10) && handle_get_cloexec(p, (hidx_t)fits) == 1 &&
                handle_get_cloexec(p, (hidx_t)keep) == 0;
    (void)handle_close(p, (hidx_t)fits);
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) { }
    s64  full = sys_waterhole_for_proc(p, PAGE_SIZE, 0);
    bool four = wh_held(p, 4);
    wh_drop(p);

    TEST_ASSERT(keep >= 0, "four pages of ten");
    TEST_EXPECT_EQ(flag, (s64)-T_E_INVAL, "an unknown flag");
    TEST_ASSERT(big == -T_E_INVAL && wrap == -T_E_INVAL, "a size past the largest");
    TEST_EXPECT_EQ(over, (s64)-T_E_NOMEM, "a size past the limit");
    TEST_ASSERT(same, "no refusal made, counted or installed anything");
    TEST_EXPECT_EQ(free1, free0, "or kept a page");
    TEST_ASSERT(fits >= 0 && ten, "control: one that just fits, close-on-exec as asked");
    TEST_ASSERT(full == -T_E_MFILE && four, "into a full table: EMFILE, nothing counted");
}

// The file's memory goes with its last handle, whoever still has the Spoor.
void test_waterhole_goes_with_the_last_handle(void) {
    struct Proc *p = wh_proc(1000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64    h  = sys_waterhole_for_proc(p, 64ull * PAGE_SIZE, 0);
    hidx_t d  = handle_dup(p, (hidx_t)h, RIGHT_READ);
    struct Handle in_call = { 0 };
    bool got  = handle_get(p, (hidx_t)h, &in_call) == 0;
    (void)handle_close(p, (hidx_t)h);
    struct Burrow *m = got ? waterhole_memory(in_call.obj) : NULL;
    bool held = m != NULL && wh_held(p, 64);
    if (m) burrow_unref(m);
    u64  free0 = test_free_pages_settled();
    u64  dead0 = burrow_total_destroyed();
    (void)handle_close(p, d);
    u64  back  = test_free_pages_settled() - free0;
    u64  dead  = burrow_total_destroyed() - dead0;
    bool none  = wh_held(p, 0);
    u8   b[4];
    long rd   = got ? devwaterhole.read(in_call.obj, b, sizeof(b), 0) : 0;
    long wr   = got ? devwaterhole.write(in_call.obj, b, sizeof(b), 0) : 0;
    struct Burrow *after = got ? waterhole_memory(in_call.obj) : NULL;
    if (after) burrow_unref(after);
    if (got) handle_put(&in_call);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && d >= 0 && got && held, "with a handle left the memory is there");
    TEST_ASSERT(none, "with none the Proc stops paying");
    TEST_EXPECT_EQ(dead, (u64)1, "because the memory is gone");
    TEST_ASSERT(back >= 64u, "and its pages are free, though a call has the file");
    TEST_ASSERT(rd == -T_E_BADF && wr == -T_E_BADF && !after, "which finds its descriptor closed");
}

// =============================================================================
// Mappings.
// =============================================================================

// A map of three MiB crosses a page table. Every leaf is there before the call returns,
// so no touch faults, and none can fail.
void test_waterhole_map_installs_every_page(void) {
    struct Proc *p = wh_proc(2000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u32 n = 769;
    s64  h   = sys_waterhole_for_proc(p, (u64)n * PAGE_SIZE - 5, 0);
    struct wh_books was = wh_read(p);
    s64  w   = wh_map(p, (hidx_t)h, 0, (u64)n * PAGE_SIZE - 5, WH_RW);
    bool all = w > 0 && wh_leaves(p->as, (u64)w, n, true);
    bool cnt = p->as->shared_map_pages == n && vma_keyed_count_for_test(p->as) == 1u;
    bool own = p->as->page_count - p->as->pgtable_pages == was.pages - was.tables;
    s64  r   = wh_map(p, (hidx_t)h, 0, (u64)n * PAGE_SIZE, WH_R);
    bool ror = r > 0 && wh_leaves(p->as, (u64)r, n, false) &&
               !mmu_user_pte_admits(p->as, (u64)r, true, false) &&
               !mmu_user_pte_admits(p->as, (u64)r, false, true);

    // Page i of the mapping is page i of the file, on both sides of the table's edge.
    bool put = true, see = true;
    for (u32 i = 0; w > 0 && r > 0 && i < n; i += 64) {
        u32 v = 0xC0DE0000u + i, a = 0, b = 0;
        put = mmu_cross_proc_write(p->as->pgtable_root, (u64)w + (u64)i * PAGE_SIZE, &v, 4) == 4 && put;
        see = mmu_cross_proc_read(p->as->pgtable_root, (u64)r + (u64)i * PAGE_SIZE, &a, 4) == 4 &&
              sys_pread_for_proc(p, (hidx_t)h, (u8 *)&b, 4, (s64)i * PAGE_SIZE) == 4 &&
              a == v && b == v && see;
    }
    s64  ur  = r > 0 ? sys_burrow_detach_for_proc(p, (u64)r, (u64)n * PAGE_SIZE) : -1;
    s64  uw  = w > 0 ? sys_burrow_detach_for_proc(p, (u64)w, (u64)n * PAGE_SIZE) : -1;
    bool off = w > 0 && wh_no_leaf(p->as, (u64)w, n) && wh_books_are(p, &was);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && w > 0 && all, "every page of the mapping is there, writable");
    TEST_ASSERT(cnt, "counted as shared-in memory, and as a mapping with a shared futex key");
    TEST_ASSERT(own, "and not as the space's own pages, but for its tables");
    TEST_ASSERT(ror, "a read-only mapping admits reads alone");
    TEST_ASSERT(put && see, "a store through one mapping is seen in the other and in the file");
    TEST_ASSERT(ur == 0 && uw == 0 && off, "unmapping gives everything back");
}

void test_waterhole_map_rights(void) {
    struct Proc *p = wh_proc(100);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64    h   = sys_waterhole_for_proc(p, 2ull * PAGE_SIZE, 0);
    hidx_t ro  = handle_dup(p, (hidx_t)h, RIGHT_READ);
    hidx_t wo  = handle_dup(p, (hidx_t)h, RIGHT_WRITE);
    struct wh_books was = wh_read(p);
    s64  rw    = wh_map(p, ro, 0, PAGE_SIZE, WH_RW);
    s64  w1    = wh_map(p, wo, 0, PAGE_SIZE, WH_R);
    s64  w2    = wh_map(p, wo, 0, PAGE_SIZE, WH_RW);
    s64  x1    = wh_map(p, (hidx_t)h, 0, PAGE_SIZE, BURROW_PROT_READ | BURROW_PROT_EXEC);
    s64  x2    = wh_map(p, (hidx_t)h, 0, PAGE_SIZE, BURROW_PROT_EXEC);
    s64  wx    = wh_map(p, (hidx_t)h, 0, PAGE_SIZE, WH_RW | BURROW_PROT_EXEC);
    bool same  = wh_books_are(p, &was);
    s64  r     = wh_map(p, ro, 0, 2ull * PAGE_SIZE, WH_R);
    s64  up    = r > 0 ? sys_burrow_protect_for_proc(p, (u64)r, 2ull * PAGE_SIZE, WH_RW, 0) : 0;
    s64  upx   = r > 0 ? sys_burrow_protect_for_proc(p, (u64)r, 2ull * PAGE_SIZE,
                                                      BURROW_PROT_READ | BURROW_PROT_EXEC, 0) : 0;
    s64  down  = r > 0 ? sys_burrow_protect_for_proc(p, (u64)r, 2ull * PAGE_SIZE, 0, 0) : 0;
    s64  drop  = r > 0 ? sys_burrow_decommit_for_proc(p, (u64)r, 2ull * PAGE_SIZE) : 0;
    bool stay  = r > 0 && wh_leaves(p->as, (u64)r, 2, false) &&
                 !mmu_user_pte_admits(p->as, (u64)r, true, false);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && ro >= 0 && wo >= 0, "fixture");
    TEST_EXPECT_EQ(rw, (s64)-T_E_ACCES, "no writable map through a read-only handle");
    TEST_ASSERT(w1 == -T_E_ACCES && w2 == -T_E_ACCES, "no map at all through a write-only one");
    TEST_ASSERT(x1 == -T_E_ACCES && x2 == -T_E_ACCES && wx == -T_E_ACCES, "never an executable one");
    TEST_ASSERT(same, "and no refusal left anything");
    TEST_ASSERT(r > 0 && up == -T_E_ACCES && upx < 0, "a mapping gains no right later");
    TEST_ASSERT(down == -T_E_ACCES && drop < 0, "nor loses one, nor its pages");
    TEST_ASSERT(stay, "it stays as it was made");
}

void test_waterhole_map_words(void) {
    struct Proc *p = wh_proc(100);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64    h    = sys_waterhole_for_proc(p, 3ull * PAGE_SIZE - 9, 0);
    hidx_t e[2] = { -1, -1 };
    s64    hy   = sys_hypha_for_proc(p, 0, 0, e);
    struct wh_books was = wh_read(p);
    const u64 at = 0x0000000010000000ull, sh = BURROW_MAP_SHARED, fd = (u64)h, P = PAGE_SIZE;
    s64 r[] = {
        sys_burrow_map_file_for_proc(p, fd, 0, P, WH_R, sh | BURROW_MAP_FIXED, at),
        sys_burrow_map_file_for_proc(p, fd, 0, P, WH_R, sh | BURROW_MAP_FIXED, 0),
        sys_burrow_map_file_for_proc(p, fd, 0, P, WH_R, sh, at),
        sys_burrow_map_file_for_proc(p, fd, 0, P, WH_R, sh | 4u, 0),
        wh_map(p, (hidx_t)h, 0, P, BURROW_PROT_WRITE),
        wh_map(p, (hidx_t)h, 0, P, 0),
        wh_map(p, (hidx_t)h, 0, P, 1ull << 40),
        wh_map(p, (hidx_t)h, 0, 0, WH_R),
        wh_map(p, (hidx_t)h, 1, P, WH_R),
        wh_map(p, (hidx_t)h, 0, 3 * P + 1, WH_R),
        wh_map(p, (hidx_t)h, P, 2 * P + 1, WH_R),
        wh_map(p, (hidx_t)h, 3 * P, 1, WH_R),
        wh_map(p, (hidx_t)h, 0, ~0ull, WH_R),
        wh_map(p, (hidx_t)h, ~0ull - P + 1, P, WH_R),
    };
    s64  other = wh_map(p, e[0], 0, P, WH_R);
    s64  plain = sys_burrow_map_file_for_proc(p, fd, 0, P, WH_R, 0, 0);
    s64  none  = wh_map(p, 77, 0, P, WH_R);
    s64  anon  = sys_burrow_map_file_for_proc(p, (u64)-1, 0, P, WH_R, sh, 0);
    bool same  = wh_books_are(p, &was);
    s64  last  = wh_map(p, (hidx_t)h, 2 * P, 1, WH_R);
    bool lastl = last > 0 && wh_leaves(p->as, (u64)last, 1, false);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && hy == 0, "fixture");
    for (u32 i = 0; i < sizeof(r) / sizeof(r[0]); i++)
        TEST_EXPECT_EQ(r[i], (s64)-T_E_INVAL, "a word that means nothing: EINVAL");
    TEST_EXPECT_EQ(other, (s64)-T_E_NODEV, "a file that has no memory of its own");
    TEST_EXPECT_EQ(plain, (s64)-T_E_NODEV, "a waterhole without the flag");
    TEST_ASSERT(none == -T_E_BADF && anon == -T_E_BADF, "no file at all");
    TEST_ASSERT(same, "and nothing was mapped or counted");
    TEST_ASSERT(last > 0 && lastl, "control: the last page, for one byte of it");
}

// Another mapping where one just was: every CPU that read the old one reads the new.
// The two readers stay in the Proc, so nothing but the unmap's own invalidate can
// have dropped what they hold; the old memory is still there to be read by mistake.
#define WS_READERS 2u
#define WS_PAGES   192u
static u64           g_ws_va;
static volatile u32  g_ws_phase, g_ws_ticket;
static volatile u32  g_ws_done[WS_READERS], g_ws_bad[WS_READERS][2];
static volatile bool g_ws_exited[WS_READERS];

static void ws_reader(void) {
    u32 me = __atomic_fetch_add(&g_ws_ticket, 1u, __ATOMIC_ACQ_REL);
    for (u32 phase = 1; phase <= 2; phase++) {
        while (__atomic_load_n(&g_ws_phase, __ATOMIC_ACQUIRE) < phase) sched();
        u32 bad = 0;
        for (u32 i = 0; i < WS_PAGES; i++) {
            u32 w = 0;
            if (uaccess_load_u32(g_ws_va + (u64)i * PAGE_SIZE, &w) != 0 || w != (phase << 16 | i))
                bad++;
        }
        g_ws_bad[me][phase - 1] = bad;
        __atomic_store_n(&g_ws_done[me], phase, __ATOMIC_RELEASE);
    }
    test_thread_park_terminal(&g_ws_exited[me]);
}
static bool ws_phase(u32 phase, u32 readers) {
    __atomic_store_n(&g_ws_phase, phase, __ATOMIC_RELEASE);
    bool all = true;
    for (u32 i = 0; i < readers; i++) {
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_ws_done[i], __ATOMIC_ACQUIRE) >= phase);
        all = __atomic_load_n(&g_ws_done[i], __ATOMIC_ACQUIRE) >= phase && all;
    }
    return all;
}

void test_waterhole_no_stale_page(void) {
    struct Proc *p = wh_proc(2000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u64 len = (u64)WS_PAGES * PAGE_SIZE;
    s64  h[2];
    bool ok = true;
    for (u32 f = 0; f < 2; f++) {
        h[f] = sys_waterhole_for_proc(p, len, 0);
        for (u32 i = 0; i < WS_PAGES; i++) {
            u32 w = (f + 1u) << 16 | i;
            ok = sys_pwrite_for_proc(p, (hidx_t)h[f], (const u8 *)&w, 4, (s64)i * PAGE_SIZE) == 4 && ok;
        }
    }
    s64  a = wh_map(p, (hidx_t)h[0], 0, len, WH_R);
    g_ws_va = (u64)a;
    g_ws_phase = g_ws_ticket = 0;
    u32  readers = 0;
    for (u32 i = 0; i < WS_READERS; i++) {
        g_ws_done[i] = 0; g_ws_exited[i] = false;
        g_ws_bad[i][0] = g_ws_bad[i][1] = ~0u;
        struct Thread *t = ok && a > 0 ? thread_create(p, ws_reader) : NULL;
        if (t) { readers++; ready(t); }
    }
    bool one = ws_phase(1, readers);
    s64  un  = a > 0 ? sys_burrow_detach_for_proc(p, (u64)a, len) : -1;
    s64  b   = wh_map(p, (hidx_t)h[1], 0, len, WH_R);
    bool two = ws_phase(2, readers);
    for (u32 i = 0; i < readers; i++) test_thread_join_last(p, &g_ws_exited[i]);
    bool gone = test_proc_threads_freed(p);
    if (gone) wh_drop(p);

    TEST_ASSERT(ok && a > 0 && readers == WS_READERS, "fixture: two waterholes, two readers");
    TEST_ASSERT(un == 0 && b == a, "the second is mapped where the first was");
    TEST_ASSERT(one && two && gone, "both readers read twice and left");
    TEST_ASSERT(g_ws_bad[0][0] == 0 && g_ws_bad[1][0] == 0, "control: first the first one's pages");
    TEST_EXPECT_EQ(g_ws_bad[0][1] + g_ws_bad[1][1], 0u, "then only the second one's");
}

// Both ways a mapping waits for the other CPUs once for many leaves.
void test_waterhole_map_waits_by_the_run(void) {
    struct Proc *p = wh_proc(2000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u32 n = 1024;
    s64  h  = sys_waterhole_for_proc(p, (u64)n * PAGE_SIZE, 0);
    g_user_tlbi_owner_for_test = current_thread();
    u64  w0 = g_user_tlbi_waits_for_test;
    s64  va = wh_map(p, (hidx_t)h, 0, (u64)n * PAGE_SIZE, WH_RW);
    u64  w1 = g_user_tlbi_waits_for_test;
    const u32 tables = p->as->pgtable_pages;
    bool in = va > 0 && wh_leaves(p->as, (u64)va, n, true);
    s64  un = va > 0 ? sys_burrow_detach_for_proc(p, (u64)va, (u64)n * PAGE_SIZE) : -1;
    u64  w2 = g_user_tlbi_waits_for_test;
    const u32 freed = tables - p->as->pgtable_pages;
    g_user_tlbi_owner_for_test = NULL;
    bool out = va > 0 && wh_no_leaf(p->as, (u64)va, n);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && in && un == 0 && out, "1024 pages mapped and unmapped");
    // Eight runs of 128 and a table's edge in two of them. Then three pieces of 256 leaves
    // ahead of the hold, each with a wait for each table it is in, one wait for the leaves the
    // hold takes, and each table that goes.
    u64 ahead = 0;
    for (u64 at = (u64)va, len = 256ull * PAGE_SIZE, i = 0; i < 3; i++, at += len)
        ahead += ((at + len - 1) >> 21) - (at >> 21) + 1u;
    TEST_ASSERT(w1 - w0 >= 8u && w1 - w0 <= 10u, "a map waits once a run");
    TEST_ASSERT(freed >= 3u, "fixture: the unmap gives tables back");
    TEST_EXPECT_EQ(w2 - w1, ahead + 1u + freed, "an unmap once for the leaves of a piece, and once for each table it frees");
}

// A part of a waterhole keeps all of it alive, so it counts as all of it, and goes whole.
void test_waterhole_part_counts_the_whole(void) {
    struct Proc *p = wh_proc(100);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64  h    = sys_waterhole_for_proc(p, 8ull * PAGE_SIZE, 0);
    u32  mark = 0xFEED0003u;
    (void)sys_pwrite_for_proc(p, (hidx_t)h, (const u8 *)&mark, 4, 3 * (s64)PAGE_SIZE);
    s64  a    = wh_map(p, (hidx_t)h, 3ull * PAGE_SIZE, 2ull * PAGE_SIZE, WH_RW);
    u32  one  = p->as->shared_map_pages, seen = 0;
    long rd   = a > 0 ? mmu_cross_proc_read(p->as->pgtable_root, (u64)a, &seen, 4) : 0;
    s64  b    = wh_map(p, (hidx_t)h, 0, PAGE_SIZE, WH_R);
    u32  two  = p->as->shared_map_pages, keyed = vma_keyed_count_for_test(p->as);
    s64  half = a > 0 ? sys_burrow_detach_for_proc(p, (u64)a, PAGE_SIZE) : 0;
    s64  hal2 = a > 0 ? sys_munmap_range_for_proc(p, (u64)a + PAGE_SIZE, PAGE_SIZE) : 0;
    bool kept = a > 0 && wh_leaves(p->as, (u64)a, 2, true) && p->as->shared_map_pages == two;
    s64  ua   = a > 0 ? sys_munmap_range_for_proc(p, (u64)a, 2ull * PAGE_SIZE) : -1;
    u32  left = p->as->shared_map_pages, kleft = vma_keyed_count_for_test(p->as);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && a > 0 && b > 0, "two parts mapped");
    TEST_ASSERT(rd == 4 && seen == mark, "a part starts at its offset");
    TEST_ASSERT(one == 8u && two == 16u && keyed == 2u, "each counts eight pages");
    TEST_ASSERT(half < 0 && hal2 == -T_E_ACCES && kept, "half a mapping cannot go");
    TEST_ASSERT(ua == 0 && left == 8u && kleft == 1u, "a whole one gives its eight back");
}

void test_waterhole_map_outlives_the_handle(void) {
    struct Proc *p = wh_proc(1000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u32 n = 32;
    s64  h    = sys_waterhole_for_proc(p, (u64)n * PAGE_SIZE, 0);
    s64  va   = wh_map(p, (hidx_t)h, 0, (u64)n * PAGE_SIZE, WH_RW);
    u64  dead0 = burrow_total_destroyed();
    (void)handle_close(p, (hidx_t)h);
    bool paid = wh_maps(p, n);
    u32  v = 0xA11CEu, got = 0;
    long wr = va > 0 ? mmu_cross_proc_write(p->as->pgtable_root, (u64)va + 5 * PAGE_SIZE, &v, 4) : 0;
    long rd = va > 0 ? mmu_cross_proc_read(p->as->pgtable_root, (u64)va + 5 * PAGE_SIZE, &got, 4) : 0;
    u64  live = burrow_total_destroyed() - dead0;
    u64  free0 = test_free_pages_settled();
    s64  un   = va > 0 ? sys_burrow_detach_for_proc(p, (u64)va, (u64)n * PAGE_SIZE) : -1;
    u64  back = test_free_pages_settled() - free0;
    u64  dead = burrow_total_destroyed() - dead0;
    wh_drop(p);

    TEST_ASSERT(h >= 0 && va > 0 && paid, "without a handle the mapping is still counted");
    TEST_ASSERT(live == 0 && wr == 4 && rd == 4 && got == v, "and still works");
    TEST_ASSERT(un == 0 && dead == 1, "the last mapping takes the memory with it");
    TEST_ASSERT(back >= n, "and its pages are free");
}

// What a mapping costs its account: nothing beside a descriptor, and the whole waterhole,
// once, while any part is mapped without one.
void test_waterhole_map_pays_retention(void) {
    struct test_retained was = test_retained_now();
    struct Proc *p = wh_proc(1000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 h = sys_waterhole_for_proc(p, 5ull * PAGE_SIZE, 0);
    u64 base = test_proc_retains(p);
    static const char *const step[] = { "retain_hold", "retain_unit", "retain_member" };
    unsigned refused = 0;
    for (unsigned i = 0; h >= 0 && i < 3; i++) {
        struct wh_books books = wh_read(p);
        kmem_cache_test_refuse(step[i], 0);
        s64 no = wh_map(p, (hidx_t)h, 0, PAGE_SIZE, WH_RW);
        if (kmem_cache_test_refused() && no == -T_E_NOMEM && wh_books_are(p, &books))
            refused++;
    }
    s64 a = h >= 0 ? wh_map(p, (hidx_t)h, 0, PAGE_SIZE, WH_RW) : -1;
    u64 one = test_proc_retains(p);
    s64 b = h >= 0 ? wh_map(p, (hidx_t)h, 2ull * PAGE_SIZE, 2ull * PAGE_SIZE, WH_R) : -1;
    bool shut = h >= 0 && handle_close(p, (hidx_t)h) == 0;
    u64 two = test_proc_retains(p);
    s64 ua = a > 0 ? sys_burrow_detach_for_proc(p, (u64)a, PAGE_SIZE) : -1;
    u64 left = test_proc_retains(p);
    s64 ub = b > 0 ? sys_burrow_detach_for_proc(p, (u64)b, 2ull * PAGE_SIZE) : -1;
    u64 none = test_proc_retains(p);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && base == 5u, "a waterhole of five pages, which its descriptor pays for");
    TEST_EXPECT_EQ(refused, 3u, "a mapping whose claim is refused changes nothing");
    TEST_ASSERT(a > 0 && one == 5u, "a page of it costs nothing more");
    TEST_ASSERT(b > 0 && shut && two == 5u, "and without the descriptor pays for five");
    TEST_ASSERT(ua == 0 && left == 5u, "nor does the first going give anything back");
    TEST_ASSERT(ub == 0 && none == 0u, "the last does");
    TEST_ASSERT(test_retained_same(&was), "and nothing is left");
}

// The second page table is refused: the leaves so far, the first tables, the count and
// the mapping go, and with room the same call works.
void test_waterhole_map_unwinds(void) {
    struct Proc *p = wh_proc(2000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u32 n = 1024;                           // more than one table holds
    s64  h = sys_waterhole_for_proc(p, (u64)n * PAGE_SIZE, 0);
    struct Handle hd = { 0 };
    struct Burrow *v = handle_get(p, (hidx_t)h, &hd) == 0 ? waterhole_memory(hd.obj) : NULL;
    if (hd.obj) handle_put(&hd);
    int  refs = v ? burrow_total_refs(v) : -1;
    struct wh_books was = wh_read(p);
    u32  budget = p->as->page_budget;
    // The mapping must fit the budget as well; only its tables are to be short of room.
    bool filled = addrspace_charge_pages(p->as, n, false);
    was = wh_read(p);
    bool clean = true, nomem = true;
    u32  refused = 0;
    s64  va = -1;
    for (u32 room = 0; room < 8 && va < 0; room++) {
        p->as->page_budget = p->as->page_count + room;
        va = wh_map(p, (hidx_t)h, 0, (u64)n * PAGE_SIZE, WH_RW);
        if (va > 0) break;
        refused++;
        nomem = va == -T_E_NOMEM && nomem;
        clean = wh_books_are(p, &was) && v && burrow_total_refs(v) == refs && clean;
    }
    p->as->page_budget = budget;
    bool all = va > 0 && wh_leaves(p->as, (u64)va, n, true);
    if (filled) addrspace_uncharge_pages(p->as, n);
    if (v) burrow_unref(v);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && v != NULL && filled, "fixture");
    TEST_ASSERT(refused >= 4u, "refused at each table it needs, the second leaf table too");
    TEST_ASSERT(nomem, "each time ENOMEM");
    TEST_ASSERT(clean, "with everything given back");
    TEST_ASSERT(all, "and with room for its tables it is mapped whole");
}

void test_waterhole_map_limit(void) {
    struct Proc *p = wh_proc(100);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64  h  = sys_waterhole_for_proc(p, 4ull * PAGE_SIZE, 0);
    s64  h1 = sys_waterhole_for_proc(p, PAGE_SIZE, 0);
    const u32 other = p->as->page_budget - 4u;
    bool ch = addrspace_charge_shared_map(p->as, other, false);
    s64  at = wh_map(p, (hidx_t)h, 0, PAGE_SIZE, WH_R);
    struct wh_books was = wh_read(p);
    s64  past = wh_map(p, (hidx_t)h1, 0, PAGE_SIZE, WH_R);
    bool same = wh_books_are(p, &was);
    s64  un   = at > 0 ? sys_burrow_detach_for_proc(p, (u64)at, PAGE_SIZE) : -1;
    s64  now  = wh_map(p, (hidx_t)h1, 0, PAGE_SIZE, WH_R);
    if (ch) addrspace_uncharge_shared_map(p->as, other);
    u32  left = p->as->shared_map_pages;
    wh_drop(p);

    TEST_ASSERT(h >= 0 && h1 >= 0 && ch, "fixture: four pages short of the limit");
    TEST_ASSERT(at > 0, "a page of a four-page waterhole reaches it");
    TEST_ASSERT(past == -T_E_NOMEM && same, "one page more is refused, and nothing changed");
    TEST_ASSERT(un == 0 && now > 0 && left == 1u, "and fits when the first has gone");
}

// Made, mapped and closed again and again: the mappings are what is left, and they
// must fit the page budget, which nothing else would ask about them. A surface is asked the same.
void test_waterhole_map_within_the_budget(void) {
    struct Proc *p = wh_proc(16);
    TEST_ASSERT(p != NULL, "proc_alloc");
    u32  budget = p->as->page_budget;
    p->as->page_budget = 16;
    s64  va[3];
    bool made = true;
    struct wh_books was = wh_read(p);
    for (u32 i = 0; i < 3; i++) {
        s64 h = sys_waterhole_for_proc(p, 8ull * PAGE_SIZE, 0);
        if (i == 2) was = wh_read(p);
        va[i] = wh_map(p, (hidx_t)h, 0, 8ull * PAGE_SIZE, WH_RW);
        if (i == 2 && va[2] < 0) made = wh_books_are(p, &was) && made;
        made = h >= 0 && handle_close(p, (hidx_t)h) == 0 && made;
    }
    bool two  = wh_maps(p, 16);
    bool surf = addrspace_charge_shared_map(p->as, 1u, false);
    if (surf) addrspace_uncharge_shared_map(p->as, 1u);
    s64  h    = sys_waterhole_for_proc(p, 8ull * PAGE_SIZE, 0);
    p->principal_id = PRINCIPAL_SYSTEM;
    s64  tcb  = wh_map(p, (hidx_t)h, 0, 8ull * PAGE_SIZE, WH_RW);
    p->principal_id = 0x1234u;
    p->as->page_budget = budget;
    s64  room = wh_map(p, (hidx_t)h, 0, 8ull * PAGE_SIZE, WH_RW);
    wh_drop(p);

    TEST_ASSERT(made && va[0] > 0 && va[1] > 0 && two, "two of eight pages, and no handle left");
    TEST_EXPECT_EQ(va[2], (s64)-T_E_NOMEM, "a third is past the budget of sixteen");
    TEST_ASSERT(!surf, "and so is one page that somebody else paid for");
    TEST_ASSERT(tcb > 0, "but nothing of the system's own");
    TEST_ASSERT(room > 0, "control: with a larger budget it is mapped");
}

// A child would map memory nobody counted for it.
void test_waterhole_fork_refused_while_mapped(void) {
    struct Proc *p = wh_proc(100);
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64  h   = sys_waterhole_for_proc(p, 2ull * PAGE_SIZE, 0);
    struct AddrSpace *open = addrspace_clone(p->as, false);
    bool can = open != NULL;
    if (open) addrspace_unref(open);
    s64  va  = wh_map(p, (hidx_t)h, 0, 2ull * PAGE_SIZE, WH_RW);
    struct wh_books was = wh_read(p);
    struct AddrSpace *kid = addrspace_clone(p->as, false);
    bool no  = kid == NULL;
    if (kid) addrspace_unref(kid);
    bool same = wh_books_are(p, &was) && va > 0 && wh_leaves(p->as, (u64)va, 2, true);
    s64  un  = va > 0 ? sys_burrow_detach_for_proc(p, (u64)va, 2ull * PAGE_SIZE) : -1;
    struct AddrSpace *then = addrspace_clone(p->as, false);
    bool can2 = then != NULL;
    if (then) addrspace_unref(then);
    wh_drop(p);

    TEST_ASSERT(h >= 0 && can, "a handle alone does not stop a fork");
    TEST_ASSERT(va > 0 && no, "a mapping does");
    TEST_ASSERT(same, "and the parent's is untouched");
    TEST_ASSERT(un == 0 && can2, "without it the space can be copied again");
}

// Two Procs, two addresses, one memory; and what an operator is shown of it.
void test_waterhole_two_spaces_one_memory(void) {
    struct Proc *p = wh_proc(100), *q = wh_proc(100);
    if (!p || !q) { wh_drop(p); wh_drop(q); TEST_ASSERT(false, "proc_alloc"); return; }
    s64  h   = sys_waterhole_for_proc(p, 2ull * PAGE_SIZE, 0);
    int  cp  = handle_table_copy_into(q, p);
    bool pay = wh_held(p, 2) && wh_held(q, 2);
    s64  pad = sys_burrow_attach_for_proc(q, 16ull * PAGE_SIZE);
    s64  a   = wh_map(p, (hidx_t)h, 0, 2ull * PAGE_SIZE, WH_RW);
    s64  b   = wh_map(q, (hidx_t)h, 0, 2ull * PAGE_SIZE, WH_RW);
    u32  x = 0x1111AAAAu, y = 0x2222BBBBu, gx = 0, gy = 0;
    bool io  = a > 0 && b > 0 &&
               mmu_cross_proc_write(p->as->pgtable_root, (u64)a + 8, &x, 4) == 4 &&
               mmu_cross_proc_write(q->as->pgtable_root, (u64)b + PAGE_SIZE, &y, 4) == 4 &&
               mmu_cross_proc_read(q->as->pgtable_root, (u64)b + 8, &gx, 4) == 4 &&
               mmu_cross_proc_read(p->as->pgtable_root, (u64)a + PAGE_SIZE, &gy, 4) == 4;
    // The maker leaves; the other goes on.
    wh_drop(p);
    u32  gz = 0, gw = 0;
    bool on  = b > 0 && mmu_cross_proc_read(q->as->pgtable_root, (u64)b + 8, &gz, 4) == 4 &&
               sys_pread_for_proc(q, (hidx_t)h, (u8 *)&gw, 4, PAGE_SIZE) == 4;
    wh_drop(q);

    TEST_ASSERT(h >= 0 && cp == 1 && pay, "each holder pays for the whole");
    TEST_ASSERT(pad > 0 && a > 0 && b > 0 && a != b, "mapped at two addresses");
    TEST_ASSERT(io && gx == x && gy == y, "each sees what the other wrote");
    TEST_ASSERT(on && gz == x && gw == y, "and goes on when the maker has gone");
}

// Making a large one takes as long as its size says: it gives its CPU away as it goes,
// and ends with a thread that is to die.
static volatile bool g_wl[6];
static void wl_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const size_t few = 64 * PAGE_SIZE, many = 600 * PAGE_SIZE;
    g_wl[0] = test_beside_start();
    struct Burrow *v = burrow_create_waterhole(few, true);
    g_wl[1] = v && !test_beside_ran();
    if (v) burrow_unref(v);
    v = burrow_create_waterhole(many, true);
    g_wl[2] = v && test_beside_ran();
    if (v) burrow_unref(v);

    __atomic_store_n(&self->group_exit_msg, "killed", __ATOMIC_RELEASE);
    v = burrow_create_waterhole(many, true);
    g_wl[3] = v == NULL;
    if (v) burrow_unref(v);
    v = burrow_create_waterhole(few, true);
    g_wl[4] = v != NULL;
    if (v) burrow_unref(v);
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
    v = burrow_create_waterhole(many, true);
    g_wl[5] = v != NULL;
    if (v) burrow_unref(v);
    exits("ok");
}

void test_waterhole_making_one_gives_way(void) {
    for (u32 i = 0; i < 6; i++) g_wl[i] = false;
    u64 live = burrow_total_created() - burrow_total_destroyed();
    int pid = rfork(RFPROC, wl_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    TEST_ASSERT(pid > 0 && got == pid && st == 0 && g_wl[0] && beside,
                "a child made some, with a thread queued beside it");
    TEST_ASSERT(g_wl[1], "control: 64 pages are made in one go");
    TEST_ASSERT(g_wl[2], "600 let the thread beside it run");
    TEST_ASSERT(g_wl[3], "a thread that is to die makes no 600");
    TEST_ASSERT(g_wl[4] && g_wl[5], "control: it makes 64, and 600 when it is not");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

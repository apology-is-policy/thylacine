// Offer and claim (kernel/mycelium.c; I-4; ARCH 18.6; docs/BROWSER-IPC-DESIGN.md
// section 6): what crosses and with which rights, every refusal, every way an offer
// ends, who pays for its files until then, and the system calls.
//
// The Procs are made here and run nothing, but for the two tests that say so. Every
// test compares the books before and after: an offer that lost a file, or kept one,
// shows there whatever else it did.

#include "test.h"

#include <thylacine/burrow.h>
#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/hypha.h>
#include <thylacine/memaccount.h>
#include <thylacine/mycelium.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/waterhole.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uaccess.h"
#include "../../mm/slub.h"

#define MY_R    RIGHT_READ
#define MY_RW   (RIGHT_READ | RIGHT_WRITE)
#define MY_RWT  (RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER)
#define MY_ANY  (~0ull)

static struct t_offer_file g_my_of[SYS_OFFER_FILES_MAX + 1];
static struct t_claim_file *fx_my_cf(void) {
    static void *slot;
    return test_fixture(&slot, (SYS_OFFER_FILES_MAX + 1) * sizeof(struct t_claim_file));
}
static struct Spoor       *g_my_got[SYS_OFFER_FILES_MAX + 1];
static bool                g_my_told;

struct my_books {
    u64 offers, files, hyphae, holes, spoors;
    struct test_retained claims;
};
static struct my_books my_read(void) {
    return (struct my_books){
        .offers = mycelium_offers_live(),
        .files  = mycelium_files_live(),
        .hyphae = hypha_total_allocated() - hypha_total_freed(),
        .holes  = waterhole_total_allocated() - waterhole_total_freed(),
        .spoors = spoor_total_allocated() - spoor_total_freed(),
        .claims = test_retained_now(),
    };
}
static bool my_books_are(const struct my_books *b) {
    struct my_books n = my_read();
    return n.offers == b->offers && n.files == b->files && n.hyphae == b->hyphae &&
           n.holes == b->holes && n.spoors == b->spoors && test_retained_same(&b->claims);
}

static void my_end(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}
static struct Proc *my_proc(u32 budget) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = 0x1234u;
    p->page_budget  = budget;
    if (test_proc_own_account(p)) return p;
    my_end(p);
    return NULL;
}
// What p's table counts, what its slots and offers add up to, and what its claims cost
// its account.
static bool my_held(struct Proc *p, u32 pages) {
    return handle_held_pages(p) == pages && handle_held_recount(p) == pages &&
           test_proc_retains(p) == pages;
}

// `to` gets a handle of its own for from's file, as at birth.
static hidx_t my_give(struct Proc *from, hidx_t h, struct Proc *to, rights_t rights) {
    struct Handle s;
    if (handle_get(from, h, &s) != 0) return -1;
    spoor_ref(s.obj);
    hidx_t n = handle_alloc(to, KOBJ_SPOOR, rights, s.obj);
    if (n < 0) spoor_clunk(s.obj);
    handle_put(&s);
    return n;
}
static rights_t my_rights(struct Proc *p, hidx_t h) {
    struct Handle s;
    if (handle_get(p, h, &s) != 0) return 0;
    rights_t r = s.rights;
    handle_put(&s);
    return r;
}
static bool my_same_file(struct Proc *p, hidx_t h, struct Proc *q, hidx_t k) {
    struct Handle a, b;
    if (handle_get(p, h, &a) != 0) return false;
    bool same = handle_get(q, k, &b) == 0 && a.obj == b.obj;
    handle_put(&b);
    handle_put(&a);
    return same;
}

// Two Procs with one end each of a hypha whose ends cost one page. Neither end blocks,
// so a mistake is an answer and not a hang.
struct my_two {
    struct Proc *a, *b;
    hidx_t       ea, eb;
};
static bool my_two_make(struct my_two *s, u32 budget_a, u32 budget_b) {
    s->a = my_proc(budget_a);
    s->b = my_proc(budget_b);
    hidx_t e[2];
    if (!s->a || !s->b || sys_hypha_for_proc(s->a, 0, 4096, e) != 0) return false;
    s->ea = e[0];
    s->eb = my_give(s->a, e[1], s->b, MY_RWT);
    return s->eb >= 0 && handle_close(s->a, e[1]) == 0 &&
           handle_set_nonblock(s->a, s->ea, true) == 0 &&
           handle_set_nonblock(s->b, s->eb, true) == 0;
}
static void my_two_end(struct my_two *s) {
    my_end(s->a);
    my_end(s->b);
}

// One file, n times in one group.
static s64 my_offer_n(struct Proc *p, hidx_t end, hidx_t fd, rights_t rights, u32 n) {
    for (u32 i = 0; i < n; i++)
        g_my_of[i] = (struct t_offer_file){ .fd = (u32)fd, .rights = rights };
    return sys_offer_for_proc(p, end, g_my_of, n, 0);
}
static s64 my_offer(struct Proc *p, hidx_t end, hidx_t fd, rights_t rights) {
    return my_offer_n(p, end, fd, rights, 1);
}
static void my_accept(u32 i, u32 kinds, rights_t rights, u64 size) {
    fx_my_cf()[i] = (struct t_claim_file){ .kinds = kinds, .rights = rights, .size = size };
}
static s64 my_claim(struct Proc *p, hidx_t end, u64 number, u32 n, u64 flags) {
    s64 rc = sys_claim_for_proc(p, end, number, fx_my_cf(), n, flags, g_my_got, &g_my_told);
    for (u32 i = 0; rc == 0 && i < n; i++) spoor_clunk(g_my_got[i]);
    return rc;
}
// Takes a group of n whatever it is, to read. The first new handle, or the errno.
static s64 my_take(struct Proc *p, hidx_t end, u64 number, u32 n) {
    for (u32 i = 0; i < n; i++) my_accept(i, SYS_OFFER_KINDS_ALL, MY_R, MY_ANY);
    s64 rc = my_claim(p, end, number, n, 0);
    return rc < 0 ? rc : fx_my_cf()[0].fd;
}
static s64 my_drop(struct Proc *p, hidx_t end, u64 number) {
    return sys_claim_for_proc(p, end, number, NULL, 0, SYS_CLAIM_DROP, NULL, &g_my_told);
}

static bool my_does_not_wait(struct Proc *p, hidx_t h) {
    struct handle_status st;
    return handle_get_status(p, h, &st) == 0 && st.nonblock;
}

// =============================================================================
// What crosses.
// =============================================================================

void test_mycelium_a_file_crosses(void) {
    struct my_books before = my_read();
    struct my_two s;
    bool ok = my_two_make(&s, 100, 100);
    u8  b[8] = { 0 };
    s64 h   = ok ? sys_waterhole_for_proc(s.a, 5000, 0) : -1;
    s64 wr  = ok ? sys_pwrite_for_proc(s.a, (hidx_t)h, (const u8 *)"spore", 5, 0) : -1;
    if (!ok || h < 0 || wr != 5) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    s64  n1    = my_offer(s.a, s.ea, (hidx_t)h, MY_R);
    bool waits = my_held(s.a, 3) && my_held(s.b, 1) &&
                 mycelium_files_live() == before.files + 1;
    my_accept(0, SYS_OFFER_WATERHOLE, MY_R, 5000);
    s64  c1    = my_claim(s.b, s.eb, (u64)n1, 1, SYS_HANDLE_CLOSE_ON_EXEC);
    struct t_claim_file is = fx_my_cf()[0];
    hidx_t f   = is.fd;
    bool same  = my_same_file(s.a, (hidx_t)h, s.b, f);
    rights_t r = my_rights(s.b, f);
    int  cx    = handle_get_cloexec(s.b, f);
    s64  rd    = sys_pread_for_proc(s.b, f, b, 5, 0);
    bool bytes = rd == 5 && b[0] == 's' && b[4] == 'e';
    s64  bad   = sys_pwrite_for_proc(s.b, f, b, 1, 0);
    s64  onward = my_offer(s.b, s.eb, f, MY_R);
    bool paid  = my_held(s.a, 3) && my_held(s.b, 3);

    // An end of a hypha, whose only handle here is closed while it waits.
    hidx_t x[2];
    s64  hy    = sys_hypha_for_proc(s.a, 0, 4096, x);
    (void)handle_set_nonblock(s.a, x[0], true);
    s64  n2    = my_offer(s.a, s.ea, x[1], MY_RWT);
    int  cl    = handle_close(s.a, x[1]);
    my_accept(0, SYS_OFFER_HYPHA, MY_RWT, 4096);
    s64  c2    = my_claim(s.b, s.eb, (u64)n2, 1, 0);
    struct t_claim_file is2 = fx_my_cf()[0];
    s64  say   = sys_write_for_proc(s.b, is2.fd, (const u8 *)"hello", 5);
    s64  hear  = sys_read_for_proc(s.a, x[0], b, sizeof(b));
    int  cx2   = handle_get_cloexec(s.b, is2.fd);
    // And back the other way, through the same connection.
    s64  n3    = my_offer(s.b, s.eb, is2.fd, MY_RW);
    s64  c3    = my_take(s.a, s.ea, (u64)n3, 1);
    bool back  = c3 >= 0 && my_rights(s.a, (hidx_t)c3) == MY_R;
    my_two_end(&s);

    TEST_EXPECT_EQ(n1, (s64)1, "the first number");
    TEST_ASSERT(waits, "one file waits, paid for where it was");
    TEST_EXPECT_EQ(c1, (s64)0, "the other side claims it");
    TEST_ASSERT(is.kinds == SYS_OFFER_WATERHOLE && is.rights == MY_R && is.size == 5000,
                "and is told what it is");
    TEST_ASSERT(f == 1 && same, "at the lowest free number, the same open file");
    TEST_ASSERT(bytes, "whose bytes it reads");
    TEST_EXPECT_EQ(r, (rights_t)MY_R, "with the right it asked for and no other");
    TEST_EXPECT_EQ(bad, (s64)-T_E_BADF, "so it cannot write");
    TEST_EXPECT_EQ(onward, (s64)-T_E_ACCES, "nor hand it on");
    TEST_EXPECT_EQ(cx, 1, "close-on-exec as asked");
    TEST_ASSERT(paid, "now both pay, each for the whole of it");
    TEST_ASSERT(hy == 0 && cl == 0 && n2 == 2, "the next offer has the next number");
    TEST_ASSERT(c2 == 0 && is2.size == 4096 && cx2 == 0, "an end crosses too");
    TEST_ASSERT(say == 5 && hear == 5 && b[4] == 'o', "and works, though it was closed here");
    TEST_ASSERT(n3 == 3 && back, "both directions draw on one row of numbers");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// A group: every slot what its entry said, in order; files repeated in it, and files
// the claimer has already; the lowest free numbers.
// The maker keeps its handle, so an end that crossed has two holders. Neither decides
// whether the other's calls wait.
void test_mycelium_a_claimed_end_is_its_holders(void) {
    struct my_books before = my_read();
    struct my_two s;
    hidx_t x[2] = { -1, -1 };
    bool ok = my_two_make(&s, 100, 100) && sys_hypha_for_proc(s.a, 0, 4096, x) == 0 &&
              handle_set_nonblock(s.a, x[1], true) == 0;
    s64  n  = ok ? my_offer(s.a, s.ea, x[1], MY_RWT) : -1;
    my_accept(0, SYS_OFFER_HYPHA, MY_RWT, 4096);
    s64  c  = n > 0 ? my_claim(s.b, s.eb, (u64)n, 1, 0) : -1;
    hidx_t f = fx_my_cf()[0].fd;
    bool same = c == 0 && my_same_file(s.a, x[1], s.b, f);
    bool afresh = same && !my_does_not_wait(s.b, f) && my_does_not_wait(s.a, x[1]);
    if (same) (void)handle_set_nonblock(s.b, f, true);
    (void)handle_set_nonblock(s.a, x[1], false);
    bool own = same && my_does_not_wait(s.b, f) && !my_does_not_wait(s.a, x[1]);
    u8   b[4];
    s64  rd  = own ? sys_read_for_proc(s.b, f, b, sizeof(b)) : -7777;    // or it would wait here
    my_two_end(&s);

    TEST_ASSERT(ok && same, "one end with a holder on either side");
    TEST_ASSERT(afresh, "the claimer's calls wait, whatever the maker's do");
    TEST_ASSERT(own, "each says so for itself");
    TEST_EXPECT_EQ(rd, (s64)-T_E_AGAIN, "so the maker cannot make the claimer's read wait");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

void test_mycelium_groups(void) {
    struct my_books before = my_read();
    struct my_two s;
    if (!my_two_make(&s, 2000, 2000)) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    static hidx_t h[SYS_OFFER_FILES_MAX];
    bool made = true;
    for (u32 i = 0; i < SYS_OFFER_FILES_MAX; i += 2)
        made = sys_hypha_for_proc(s.a, 0, 4096, &h[i]) == 0 && made;
    // Entry 7 is entry 3 again, with other rights; the claimer has entry 5 already.
    hidx_t was5 = my_give(s.a, h[5], s.b, MY_R);
    hidx_t gap  = handle_alloc(s.b, KOBJ_THREAD, RIGHT_READ, NULL);
    hidx_t busy = handle_alloc(s.b, KOBJ_THREAD, RIGHT_READ, NULL);
    (void)handle_close(s.b, gap);
    for (u32 i = 0; i < SYS_OFFER_FILES_MAX; i++) {
        g_my_of[i] = (struct t_offer_file){ .fd = (u32)h[i], .rights = MY_RWT };
        my_accept(i, SYS_OFFER_HYPHA, i % 2 ? MY_R : MY_RW, 4096);
    }
    g_my_of[7].fd = (u32)h[3];
    const u32 whole = s.a->page_budget;
    s.a->page_budget = 0;                              // more records than the stack has room for
    s64  shut = sys_offer_for_proc(s.a, s.ea, g_my_of, SYS_OFFER_FILES_MAX, 0);
    s.a->page_budget = whole;
    s64  n    = sys_offer_for_proc(s.a, s.ea, g_my_of, SYS_OFFER_FILES_MAX, 0);
    const u32 left = s.a->call_pages;
    bool free1 = my_held(s.a, 257) && my_held(s.b, 2);
    s64  c    = my_claim(s.b, s.eb, (u64)n, SYS_OFFER_FILES_MAX, 0);
    bool all  = c == 0, order = true, low = fx_my_cf()[0].fd == gap;
    for (u32 i = 0; all && i < SYS_OFFER_FILES_MAX; i++) {
        hidx_t from = h[i == 7 ? 3 : i];
        all   = my_same_file(s.a, from, s.b, fx_my_cf()[i].fd) &&
                my_rights(s.b, fx_my_cf()[i].fd) == (rights_t)(i % 2 ? MY_R : MY_RW);
        order = order && (i == 0 || fx_my_cf()[i].fd == busy + (hidx_t)i);
    }
    // 255 distinct files in the group, one of them held before.
    bool cost = my_held(s.b, 1 + 255) && my_held(s.a, 257);
    (void)handle_close(s.b, fx_my_cf()[3].fd);
    bool one  = my_held(s.b, 256);
    (void)handle_close(s.b, fx_my_cf()[7].fd);
    bool none = my_held(s.b, 255);
    (void)handle_close(s.b, was5);
    bool kept = my_held(s.b, 255);
    my_two_end(&s);

    TEST_ASSERT(made && was5 >= 0, "128 hyphae");
    TEST_EXPECT_EQ(shut, -(s64)T_E_NOMEM, "its records are counted while the call reads them");
    TEST_EXPECT_EQ(left, 0u, "and no longer");
    TEST_ASSERT(n == 1 && free1, "the largest group is offered, for nothing more");
    TEST_ASSERT(all, "and claimed: each handle is the file its entry said, with its rights");
    TEST_ASSERT(low && order, "at the lowest free numbers");
    TEST_ASSERT(cost, "each file is paid for once");
    TEST_ASSERT(one && none, "until its last handle goes, however it came");
    TEST_ASSERT(kept, "a file held before is paid for by the handle that is left");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// I-4's "only Devs that opt in", over every Dev there is.
void test_mycelium_opt_in(void) {
    u32 devs = 0, may = 0, carry = 0;
    bool named = true;
    for (u32 i = 0; bestiary[i]; i++) {
        devs++;
        if (bestiary[i]->offer_kind) {
            may++;
            named = named && (bestiary[i] == &devhypha || bestiary[i] == &devwaterhole);
        }
        if (bestiary[i]->offers) {
            carry++;
            named = named && bestiary[i] == &devhypha;
        }
    }
    TEST_ASSERT(devs > 10, "control: the Devs were walked");
    TEST_ASSERT(may == 2 && carry == 1 && named,
                "hyphae and waterholes may be offered, on hyphae; a third is a change to I-4");
}

// =============================================================================
// Refusals. Each leaves everything as it was.
// =============================================================================

void test_mycelium_offer_refusals(void) {
    struct my_books before = my_read();
    struct my_two s;
    if (!my_two_make(&s, 100, 100)) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    hidx_t rd = -1, wr = -1;
    hidx_t w    = (hidx_t)sys_waterhole_for_proc(s.a, PAGE_SIZE, 0);
    hidx_t ro   = handle_dup(s.a, w, MY_R | RIGHT_TRANSFER);
    hidx_t keep = handle_dup(s.a, w, MY_RW);
    hidx_t none = (hidx_t)sys_waterhole_for_proc(s.a, 0, 0);
    hidx_t thr  = handle_alloc(s.a, KOBJ_THREAD, MY_RWT, NULL);
    hidx_t eaR  = handle_dup(s.a, s.ea, MY_R | RIGHT_TRANSFER);
    int    pipe = sys_pipe_for_proc(s.a, &rd, &wr);
    hidx_t held = handle_reserve(s.a, 0);
    struct my_books made = my_read();
    bool fix = w >= 0 && ro >= 0 && keep >= 0 && none >= 0 && thr >= 0 && eaR >= 0 &&
               pipe == 0 && held >= 0;

    g_my_of[0] = (struct t_offer_file){ .fd = (u32)w, .rights = MY_R };
    s64 flag  = sys_offer_for_proc(s.a, s.ea, g_my_of, 1, 1);
    s64 zero  = sys_offer_for_proc(s.a, s.ea, g_my_of, 0, 0);
    s64 many  = my_offer_n(s.a, s.ea, w, MY_R, SYS_OFFER_FILES_MAX + 1);
    s64 nil   = my_offer(s.a, s.ea, w, RIGHT_NONE);
    s64 odd   = my_offer(s.a, s.ea, w, MY_R | (RIGHT_ALL + 1));

    s64 e1 = my_offer(s.a, -1, w, MY_R), e2 = my_offer(s.a, 900, w, MY_R);
    s64 e3 = my_offer(s.a, HANDLE_NUMBER_MAX, w, MY_R), e4 = my_offer(s.a, held, w, MY_R);
    s64 e5 = my_offer(s.a, w, w, MY_R), e6 = my_offer(s.a, thr, w, MY_R);
    s64 e7 = my_offer(s.a, rd, w, MY_R), e8 = my_offer(s.a, eaR, w, MY_R);

    s64 f1 = my_offer(s.a, s.ea, -1, MY_R), f2 = my_offer(s.a, s.ea, 900, MY_R);
    s64 f3 = my_offer(s.a, s.ea, held, MY_R);
    s64 r1 = my_offer(s.a, s.ea, keep, MY_R), r2 = my_offer(s.a, s.ea, ro, MY_RW);
    s64 r3 = my_offer(s.a, s.ea, w, MY_R | RIGHT_MAP);
    s64 d1 = my_offer(s.a, s.ea, rd, MY_R), d2 = my_offer(s.a, s.ea, thr, MY_R);
    s64 d3 = my_offer(s.a, s.ea, none, MY_R);
    // The last of a group: the others must not stay offered.
    (void)my_offer_n(s.a, 900, w, MY_R, 5);
    g_my_of[4].fd = (u32)keep;
    s64 last = sys_offer_for_proc(s.a, s.ea, g_my_of, 5, 0);

    // The record, and one entry for each file: each of them refused once.
    bool nomem = true;
    for (u32 k = 1; k <= 4; k++) {
        (void)mycelium_fail_alloc_for_test(k);
        nomem = my_offer_n(s.a, s.ea, w, MY_R, 3) == -T_E_NOMEM && nomem;
    }
    (void)mycelium_fail_alloc_for_test(5);
    s64 fits    = my_offer_n(s.a, s.ea, w, MY_R, 3);
    u32 left    = mycelium_fail_alloc_for_test(0);
    bool quiet  = mycelium_files_live() == before.files + 3 && fits == 1;
    s64 undo    = my_drop(s.a, s.ea, 1);
    bool clean  = my_books_are(&made) && my_held(s.a, 2);

    int sized = (int)sys_wstat_for_proc(s.a, none, T_WSTAT_SIZE, 0, 0, 0, PAGE_SIZE, NULL);
    s64 now   = my_offer(s.a, s.ea, none, MY_R);
    (void)handle_close(s.b, s.eb);
    s64 pipe2 = my_offer(s.a, s.ea, w, MY_R);
    my_two_end(&s);

    TEST_ASSERT(fix, "fixture handles");
    TEST_ASSERT(flag == -T_E_INVAL && zero == -T_E_INVAL && many == -T_E_INVAL,
                "a flag, no files, 257 files: EINVAL");
    TEST_ASSERT(nil == -T_E_INVAL && odd == -T_E_INVAL, "no right, and one there is not");
    TEST_ASSERT(e1 == -T_E_BADF && e2 == -T_E_BADF && e3 == -T_E_BADF && e4 == -T_E_BADF,
                "the end is no handle: EBADF");
    TEST_ASSERT(e5 == -T_E_BADF && e6 == -T_E_BADF && e7 == -T_E_BADF,
                "a waterhole, a thread and a pipe are no end of a hypha");
    TEST_EXPECT_EQ(e8, (s64)-T_E_BADF, "offering is sending: it needs the write right");
    TEST_ASSERT(f1 == -T_E_BADF && f2 == -T_E_BADF && f3 == -T_E_BADF, "a listed fd is no handle");
    TEST_EXPECT_EQ(r1, (s64)-T_E_ACCES, "without the transfer right: EACCES");
    TEST_ASSERT(r2 == -T_E_ACCES && r3 == -T_E_ACCES, "nor a right that the handle lacks");
    TEST_ASSERT(d1 == -T_E_OPNOTSUPP && d2 == -T_E_OPNOTSUPP, "a Dev that has not opted in");
    TEST_EXPECT_EQ(d3, (s64)-T_E_INVAL, "a waterhole that has no size");
    TEST_EXPECT_EQ(last, (s64)-T_E_ACCES, "one bad file refuses the group");
    TEST_ASSERT(nomem, "no memory for the records: ENOMEM");
    TEST_ASSERT(quiet && left == 1, "control: the fifth allocation is none of ours");
    TEST_ASSERT(undo == 0 && clean, "and no refusal kept a file or used up a number");
    TEST_ASSERT(sized == 0 && now == 2, "with a size it can go");
    TEST_EXPECT_EQ(pipe2, (s64)-T_E_PIPE, "the other end is closed: EPIPE");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

void test_mycelium_offer_limits(void) {
    struct my_books before = my_read();
    struct my_two s;
    if (!my_two_make(&s, 1000, 1000)) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    hidx_t w  = (hidx_t)sys_waterhole_for_proc(s.a, PAGE_SIZE, 0);
    hidx_t wb = my_give(s.a, w, s.b, MY_RWT);
    s64 n[4];
    for (u32 i = 0; i < 3; i++) n[i] = my_offer_n(s.a, s.ea, w, MY_R, 256);
    n[3]      = my_offer_n(s.a, s.ea, w, MY_R, 255);
    s64 two   = my_offer_n(s.a, s.ea, w, MY_R, 2);
    s64 one   = my_offer(s.a, s.ea, w, MY_R);
    s64 over  = my_offer(s.a, s.ea, w, MY_R);
    s64 other = my_offer(s.b, s.eb, wb, MY_R);
    s64 took  = my_take(s.b, s.eb, (u64)one, 1);
    s64 again = my_offer(s.a, s.ea, w, MY_R);
    s64 drop  = my_drop(s.a, s.ea, (u64)n[1]);
    s64 big   = my_offer_n(s.a, s.ea, w, MY_R, 256);
    s64 over2 = my_offer(s.a, s.ea, w, MY_R);
    bool paid = my_held(s.a, 2);

    // Over all its connections, one table: 64 boxes full, less this one's.
    bool   full = true;
    hidx_t e[2] = { -1, -1 };
    for (u32 i = 0; i < 63; i++) {
        full = sys_hypha_for_proc(s.a, 0, 4096, e) == 0 && full;
        for (u32 k = 0; k < 4; k++) full = my_offer_n(s.a, e[0], w, MY_R, 256) > 0 && full;
    }
    full = full && mycelium_files_live() == before.files + OFFER_MADE_MAX + 1;
    s64 all1 = sys_hypha_for_proc(s.a, 0, 4096, e);
    s64 all2 = my_offer(s.a, e[0], w, MY_R);
    s64 less = my_drop(s.a, s.ea, (u64)again);
    s64 all3 = my_offer_n(s.a, e[0], w, MY_R, 2);
    s64 all4 = my_offer(s.a, e[0], w, MY_R);
    my_two_end(&s);

    TEST_ASSERT(n[0] > 0 && n[1] > 0 && n[2] > 0 && n[3] > 0, "1023 files wait");
    TEST_EXPECT_EQ(two, (s64)-T_E_AGAIN, "two more are one too many: EAGAIN");
    TEST_ASSERT(one > 0 && over == -T_E_AGAIN, "one more is the last");
    TEST_ASSERT(other > 0, "the other direction has a limit of its own");
    TEST_ASSERT(took >= 0 && again > 0, "a claim makes room");
    TEST_ASSERT(drop == 0 && big > 0 && over2 == -T_E_AGAIN, "and so does a drop, as much as it held");
    TEST_ASSERT(paid, "one file offered a thousand times is paid for once");
    TEST_ASSERT(full, "64 connections full");
    TEST_ASSERT(all1 == 0 && all2 == -T_E_AGAIN, "are all that one process may have waiting");
    TEST_ASSERT(less == 0 && all3 == -T_E_AGAIN && all4 > 0, "to the file");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

void test_mycelium_claim_refusals(void) {
    struct my_books before = my_read();
    struct my_two s;
    if (!my_two_make(&s, 100, 4)) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    hidx_t w = (hidx_t)sys_waterhole_for_proc(s.a, 3 * PAGE_SIZE - 1, 0);
    hidx_t x[2], y[2];
    s64 mk = sys_hypha_for_proc(s.a, 0, 4096, x) | sys_hypha_for_proc(s.b, 0, 4096, y);
    g_my_of[0] = (struct t_offer_file){ .fd = (u32)w, .rights = MY_R };
    g_my_of[1] = (struct t_offer_file){ .fd = (u32)x[1], .rights = MY_RW };
    u64  n   = (u64)sys_offer_for_proc(s.a, s.ea, g_my_of, 2, 0);
    hidx_t ebW = handle_dup(s.b, s.eb, RIGHT_WRITE | RIGHT_TRANSFER);
    struct my_books made = my_read();
    u64  inst = handle_table_installs(s.b);

    s64 own   = my_take(s.a, s.ea, n, 2), there = my_take(s.b, y[0], n, 2);
    s64 n0    = my_take(s.b, s.eb, 0, 2), n2 = my_take(s.b, s.eb, n + 1, 2);
    s64 nw    = my_take(s.b, ebW, n, 2), nb = my_take(s.b, 900, n, 2);

    my_accept(0, SYS_OFFER_WATERHOLE, MY_R, 3 * PAGE_SIZE - 1);
    my_accept(1, SYS_OFFER_HYPHA, MY_RW, 4096);
    s64  c1   = my_claim(s.b, s.eb, n, 1, 0);
    bool asis = !g_my_told && fx_my_cf()[0].kinds == SYS_OFFER_WATERHOLE && fx_my_cf()[0].fd == 0;
    my_accept(2, SYS_OFFER_HYPHA, MY_RW, 4096);
    s64  c3   = my_claim(s.b, s.eb, n, 3, 0);
    asis = asis && !g_my_told;

    // One entry of the two that accepts something else, each way there is.
    static const struct { u32 i, kinds; rights_t rights; u64 size; } off[4] = {
        { 0, SYS_OFFER_HYPHA,      MY_R,                     MY_ANY },
        { 0, SYS_OFFER_WATERHOLE,  MY_R,                     3 * PAGE_SIZE - 2 },
        { 0, SYS_OFFER_WATERHOLE,  MY_RW,                    MY_ANY },
        { 1, SYS_OFFER_KINDS_ALL,  MY_RW | RIGHT_TRANSFER,   MY_ANY },
    };
    bool mism = true, told = true;
    for (u32 k = 0; k < 4; k++) {
        my_accept(0, SYS_OFFER_WATERHOLE, MY_R, 3 * PAGE_SIZE - 1);
        my_accept(1, SYS_OFFER_HYPHA, MY_RW, 4096);
        my_accept(off[k].i, off[k].kinds, off[k].rights, off[k].size);
        mism = my_claim(s.b, s.eb, n, 2, 0) == -T_E_INVAL && g_my_told && mism;
        told = fx_my_cf()[0].kinds == SYS_OFFER_WATERHOLE && fx_my_cf()[0].rights == MY_R &&
               fx_my_cf()[0].size == 3 * PAGE_SIZE - 1 && fx_my_cf()[0].fd == -1 &&
               fx_my_cf()[1].kinds == SYS_OFFER_HYPHA && fx_my_cf()[1].rights == MY_RW &&
               fx_my_cf()[1].size == 4096 && fx_my_cf()[1].fd == -1 && told;
    }

    // Words that mean nothing. The array stays as it was.
    static const struct t_claim_file bad[6] = {
        { .kinds = 0, .rights = MY_R, .size = MY_ANY },
        { .kinds = SYS_OFFER_KINDS_ALL + 1, .rights = MY_R, .size = MY_ANY },
        { .kinds = SYS_OFFER_KINDS_ALL, .rights = 0, .size = MY_ANY },
        { .kinds = SYS_OFFER_KINDS_ALL, .rights = RIGHT_ALL + 1, .size = MY_ANY },
        { .kinds = SYS_OFFER_KINDS_ALL, .rights = MY_R, .size = MY_ANY, .fd = 1 },
        { .kinds = SYS_OFFER_KINDS_ALL, .rights = MY_R, .size = MY_ANY, ._reserved = 1 },
    };
    bool words = true;
    for (u32 k = 0; k < 6; k++) {
        my_accept(0, SYS_OFFER_KINDS_ALL, MY_R, MY_ANY);
        fx_my_cf()[1] = bad[k];
        words = my_claim(s.b, s.eb, n, 2, 0) == -T_E_INVAL && !g_my_told &&
                fx_my_cf()[0].fd == 0 && fx_my_cf()[1].kinds == bad[k].kinds && words;
    }
    my_accept(0, SYS_OFFER_KINDS_ALL, MY_R, MY_ANY);
    my_accept(1, SYS_OFFER_KINDS_ALL, MY_R, MY_ANY);
    s64 flag = my_claim(s.b, s.eb, n, 2, 4), zero = my_claim(s.b, s.eb, n, 0, 0);
    s64 many = my_claim(s.b, s.eb, n, 257, 0), both = my_claim(s.b, s.eb, n, 2, 3);
    s64 cnt  = my_claim(s.b, s.eb, n, 2, SYS_CLAIM_DROP);

    // It holds three pages of its own and may hold four; the two files are four more.
    s64  mem  = my_take(s.b, s.eb, n, 2);
    s.b->page_budget = 6;
    s64  mem1 = my_take(s.b, s.eb, n, 2);
    s.b->page_budget = 7;
    (void)mycelium_fail_alloc_for_test(1);
    s64  mem2 = my_take(s.b, s.eb, n, 2);
    bool kept = my_held(s.b, 3) && handle_table_installs(s.b) == inst;
    handle_table_limit_for_test(s.b, HANDLE_TEST_LIMIT);
    while (handle_alloc(s.b, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) { }
    (void)handle_close(s.b, 500);
    inst = handle_table_installs(s.b);
    s64  slot = my_take(s.b, s.eb, n, 2);
    kept = kept && my_held(s.b, 3) && handle_table_installs(s.b) == inst;
    bool still = my_books_are(&made) && my_held(s.a, 1 + 3 + 2);
    (void)handle_close(s.b, 300);

    s64  good = my_take(s.b, s.eb, n, 2);
    bool at   = my_held(s.b, 7);
    s64  gone = my_take(s.b, s.eb, n, 2), gone2 = my_drop(s.b, s.eb, n);
    my_two_end(&s);

    TEST_ASSERT(mk == 0 && n == 1 && ebW >= 0, "fixture");
    TEST_EXPECT_EQ(own, (s64)-T_E_NOENT, "the maker's end is the wrong one: ENOENT");
    TEST_EXPECT_EQ(there, (s64)-T_E_NOENT, "and so is another hypha's");
    TEST_ASSERT(n0 == -T_E_NOENT && n2 == -T_E_NOENT, "a number nobody was given");
    TEST_ASSERT(nw == -T_E_BADF && nb == -T_E_BADF, "claiming is receiving: it needs the read right");
    TEST_ASSERT(c1 == -T_E_RANGE && c3 == -T_E_RANGE && asis, "another size of group: ERANGE, unanswered");
    TEST_ASSERT(mism, "a kind, a size or a right that was not accepted: EINVAL");
    TEST_ASSERT(told, "and every entry says what is there");
    TEST_ASSERT(words, "words that mean nothing: EINVAL, and the array is as it was");
    TEST_ASSERT(flag == -T_E_INVAL && zero == -T_E_INVAL && many == -T_E_INVAL &&
                both == -T_E_INVAL && cnt == -T_E_INVAL, "bad flags and counts");
    TEST_ASSERT(mem == -T_E_NOMEM && mem1 == -T_E_NOMEM, "more than it may hold: ENOMEM");
    TEST_EXPECT_EQ(mem2, (s64)-T_E_NOMEM, "and no memory for the call");
    TEST_EXPECT_EQ(slot, (s64)-T_E_MFILE, "one free number for two files: EMFILE");
    TEST_ASSERT(kept, "no refusal installed or counted anything");
    TEST_ASSERT(still, "and the offer waits on, its maker paying");
    TEST_ASSERT(good >= 0 && at, "control: with room for exactly that much it is claimed");
    TEST_ASSERT(gone == -T_E_NOENT && gone2 == -T_E_NOENT, "once");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// A claim into a table without room for it makes a block with both locks dropped, and
// then asks everything again: the offer or the end may have gone meanwhile.
struct my_peer {
    struct Proc *p;
    hidx_t       close;     // -1: none
    hidx_t       end;
    u64          drop;      // an offer waiting at `end`; 0: none
};
static void my_peer_turn(void *arg) {
    struct my_peer *w = arg;
    if (w->close >= 0) (void)handle_close(w->p, w->close);
    if (w->drop) (void)my_drop(w->p, w->end, w->drop);
}
static bool my_fill_block(struct Proc *p, hidx_t last) {
    hidx_t h;
    do h = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL); while (h >= 0 && h < last);
    return h == last;
}

void test_mycelium_claim_grows_the_table(void) {
    struct my_books before = my_read();
    struct my_two s;
    if (!my_two_make(&s, 100, 100)) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    const hidx_t next = HANDLE_BLOCK_SLOTS;
    hidx_t h   = (hidx_t)sys_waterhole_for_proc(s.a, PAGE_SIZE, 0);
    hidx_t eb2 = handle_dup(s.b, s.eb, MY_R);
    u64    n[2];
    for (u32 i = 0; i < 2; i++) n[i] = (u64)my_offer_n(s.a, s.ea, h, MY_R, 2);
    bool fix = h >= 0 && eb2 == 1 && n[0] == 1 && n[1] == 2 && my_fill_block(s.b, next - 1);
    u64  inst = handle_table_installs(s.b);

    handle_grow_refuse_for_test(s.b);
    s64  none = my_take(s.b, s.eb, n[0], 2);
    bool asis = handle_table_installs(s.b) == inst && my_held(s.b, 1) &&
                !handle_block_present_for_test(s.b, next) &&
                mycelium_files_live() == before.files + 4;

    struct my_peer drops = { s.b, -1, s.eb, n[0] };
    handle_grow_hook_for_test(s.b, my_peer_turn, &drops);
    s64  gone = my_take(s.b, s.eb, n[0], 2);
    bool grew = handle_block_present_for_test(s.b, next);

    bool full = my_fill_block(s.b, 2 * next - 1);
    struct my_peer shuts = { s.b, eb2, -1, 0 };
    handle_grow_hook_for_test(s.b, my_peer_turn, &shuts);
    s64  shut = my_take(s.b, eb2, n[1], 2);
    bool held = my_held(s.b, 1);

    s64    good = my_take(s.b, s.eb, n[1], 2);
    hidx_t two  = fx_my_cf()[1].fd;
    bool   paid = my_held(s.b, 2) && my_same_file(s.a, h, s.b, (hidx_t)good) &&
                  my_same_file(s.a, h, s.b, two);

    // Its one handle left is in the third block, and the next claim finds it there.
    (void)handle_close(s.b, (hidx_t)good);
    u64  n3   = (u64)my_offer_n(s.a, s.ea, h, MY_R, 2);
    s64  more = my_take(s.b, s.eb, n3, 2);
    bool once = my_held(s.b, 2);
    my_two_end(&s);

    TEST_ASSERT(fix, "two offers of two files, and a claimer whose block is full");
    TEST_EXPECT_EQ(none, (s64)-T_E_NOMEM, "a block that cannot be made: ENOMEM");
    TEST_ASSERT(asis, "nothing is installed, counted or made, and the offer waits on");
    TEST_EXPECT_EQ(gone, (s64)-T_E_NOENT, "an offer dropped while the block was made: ENOENT");
    TEST_ASSERT(grew && full, "the block stays for the next");
    TEST_EXPECT_EQ(shut, (s64)-T_E_BADF, "an end closed while the block was made: EBADF");
    TEST_ASSERT(held, "and nothing came of it");
    TEST_EXPECT_EQ(good, (s64)eb2, "then a claim takes the lowest free number");
    TEST_EXPECT_EQ(two, 2 * next, "and the next, two blocks on");
    TEST_ASSERT(paid, "one file at both, paid for once");
    TEST_ASSERT(more == good && once, "a file it has already, in whatever block, costs nothing more");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

void test_mycelium_drop(void) {
    struct my_books before = my_read();
    struct my_two s;
    if (!my_two_make(&s, 100, 100)) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    struct Proc *c = my_proc(100);
    hidx_t ec  = c ? my_give(s.a, s.ea, c, MY_RWT) : -1;
    hidx_t eaR = handle_dup(s.a, s.ea, MY_R), ebW = handle_dup(s.b, s.eb, RIGHT_WRITE);
    hidx_t w   = (hidx_t)sys_waterhole_for_proc(s.a, PAGE_SIZE, 0);
    u64 n1 = (u64)my_offer(s.a, s.ea, w, MY_R), n2 = (u64)my_offer(s.a, s.ea, w, MY_R);
    u64 n3 = (u64)my_offer(s.a, s.ea, w, MY_R);
    (void)handle_close(s.a, w);
    s64 peer = my_drop(c, ec, n1), noR = my_drop(s.b, ebW, n1), noW = my_drop(s.a, eaR, n1);
    s64 bad  = my_drop(s.a, 900, n1), num = my_drop(s.a, s.ea, n3 + 1);
    bool all = my_held(s.a, 2) && mycelium_offers_live() == before.offers + 3;
    s64 mid  = my_drop(s.b, s.eb, n2), twice = my_drop(s.b, s.eb, n2);
    s64 took = my_take(s.b, s.eb, n2, 1);
    s64 mine = my_drop(s.a, s.ea, n3), took3 = my_take(s.b, s.eb, n3, 1);
    // The box is a list: what is added after its last was taken must be found.
    u64 n4   = (u64)my_offer(s.a, s.ea, s.ea, MY_R);
    s64 t4   = my_take(s.b, s.eb, n4, 1);
    s64 t1   = my_take(s.b, s.eb, n1, 1);
    bool end = my_held(s.a, 1) && my_held(s.b, 3) && mycelium_files_live() == before.files;
    my_end(c);
    my_two_end(&s);

    TEST_ASSERT(ec >= 0 && eaR >= 0 && ebW >= 0 && n3 == 3, "fixture");
    TEST_EXPECT_EQ(peer, (s64)-T_E_NOENT, "another holder of the maker's end cannot drop it");
    TEST_ASSERT(noR == -T_E_BADF && noW == -T_E_BADF, "each side needs its right");
    TEST_ASSERT(bad == -T_E_BADF && num == -T_E_NOENT, "and an end and a number that exist");
    TEST_ASSERT(all, "nothing was dropped so far, and the maker pays without a handle");
    TEST_ASSERT(mid == 0 && twice == -T_E_NOENT && took == -T_E_NOENT, "the receiver drops one, once");
    TEST_ASSERT(mine == 0 && took3 == -T_E_NOENT, "the maker another");
    TEST_ASSERT(n4 == 4 && t4 >= 0 && t1 >= 0, "the first still waits, and a new one behind it");
    TEST_ASSERT(end, "then nobody pays for what is gone");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// =============================================================================
// Who pays.
// =============================================================================

void test_mycelium_who_pays(void) {
    struct my_books before = my_read();
    struct my_two s;
    struct Proc *kid = my_proc(100);
    if (!my_two_make(&s, 100, 3) || !kid) {
        my_end(kid);
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    hidx_t w   = (hidx_t)sys_waterhole_for_proc(s.a, 2 * PAGE_SIZE, 0);
    u64  n1    = (u64)my_offer_n(s.a, s.ea, w, MY_R, 2), n2 = (u64)my_offer(s.a, s.ea, w, MY_R);
    bool same  = my_held(s.a, 3);
    (void)handle_close(s.a, w);
    bool loose = my_held(s.a, 3);
    int  forked = handle_table_copy_into(kid, s.a);
    bool child = my_held(kid, 1);
    s64  c1    = my_take(s.b, s.eb, n1, 2);
    bool both  = my_held(s.a, 3) && my_held(s.b, 3);
    // It has the file: another handle to it is free, at the limit.
    s64  c2    = my_take(s.b, s.eb, n2, 1);
    bool moved = my_held(s.a, 1) && my_held(s.b, 3);
    u64  holes = waterhole_total_allocated() - waterhole_total_freed();
    my_end(s.b);
    s.b = NULL;
    bool freed = holes == before.holes + 1 && my_read().holes == before.holes;

    // A claimer that is the maker: the offer's pages become the new handle's, and go
    // back to the second offer when that handle closes.
    hidx_t x[2];
    s64  mk    = sys_hypha_for_proc(s.a, 0, 4096, x);
    hidx_t v   = (hidx_t)sys_waterhole_for_proc(s.a, 2 * PAGE_SIZE, 0);
    u64  m1    = (u64)my_offer(s.a, x[0], v, MY_RWT), m2 = (u64)my_offer(s.a, x[0], v, MY_R);
    (void)handle_close(s.a, v);
    bool self0 = my_held(s.a, 5);
    s.a->page_budget = 5;
    s64  d1    = my_take(s.a, x[1], m1, 1);
    bool self1 = my_held(s.a, 5);
    (void)handle_close(s.a, (hidx_t)d1);
    bool self2 = my_held(s.a, 5);
    // The other ways a slot comes to name a file that only an offer names.
    s64  d2    = my_take(s.a, x[1], m2, 1);
    bool self3 = my_held(s.a, 5);
    (void)handle_close(s.a, (hidx_t)d2);
    bool self4 = my_held(s.a, 3);
    my_end(kid);
    my_two_end(&s);

    TEST_ASSERT(n1 == 1 && n2 == 2 && same, "offering costs nothing while the handle is there");
    TEST_ASSERT(loose, "and without it the offers keep the file counted, once");
    TEST_ASSERT(forked == 1 && child, "a child born then does not pay for its parent's offers");
    TEST_ASSERT(c1 >= 0 && both, "the claimer pays; the maker too, for the second offer");
    TEST_ASSERT(c2 >= 0 && moved, "until that has gone as well");
    TEST_ASSERT(freed, "and the last holder's end frees the memory");
    TEST_ASSERT(mk == 0 && m1 == 1 && m2 == 2 && self0, "two offers to itself");
    TEST_ASSERT(d1 >= 0 && self1, "claiming one costs nothing, at the limit");
    TEST_ASSERT(self2, "closing that handle leaves the file to the other offer");
    TEST_ASSERT(d2 >= 0 && self3 && self4, "and the last of them all gives it back");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// The installs that are not a claim, of a file which only an offer of the same table
// names: the slot takes over what the offer paid.
void test_mycelium_offer_then_install(void) {
    struct my_books before = my_read();
    struct Proc *p = my_proc(4);
    hidx_t x[2];
    if (!p || sys_hypha_for_proc(p, 0, 4096, x) != 0) {
        my_end(p);
        TEST_ASSERT(false, "fixture");
        return;
    }
    hidx_t w = (hidx_t)sys_waterhole_for_proc(p, 2 * PAGE_SIZE, 0);
    struct Handle s;
    bool got = handle_get(p, w, &s) == 0;
    u64  n   = (u64)my_offer(p, x[0], w, MY_R);
    (void)handle_close(p, w);
    bool all0 = my_held(p, 4);

    spoor_ref(s.obj);
    hidx_t a  = handle_alloc(p, KOBJ_SPOOR, MY_R, s.obj);
    bool all1 = my_held(p, 4);
    int  c1   = handle_close(p, a);
    bool all2 = my_held(p, 4);

    hidx_t r  = handle_reserve(p, 0);
    const struct handle_file f = { r, MY_R, s.obj };
    spoor_ref(s.obj);
    int  in   = handle_install_reserved_files(p, &f, 1, false, 0);
    bool all3 = my_held(p, 4);

    // A swap for the file the number names already, its only one.
    spoor_ref(s.obj);
    int  sw   = handle_replace(p, r, s.obj, KOBJ_SPOOR, MY_R, s.obj);
    bool all4 = my_held(p, 4);
    int  c2   = handle_close(p, r);
    bool all5 = my_held(p, 4);
    s64  d    = my_drop(p, x[0], n);
    bool all6 = my_held(p, 2);
    if (got) handle_put(&s);
    my_end(p);

    TEST_ASSERT(got && n == 1 && all0, "a file that only an offer names, at the limit");
    TEST_ASSERT(a >= 0 && all1, "one install costs nothing");
    TEST_ASSERT(c1 == 0 && all2, "nor gives anything back when it goes");
    TEST_ASSERT(in == 0 && all3, "a reserved one the same");
    TEST_ASSERT(sw == 0 && all4, "a swap the same");
    TEST_ASSERT(c2 == 0 && all5 && d == 0 && all6, "the offer's end is what gives it back");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// =============================================================================
// How an offer ends.
// =============================================================================

enum { MY_CLOSE, MY_DUP_OVER, MY_REPLACE, MY_EXEC, MY_EXIT, MY_WAYS };

void test_mycelium_ends_with_the_makers_handle(void) {
    struct my_books before = my_read();
    bool fix = true, second = true, waits = true, ended = true, paid = true, msg = true, eof = true;
    bool other = true, clean = true;
    for (int way = 0; way < MY_WAYS; way++) {
        struct my_two s;
        struct Proc *c = my_proc(100);
        if (!my_two_make(&s, 100, 100) || !c) {
            my_end(c);
            my_two_end(&s);
            fix = false;
            break;
        }
        // Three holders' worth of handles on the maker's end: two here, one elsewhere.
        hidx_t ec  = my_give(s.a, s.ea, c, MY_RWT);
        hidx_t ea2 = handle_dup(s.a, s.ea, MY_RWT);
        hidx_t w   = (hidx_t)sys_waterhole_for_proc(s.a, 2 * PAGE_SIZE, 0);
        hidx_t wc  = (hidx_t)sys_waterhole_for_proc(c, PAGE_SIZE, 0);
        u64 n1 = (u64)my_offer(s.a, ea2, w, MY_R), n2 = (u64)my_offer(c, ec, wc, MY_R);
        u64 n3 = (u64)my_offer(s.a, s.ea, w, MY_R);
        fix = ec >= 0 && ea2 >= 0 && n1 == 1 && n2 == 2 && n3 == 3 && fix;
        (void)handle_close(s.a, w);
        (void)sys_write_for_proc(s.a, s.ea, (const u8 *)"m", 1);
        (void)handle_close(s.a, ea2);
        second = my_held(s.a, 3) && mycelium_offers_live() == before.offers + 3 && second;

        struct Spoor *in[2] = { NULL, NULL };
        struct Handle old = { 0 };
        switch (way) {
        case MY_CLOSE:    (void)handle_close(s.a, s.ea); break;
        case MY_DUP_OVER: {
            hidx_t t = handle_alloc(s.a, KOBJ_THREAD, RIGHT_READ, NULL);
            fix = handle_dup_to_checked(s.a, t, s.ea, false) == s.ea && fix;
            break;
        }
        case MY_REPLACE:
            fix = hypha_create(4096, true, &in[0], &in[1]) == 0 &&
                  handle_get(s.a, s.ea, &old) == 0 &&
                  handle_replace(s.a, s.ea, old.obj, KOBJ_SPOOR, MY_R, in[0]) == 0 && fix;
            handle_put(&old);
            break;
        case MY_EXEC:
            fix = handle_set_cloexec(s.a, s.ea, true) == 0 &&
                  handle_close_on_exec(s.a) == 1 && fix;
            break;
        case MY_EXIT:
            my_end(s.a);
            s.a = NULL;
            break;
        }
        waits = mycelium_offers_live() == before.offers + 1 && waits;
        ended = my_take(s.b, s.eb, n1, 1) == -T_E_NOENT &&
                my_take(s.b, s.eb, n3, 1) == -T_E_NOENT && ended;
        if (s.a) paid = my_held(s.a, way == MY_REPLACE ? 1 : 0) && paid;
        paid  = my_read().holes == before.holes + 1 && paid;
        u8 b[4];
        msg   = sys_read_for_proc(s.b, s.eb, b, sizeof(b)) == 1 && b[0] == 'm' && msg;
        other = my_take(s.b, s.eb, n2, 1) >= 0 && other;
        my_end(c);
        eof   = sys_read_for_proc(s.b, s.eb, b, sizeof(b)) == 0 && eof;
        if (in[1]) spoor_clunk(in[1]);
        my_two_end(&s);
        clean = my_books_are(&before) && clean;
    }
    TEST_ASSERT(fix, "fixture, five ways to lose a handle");
    TEST_ASSERT(second, "while the maker has another handle to its end, its offers wait");
    TEST_ASSERT(waits && ended, "with the last they end, however it went, and whoever holds the end too");
    TEST_ASSERT(paid, "and the maker pays for nothing any more");
    TEST_ASSERT(msg && eof, "a message sent before can still be read, then the end");
    TEST_ASSERT(other, "what another holder of that end offered waits on");
    TEST_ASSERT(clean, "nothing is left, each time");
}

// A move is no close: what was offered over the end waits on, and a child born after the
// move pays for what its parent does.
void test_mycelium_a_moved_end_keeps_its_offers(void) {
    enum { AT = 40 };
    struct my_books before = my_read();
    struct my_two s;
    struct Proc *kid = my_proc(100);
    const bool fix = my_two_make(&s, 100, 100) && kid;
    const hidx_t w = fix ? (hidx_t)sys_waterhole_for_proc(s.a, 2 * PAGE_SIZE, 0) : -1;
    const u64  n     = fix ? (u64)my_offer(s.a, s.ea, w, MY_R) : 0;
    const int  moved = fix ? handle_move_to(s.a, s.ea, AT, false) : -1;
    const bool waits = mycelium_offers_live() == before.offers + 1;
    const bool held  = fix && my_held(s.a, 3);
    if (fix) (void)handle_table_copy_into(kid, s.a);
    const bool born  = fix && my_held(kid, 3);
    const s64  got   = fix ? my_take(s.b, s.eb, n, 1) : -1;
    my_end(kid);
    my_two_end(&s);

    TEST_ASSERT(fix && w >= 0 && n == 1, "an end, and a file of two pages offered over it");
    TEST_ASSERT(moved == AT && waits && got >= 0, "the end has another number, and its offer is there to be taken");
    TEST_ASSERT(held && born, "three pages, for the Proc and for its child");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

void test_mycelium_ends_with_the_receiving_end(void) {
    struct my_books before = my_read();
    struct my_two s;
    if (!my_two_make(&s, 100, 100)) {
        my_two_end(&s);
        TEST_ASSERT(false, "fixture");
        return;
    }
    hidx_t w   = (hidx_t)sys_waterhole_for_proc(s.a, 2 * PAGE_SIZE, 0);
    hidx_t eb2 = handle_dup(s.b, s.eb, MY_R);
    u64  n     = (u64)my_offer_n(s.a, s.ea, w, MY_R, 3);
    u64  m     = (u64)my_offer(s.a, s.ea, s.ea, MY_R);
    (void)handle_close(s.a, w);
    struct Handle call;
    bool got   = handle_get(s.b, s.eb, &call) == 0;
    (void)handle_close(s.b, s.eb);
    bool waits = my_held(s.a, 3) && mycelium_offers_live() == before.offers + 2;
    (void)handle_close(s.b, eb2);           // a call in flight still has the file
    bool ended = my_held(s.a, 1) && mycelium_offers_live() == before.offers &&
                 my_read().holes == before.holes;
    s64  next  = my_offer(s.a, s.ea, s.ea, MY_R);
    if (got) handle_put(&call);
    my_two_end(&s);

    TEST_ASSERT(n == 1 && m == 2 && got, "fixture");
    TEST_ASSERT(waits, "one of the receiver's two handles goes: nothing ends");
    TEST_ASSERT(ended, "with the last, what waited there ends, and its maker stops paying");
    TEST_EXPECT_EQ(next, (s64)-T_E_PIPE, "and nothing more can be offered");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// Ends that wait inside each other, which nobody can claim.
void test_mycelium_loops_end(void) {
    struct my_books before = my_read();
    bool made = true, one = true, peer = true, two = true, dropped = true, clean = true;
    for (int exit = 0; exit < 2; exit++) {
        // Of one: an end offered through itself, and an end offered to itself.
        struct Proc *p = my_proc(100);
        hidx_t x[2], y[2];
        if (!p || sys_hypha_for_proc(p, 0, 4096, x) != 0) {
            my_end(p);
            made = false;
            break;
        }
        made = my_offer(p, x[0], x[0], MY_RWT) == 1 && my_offer(p, x[0], x[1], MY_RWT) == 2 && made;
        (void)handle_close(p, x[1]);
        one = my_held(p, 2) && mycelium_offers_live() == before.offers + 2 && one;
        if (!exit) {
            (void)handle_close(p, x[0]);
            peer = my_held(p, 0) && my_read().hyphae == before.hyphae &&
                   mycelium_offers_live() == before.offers && peer;
        }
        my_end(p);
        clean = my_books_are(&before) && clean;

        // Of two.
        p = my_proc(100);
        if (!p || sys_hypha_for_proc(p, 0, 4096, x) != 0 ||
            sys_hypha_for_proc(p, 0, 4096, y) != 0) {
            my_end(p);
            made = false;
            break;
        }
        made = my_offer(p, y[0], x[1], MY_RWT) == 1 && my_offer(p, x[0], y[1], MY_RWT) == 1 && made;
        (void)handle_close(p, x[1]);
        (void)handle_close(p, y[1]);
        two = my_held(p, 4) && mycelium_offers_live() == before.offers + 2 && two;
        if (!exit) {
            (void)handle_close(p, x[0]);    // y's end goes, and x's with it
            dropped = my_held(p, 1) && mycelium_offers_live() == before.offers &&
                      sys_write_for_proc(p, y[0], (const u8 *)"x", 1) == -T_E_PIPE && dropped;
        }
        my_end(p);
        clean = my_books_are(&before) && clean;
    }
    TEST_ASSERT(made, "loops can be made");
    TEST_ASSERT(one && two, "and their maker pays for them");
    TEST_ASSERT(peer, "a loop of one ends when its maker closes its end");
    TEST_ASSERT(dropped, "a loop of two as well, all of it");
    TEST_ASSERT(clean, "and each when its maker exits: nothing is left");
}

// Each end waits inside the hypha before it. Releasing the first releases them all,
// and a release that called itself would need more stack than a thread has.
#define MY_CHAIN 1000u
void test_mycelium_long_chain(void) {
    struct my_books before = my_read();
    bool made = true, paid = true, half = true, clean = true;
    for (int exit = 0; exit < 2; exit++) {
        struct Proc *p = my_proc(3000);
        TEST_ASSERT(p != NULL, "proc_alloc");
        hidx_t first = -1, before_it = -1, e[2];
        for (u32 i = 0; made && i < MY_CHAIN; i++) {
            made = sys_hypha_for_proc(p, 0, 4096, e) == 0;
            if (!made) break;
            if (i == 0) {
                first = e[1];
            } else {
                made = my_offer(p, before_it, e[1], MY_RWT) == 1;
                (void)handle_close(p, e[1]);
            }
            before_it = e[0];
        }
        paid = my_held(p, 2 * MY_CHAIN) && paid;
        if (!exit) {
            (void)handle_close(p, first);
            half = my_held(p, MY_CHAIN) && mycelium_offers_live() == before.offers && half;
        }
        my_end(p);
        clean = my_books_are(&before) && clean;
    }
    TEST_ASSERT(made && paid, "a thousand hyphae, each waiting inside the one before");
    TEST_ASSERT(half, "all end with the first");
    TEST_ASSERT(clean, "or with their maker: nothing is left");
}

// =============================================================================
// With threads.
// =============================================================================

// A process that offers, sends the number and exits.
static struct Proc *g_my_heir;
static hidx_t       g_my_heir_end;
static u64          g_my_child_offers;
static void my_leaver(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t e[2];
    if (sys_hypha_for_proc(self, 0, 4096, e) != 0) exits("fixture");
    g_my_heir_end = my_give(self, e[1], g_my_heir, MY_RWT);
    s64 w = sys_waterhole_for_proc(self, PAGE_SIZE, 0);
    (void)handle_set_nonblock(g_my_heir, g_my_heir_end, true);
    if (g_my_heir_end < 0 || w < 0 || my_offer(self, e[0], (hidx_t)w, MY_R) != 1 ||
        sys_write_for_proc(self, e[0], (const u8 *)"1", 1) != 1) exits("offer");
    __atomic_store_n(&g_my_child_offers, mycelium_offers_live(), __ATOMIC_RELEASE);
    exits("ok");
}

void test_mycelium_exit_ends_offers_before_it_is_seen(void) {
    struct my_books before = my_read();
    g_my_heir = my_proc(100);
    TEST_ASSERT(g_my_heir != NULL, "proc_alloc");
    g_my_heir_end     = -1;
    g_my_child_offers = 0;
    int pid = rfork(RFPROC, my_leaver, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    u64  live = mycelium_offers_live();
    u8   b[4];
    s64  msg  = sys_read_for_proc(g_my_heir, g_my_heir_end, b, sizeof(b));
    s64  take = my_take(g_my_heir, g_my_heir_end, 1, 1);
    s64  eof  = sys_read_for_proc(g_my_heir, g_my_heir_end, b, sizeof(b));
    my_end(g_my_heir);

    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran");
    TEST_EXPECT_EQ(g_my_child_offers, before.offers + 1, "control: its offer was there");
    TEST_EXPECT_EQ(live, before.offers, "a parent that has waited finds none");
    TEST_ASSERT(msg == 1 && b[0] == '1', "the number can still be read");
    TEST_ASSERT(take == -T_E_NOENT && eof == 0, "and is good for nothing");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// One number wanted by two at once: another holder of the end, the maker that drops
// it, or the maker that lets go of its end. One of them gets it.
#define MY_ROUNDS 300u
static struct my_two g_my_race;
static hidx_t        g_my_race_end;             // the second holder's
static u64           g_my_race_number;          // this round's, 0 between rounds
static u32           g_my_race_done, g_my_race_wins, g_my_race_odd;
static struct t_claim_file g_my_race_cf[2];
static struct Spoor       *g_my_race_got[2];

static void my_racer(void *arg) {
    (void)arg;
    u64 seen = 0;
    for (u32 i = 0; i < MY_ROUNDS; i++) {
        u64 n;
        while ((n = __atomic_load_n(&g_my_race_number, __ATOMIC_ACQUIRE)) == seen) sched();
        seen = n;
        if (n == ~0ull) break;                  // the runner gave up
        for (u32 k = 0; k < 2; k++)
            g_my_race_cf[k] = (struct t_claim_file){ .kinds = SYS_OFFER_KINDS_ALL,
                                                     .rights = MY_R, .size = MY_ANY };
        bool told;
        s64 rc = sys_claim_for_proc(g_my_race.b, g_my_race.eb, n, g_my_race_cf, 2, 0,
                                    g_my_race_got, &told);
        if (rc == 0) {
            g_my_race_wins++;
            for (u32 k = 0; k < 2; k++) {
                spoor_clunk(g_my_race_got[k]);
                (void)handle_close(g_my_race.b, g_my_race_cf[k].fd);
            }
        } else if (rc != -T_E_NOENT) {
            g_my_race_odd++;
        }
        __atomic_store_n(&g_my_race_done, i + 1, __ATOMIC_RELEASE);
    }
    exits("ok");
}

void test_mycelium_one_winner(void) {
    struct my_books before = my_read();
    if (!my_two_make(&g_my_race, 100, 100)) {
        my_two_end(&g_my_race);
        TEST_ASSERT(false, "fixture");
        return;
    }
    struct Proc *a = g_my_race.a, *c = my_proc(100);
    g_my_race_end    = c ? my_give(g_my_race.b, g_my_race.eb, c, MY_RWT) : -1;
    hidx_t w         = (hidx_t)sys_waterhole_for_proc(a, 2 * PAGE_SIZE, 0);
    struct Handle end;
    bool got = c && handle_get(a, g_my_race.ea, &end) == 0;
    // Keeps the maker's end open while the maker has no handle to it.
    hidx_t spare = c ? my_give(a, g_my_race.ea, c, MY_RWT) : -1;
    g_my_race_number = 0;
    g_my_race_done = g_my_race_wins = g_my_race_odd = 0;
    int pid = got && g_my_race_end >= 0 && w >= 0 && spare >= 0
            ? rfork(RFPROC, my_racer, NULL) : -1;

    u32 mine = 0, freed = 0, lost = 0, odd = 0, i = 0;
    struct test_limit deadline = test_limit(TEST_YIELD_BUDGET_NS);
    for (; pid > 0 && i < MY_ROUNDS; i++) {
        s64 n = my_offer_n(a, g_my_race.ea, w, MY_R, 2);
        if (n <= 0) { odd++; break; }
        u32 won = g_my_race_wins;
        __atomic_store_n(&g_my_race_number, (u64)n, __ATOMIC_RELEASE);
        s64 rc;
        if (i % 3 == 0) {
            rc = my_take(c, g_my_race_end, (u64)n, 2);
            if (rc >= 0) {
                (void)handle_close(c, fx_my_cf()[0].fd);
                (void)handle_close(c, fx_my_cf()[1].fd);
                rc = 0;
            }
        } else if (i % 3 == 1) {
            rc = my_drop(a, g_my_race.ea, (u64)n);
        } else {
            (void)handle_close(a, g_my_race.ea);
            rc = 1;                             // it does not say who was first
        }
        while (__atomic_load_n(&g_my_race_done, __ATOMIC_ACQUIRE) != i + 1 &&
               test_limit_left(&deadline)) sched();
        if (__atomic_load_n(&g_my_race_done, __ATOMIC_ACQUIRE) != i + 1) { lost++; break; }
        bool theirs = g_my_race_wins == won + 1;
        if (rc == 1) {
            freed++;
            spoor_ref(end.obj);
            hidx_t back = handle_alloc(a, KOBJ_SPOOR, MY_RWT, end.obj);
            if (back != g_my_race.ea) { odd++; break; }
        } else {
            if (rc == 0) mine++;
            else if (rc != -T_E_NOENT) odd++;
            if ((rc == 0) == theirs) odd++;     // both, or neither
        }
        if (mycelium_offers_live() != before.offers || !my_held(a, 1 + 2)) { odd++; break; }
    }
    __atomic_store_n(&g_my_race_number, ~0ull, __ATOMIC_RELEASE);
    int status = -1;
    int reaped = pid > 0 ? wait_pid(&status) : -1;
    bool books = my_held(g_my_race.b, 1);
    if (got) handle_put(&end);
    my_end(c);
    my_two_end(&g_my_race);

    TEST_ASSERT(pid > 0 && reaped == pid && status == 0, "the racer ran");
    TEST_ASSERT(i == MY_ROUNDS && lost == 0, "every round");
    TEST_ASSERT(odd == 0 && g_my_race_odd == 0, "one of the two gets it and the other ENOENT");
    TEST_ASSERT(books && freed == MY_ROUNDS / 3 && mine <= 2 * (MY_ROUNDS / 3),
                "and after each round nobody pays for anything that is gone");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// =============================================================================
// The system calls, from a child with memory of its own.
// =============================================================================

#define MY_LEGS 29
static volatile s64 g_my_leg[MY_LEGS];
static u32 g_my_nlegs;
static void my_note(s64 v) {
    if (g_my_nlegs < MY_LEGS) g_my_leg[g_my_nlegs++] = v;
}
static s64 my_call(u64 nr, u64 a, u64 b, u64 c, u64 d, u64 e) {
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = a;
    x.regs[1] = b;
    x.regs[2] = c;
    x.regs[3] = d;
    x.regs[4] = e;
    x.regs[8] = nr;
    TEST_SYSCALL_DISPATCH(&x);
    return (s64)x.regs[0];
}

static void my_caller(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t e[2];
    s64 va = sys_burrow_attach_for_proc(self, 3 * PAGE_SIZE);
    s64 w  = sys_waterhole_for_proc(self, 100, 0);
    if (va <= 0 || w < 0 || sys_hypha_for_proc(self, 0, 4096, e) != 0) exits("fixture");
    const u64 u = (u64)va, nowhere = u + (1ull << 30), ro = u + 2 * PAGE_SIZE;
    const u64 x = (u64)e[0], y = (u64)e[1];
    g_my_of[0] = (struct t_offer_file){ .fd = (u32)w, .rights = MY_R };
    g_my_of[1] = (struct t_offer_file){ .fd = (u32)e[0], .rights = MY_RWT };
    my_accept(0, SYS_OFFER_KINDS_ALL, MY_R, 100);
    my_accept(1, SYS_OFFER_KINDS_ALL, MY_RW, 4096);
    if (uaccess_copy_out(u, g_my_of, 2 * sizeof(g_my_of[0])) != 0 ||
        uaccess_copy_out(u + PAGE_SIZE, fx_my_cf(), 2 * sizeof(fx_my_cf()[0])) != 0 ||
        uaccess_copy_out(ro, fx_my_cf(), 2 * sizeof(fx_my_cf()[0])) != 0 ||
        sys_burrow_protect_for_proc(self, ro, PAGE_SIZE, BURROW_PROT_READ, 0) != 0) exits("fixture");

    my_note(my_call(SYS_OFFER, x, nowhere, 2, 0, 0));                       // 0
    my_note(my_call(SYS_OFFER, x, u, 0, 0, 0));                             // 1
    my_note(my_call(SYS_OFFER, x, u, 1ull << 32 | 2, 0, 0));                // 2
    my_note(my_call(SYS_OFFER, x, u, 2, 1ull << 32, 0));                    // 3
    my_note(my_call(SYS_OFFER, x | 1ull << 32, u, 2, 0, 0));                // 4
    my_note(my_call(SYS_OFFER, x, u, 2, 0, 0));                             // 5  number 1

    my_note(my_call(SYS_CLAIM, y, 1, nowhere, 2, 0));                       // 6
    my_note(my_call(SYS_CLAIM, y, 1, u + PAGE_SIZE, 2, 1ull << 32));        // 7
    my_note(my_call(SYS_CLAIM, y, 1ull << 32 | 1, u + PAGE_SIZE, 2, 0));    // 8
    my_note(my_call(SYS_CLAIM, y, 1, u + PAGE_SIZE, 1, 0));                 // 9
    my_note(my_call(SYS_CLAIM, y, 1, u + PAGE_SIZE, 2, 1));                 // 10
    struct t_claim_file f[2];
    bool in = uaccess_copy_in(f, u + PAGE_SIZE, sizeof(f)) == 0;
    my_note(in && f[0].kinds == SYS_OFFER_WATERHOLE && f[0].size == 100 &&
            f[1].kinds == SYS_OFFER_HYPHA && f[1].size == 4096);            // 11
    my_note(in && my_same_file(self, f[0].fd, self, (hidx_t)w) &&
            my_same_file(self, f[1].fd, self, e[0]) &&
            my_rights(self, f[1].fd) == MY_RW &&
            handle_get_cloexec(self, f[0].fd) == 1);                        // 12

    // The answer cannot be written: the group is gone and its handles are closed.
    my_note(my_call(SYS_OFFER, x, u, 2, 0, 0));                             // 13 number 2
    int had = handle_table_count(self->handles);
    my_note(my_call(SYS_CLAIM, y, 2, ro, 2, 0));                            // 14
    my_note(handle_table_count(self->handles) - had);                       // 15
    my_note(my_call(SYS_CLAIM, y, 2, 0, 0, SYS_CLAIM_DROP));                // 16
    // One that nobody accepts says what it is, and waits.
    my_note(my_call(SYS_OFFER, x, u, 1, 0, 0));                             // 17 number 3
    my_accept(0, SYS_OFFER_HYPHA, MY_R, 100);
    if (uaccess_copy_out(u + PAGE_SIZE, fx_my_cf(), sizeof(fx_my_cf()[0])) != 0) exits("fixture");
    my_note(my_call(SYS_CLAIM, y, 3, u + PAGE_SIZE, 1, 0));                 // 18
    in = uaccess_copy_in(f, u + PAGE_SIZE, sizeof(f[0])) == 0;
    my_note(in && f[0].kinds == SYS_OFFER_WATERHOLE && f[0].fd == -1);      // 19
    my_note(my_call(SYS_CLAIM, y, 3, u, 0, SYS_CLAIM_DROP));                // 20
    my_note(my_call(SYS_CLAIM, y, 3, 0, 0, SYS_CLAIM_DROP));                // 21
    // More files than the calls have room for on their stacks: the records are call pages
    // of the Proc, here one that is not the system's. Two blocks each way, a page each.
    for (u32 i = 0; i < 9u; i++) {
        g_my_of[i] = (struct t_offer_file){ .fd = (u32)w, .rights = MY_R };
        my_accept(i, SYS_OFFER_WATERHOLE, MY_R, 100);
    }
    if (uaccess_copy_out(u, g_my_of, 9 * sizeof(g_my_of[0])) != 0 ||
        uaccess_copy_out(u + PAGE_SIZE, fx_my_cf(), 9 * sizeof(fx_my_cf()[0])) != 0) exits("fixture");
    const u32 who = self->principal_id, budget = self->page_budget;
    self->principal_id = 0xC0FFEEu;
    for (u32 k = 0, no = 0; k < 2u; k++, no = 0) {
        s64 rc = 0;
        for (self->page_budget = 0; self->page_budget < 3u && rc <= 0; self->page_budget++) {
            rc = k == 0 ? my_call(SYS_OFFER, x, u, 9, 0, 0)
                        : my_call(SYS_CLAIM, y, 4, u + PAGE_SIZE, 9, 0) == 0 ? 1 : -T_E_NOMEM;
            no += rc == -T_E_NOMEM;
        }
        my_note(no);                                                        // 22, 24
        my_note(rc);                                                        // 23 number 4, 25
    }
    my_note(self->call_pages);                                              // 26
    self->principal_id = who;
    self->page_budget  = budget;
    // Linux's setgid has offer's number.
    self->phenotype = PHENO_LINUX;
    my_note(my_call(SYS_OFFER, x, u, 2, 0, 0) > 0);                         // 27
    my_note(my_call(SYS_CLAIM, y, 1, u + PAGE_SIZE, 1, 0));                 // 28
    self->phenotype = PHENO_NATIVE;
    exits("ok");
}

void test_mycelium_system_calls(void) {
    struct my_books before = my_read();
    g_my_nlegs = 0;
    for (u32 i = 0; i < MY_LEGS; i++) g_my_leg[i] = -7777;
    int pid = rfork(RFPROC, my_caller, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && got == pid && status == 0, "the child ran its calls");
    TEST_EXPECT_EQ(g_my_leg[0], (s64)-T_E_FAULT, "an array that is not there: EFAULT");
    TEST_ASSERT(g_my_leg[1] == -T_E_INVAL && g_my_leg[2] == -T_E_INVAL, "a count of 0, and one past 32 bits");
    TEST_ASSERT(g_my_leg[3] == -T_E_INVAL && g_my_leg[4] == -T_E_BADF, "a flag and an end past 32 bits");
    TEST_EXPECT_EQ(g_my_leg[5], (s64)1, "the number");
    TEST_ASSERT(g_my_leg[6] == -T_E_FAULT && g_my_leg[7] == -T_E_INVAL, "a claim refuses the same");
    TEST_EXPECT_EQ(g_my_leg[8], (s64)-T_E_NOENT, "all 64 bits of the number count");
    TEST_EXPECT_EQ(g_my_leg[9], (s64)-T_E_RANGE, "another size of group");
    TEST_ASSERT(g_my_leg[10] == 0 && g_my_leg[11] == 1, "claimed, and the array says what it got");
    TEST_EXPECT_EQ(g_my_leg[12], (s64)1, "the files, with the rights and the flag asked for");
    TEST_ASSERT(g_my_leg[13] == 2 && g_my_leg[14] == -T_E_FAULT, "an array that cannot be written: EFAULT");
    TEST_ASSERT(g_my_leg[15] == 0 && g_my_leg[16] == -T_E_NOENT, "no handle stays, and the offer is gone");
    TEST_ASSERT(g_my_leg[17] == 3 && g_my_leg[18] == -T_E_INVAL && g_my_leg[19] == 1,
                "one that is not accepted says what it is");
    TEST_ASSERT(g_my_leg[20] == -T_E_INVAL && g_my_leg[21] == 0, "and waits until it is dropped, with no array");
    TEST_ASSERT(g_my_leg[22] == 2 && g_my_leg[23] == 4, "nine files are offered with room for two pages");
    TEST_ASSERT(g_my_leg[24] == 2 && g_my_leg[25] == 1, "and claimed with as much");
    TEST_EXPECT_EQ(g_my_leg[26], (s64)0, "and none of it stays counted");
    TEST_ASSERT(g_my_leg[27] == 0 && g_my_leg[28] == -T_E_NOSYS, "a Linux process has neither call");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// Whoever closes an end releases what waited there, however much its sender arranged,
// many files or a few large ones: the call gives its CPU away as it goes.
#define MY_LOAD 200u
static u32  g_my_load, g_my_pages;      // so many files, of so many pages each
static u32  g_my_shut;
static bool g_my_beside;
static struct Spoor *g_my_self_file;
static struct Proc  *g_my_self_proc;
static u32  g_my_self_held;
static struct offer_box g_my_self_box;
static struct retain_unit *g_my_units[MY_LOAD + 1];     // c->aux is one of them
static struct retainee my_dev_held(struct Spoor *c) {
    return (struct retainee){ c->aux, c == g_my_self_file ? 3 : g_my_pages };
}
static u32 my_dev_kind(struct Spoor *c, u64 *size) {
    (void)c;
    *size = PAGE_SIZE;
    return SYS_OFFER_WATERHOLE;
}
static struct Proc *g_my_maker;         // ends inside the next close, if there is one
static u64          g_my_maker_left;    // what every claim costs then
static int my_dev_fd_close(struct Spoor *c, bool heard) {
    (void)heard;
    if (g_my_maker) {
        struct Proc *gone = g_my_maker;
        g_my_maker = NULL;
        my_end(gone);
        g_my_maker_left = account_used(account_root(), CLASS_RETAIN);
        return 0;
    }
    if (c == g_my_self_file) {
        g_my_self_held = handle_held_pages(g_my_self_proc);
        return 0;
    }
    if (++g_my_shut == 1) (void)test_beside_start();
    if (g_my_shut == g_my_load) g_my_beside = test_beside_ran();
    return 0;
}
static int my_dev_close(struct Spoor *c) {
    retain_object_gone(c->aux);
    return 0;
}
static struct offer_box *my_dev_offers(struct Spoor *c, u32 *side) {
    *side = 0;
    return c == g_my_self_file ? &g_my_self_box : NULL;
}
static struct Dev g_my_dev = { .dc = 'h', .name = "load", .held = my_dev_held,
                               .offer_kind = my_dev_kind, .fd_close = my_dev_fd_close,
                               .close = my_dev_close, .offers = my_dev_offers };
static struct Spoor *my_dev_new(u32 i) {
    struct Spoor *c = spoor_alloc(&g_my_dev);
    if (c) c->aux = &g_my_units[i];
    return c;
}

static void my_loaded(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    static struct handle_file f[MY_LOAD];
    hidx_t e[2];
    if (sys_hypha_for_proc(self, 0, 4096, e) != 0) exits("fixture");
    for (u32 i = 0; i < g_my_load; i++) {
        struct Spoor *c = my_dev_new(i);
        f[i] = (struct handle_file){ .h = c ? handle_alloc(self, KOBJ_SPOOR, MY_RWT, c) : -1,
                                     .rights = RIGHT_READ };
        if (f[i].h < 0) exits("fixture");
    }
    if (mycelium_offer(self, e[0], f, g_my_load) != 1) exits("offer");
    for (u32 i = 0; i < g_my_load; i++)
        if (handle_close(self, f[i].h) != 0) exits("close");
    if (g_my_shut != 0) exits("early");
    if (my_call(SYS_CLOSE, (u64)e[1], 0, 0, 0, 0) != 0) exits("the end");
    exits("ok");
}

static bool my_release(u32 files, u32 pages) {
    g_my_self_file = NULL;
    g_my_load      = files;
    g_my_pages     = pages;
    g_my_shut      = 0;
    g_my_beside    = false;
    int pid = rfork(RFPROC, my_loaded, NULL);
    int status = -1;
    int got = pid > 0 ? wait_pid(&status) : -1;
    return test_beside_end() && pid > 0 && got == pid && status == 0 && g_my_shut == files;
}

void test_mycelium_release_gives_way(void) {
    struct my_books before = my_read();
    bool many = my_release(MY_LOAD, 1),   many_way  = g_my_beside;
    bool large = my_release(2, 4096),     large_way = g_my_beside;
    bool small = my_release(2, 1),        small_way = g_my_beside;
    TEST_ASSERT(many && large && small, "each child ran, and its close released every file");
    TEST_ASSERT(many_way, "many files: a thread beside it ran before the last");
    TEST_ASSERT(large_way, "two large ones: between them");
    TEST_ASSERT(!small_way, "control: two small ones are given back in one go");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// An end that waits in an offer made through itself: its maker's last close ends the
// offer and the file, and the pages are counted until the file has gone.
void test_mycelium_an_end_on_itself(void) {
    struct my_books before = my_read();
    struct Proc  *p = my_proc(10);
    struct Spoor *c = my_dev_new(MY_LOAD);
    g_my_self_box  = (struct offer_box){ 0 };
    g_my_self_file = c;
    g_my_self_proc = p;
    g_my_self_held = ~0u;
    hidx_t h = p && c ? handle_alloc(p, KOBJ_SPOOR, MY_RWT, c) : -1;
    struct handle_file f = { .h = h, .rights = RIGHT_READ };
    s64  no   = h >= 0 ? mycelium_offer(p, h, &f, 1) : -1;
    bool one  = h >= 0 && my_held(p, 3);
    int  cl   = h >= 0 ? handle_close(p, h) : -1;
    bool none = p && my_held(p, 0);
    if (h < 0 && c) spoor_clunk(c);
    if (p) my_end(p);
    g_my_self_file = NULL;
    TEST_ASSERT(h >= 0 && no == 1 && one, "offered on itself, a file is paid for once");
    TEST_EXPECT_EQ(cl, 0, "its last handle closes");
    TEST_EXPECT_EQ(g_my_self_held, 3u, "it is still paid for while it closes");
    TEST_ASSERT(none, "and then no longer");
    TEST_ASSERT(my_books_are(&before), "and no offer is left");
}

// =============================================================================
// What a file costs its holders' accounts (SHARED-MEMORY-ACCOUNTING.md section 16).
// Every test above asks that too, through my_held and my_books.
// =============================================================================

// Each way a table comes to pay for files it had not named, as one call that can be made
// again and again.
enum { MW_HYPHA, MW_HOLE, MW_SIZE, MW_ALLOC, MW_FILES, MW_SWAP, MW_CLAIM, MW_FORK, MW_ENDOW, MW_WAYS };
struct my_ways {
    struct my_two s;            // a: its end, two waterholes of two pages, one of them at
    hidx_t        w[3], bare;   //    two numbers, and one that has no size
    struct Handle f[2];         // the files of w[0] and w[1]
    u64           n;            // a's offer of the two, waiting at b's end
    hidx_t        swap;         // b's second handle to its end
    struct Proc  *kid;
    hidx_t        got[2];
};
#define MW_A 5u
#define MW_B 1u
static const struct { u32 files, a, b, kid; } g_my_way[MW_WAYS] = {
    [MW_HYPHA] = { 2, MW_A + 2, MW_B,     0 }, [MW_HOLE]  = { 1, MW_A + 1, MW_B,     0 },
    [MW_SIZE]  = { 1, MW_A + 2, MW_B,     0 }, [MW_ALLOC] = { 1, MW_A,     MW_B + 2, 0 },
    [MW_FILES] = { 2, MW_A,     MW_B + 4, 0 }, [MW_SWAP]  = { 1, MW_A,     MW_B + 2, 0 },
    [MW_CLAIM] = { 2, MW_A,     MW_B + 4, 0 }, [MW_FORK]  = { 3, MW_A,     MW_B,     MW_A },
    [MW_ENDOW] = { 2, MW_A,     MW_B,     4 },
};

static bool mw_offer(struct my_ways *x) {
    for (u32 i = 0; i < 2; i++) g_my_of[i] = (struct t_offer_file){ .fd = (u32)x->w[i], .rights = MY_R };
    s64 n = sys_offer_for_proc(x->s.a, x->s.ea, g_my_of, 2, 0);
    x->n = n > 0 ? (u64)n : 0;
    return n > 0;
}
static bool mw_make(struct my_ways *x) {
    *x = (struct my_ways){ 0 };
    if (!my_two_make(&x->s, 100, 100)) return false;
    x->w[0] = (hidx_t)sys_waterhole_for_proc(x->s.a, 2 * PAGE_SIZE, 0);
    x->w[1] = (hidx_t)sys_waterhole_for_proc(x->s.a, 2 * PAGE_SIZE, 0);
    x->w[2] = handle_dup(x->s.a, x->w[0], MY_R);
    x->bare = (hidx_t)sys_waterhole_for_proc(x->s.a, 0, 0);
    x->swap = handle_dup(x->s.b, x->s.eb, MY_R);
    return x->w[2] >= 0 && x->bare >= 0 && x->swap >= 0 &&
           handle_get(x->s.a, x->w[0], &x->f[0]) == 0 && handle_get(x->s.a, x->w[1], &x->f[1]) == 0 &&
           mw_offer(x);
}
static s64 mw_go(struct my_ways *x, u32 way) {
    struct Proc *a = x->s.a, *b = x->s.b;
    s64 rc = -1;
    switch (way) {
    case MW_HYPHA: return sys_hypha_for_proc(a, 0, 4096, x->got);
    case MW_HOLE:  return x->got[0] = (hidx_t)sys_waterhole_for_proc(a, PAGE_SIZE, 0);
    case MW_SIZE:  return sys_wstat_for_proc(a, x->bare, T_WSTAT_SIZE, 0, 0, 0, 2 * PAGE_SIZE, NULL);
    case MW_ALLOC:
        spoor_ref(x->f[0].obj);
        rc = x->got[0] = handle_alloc(b, KOBJ_SPOOR, MY_R, x->f[0].obj);
        if (rc < 0) spoor_clunk(x->f[0].obj);
        return rc;
    case MW_FILES: {
        for (u32 i = 0; i < 2; i++) x->got[i] = handle_reserve(b, 0);
        const struct handle_file f[2] = { { x->got[0], MY_R, x->f[0].obj }, { x->got[1], MY_R, x->f[1].obj } };
        for (u32 i = 0; i < 2; i++) spoor_ref(f[i].c);
        rc = handle_install_reserved_files(b, f, 2, false, 0);
        for (u32 i = 0; rc < 0 && i < 2; i++) {
            handle_unreserve(b, f[i].h);
            spoor_clunk(f[i].c);
        }
        return rc;
    }
    case MW_SWAP: {
        struct Handle was;
        if (handle_get(b, x->swap, &was) != 0) return -1;
        spoor_ref(x->f[0].obj);
        rc = handle_replace(b, x->swap, was.obj, KOBJ_SPOOR, MY_R, x->f[0].obj);
        if (rc < 0) spoor_clunk(x->f[0].obj);
        handle_put(&was);
        return rc < 0 ? -T_E_NOMEM : rc;        // a swap has one word for every refusal
    }
    case MW_CLAIM:
        rc = my_take(b, x->s.eb, x->n, 2);
        for (u32 i = 0; i < 2; i++) x->got[i] = fx_my_cf()[i].fd;
        return rc;
    default: {
        x->kid = my_proc(100);
        if (!x->kid) return -1;
        const u32 fds[3] = { (u32)x->w[0], (u32)x->w[2], (u32)x->w[1] };
        const struct handle_endowment give = { .from = a, .fds = fds, .n = 3, .limit = 100 };
        rc = way == MW_FORK ? handle_table_copy_into(x->kid, a) : handle_table_endow(x->kid, &give);
        if (rc >= 0) return rc;
        my_end(x->kid);
        x->kid = NULL;
        return rc;
    }
    }
}
// Undoes a call that was not refused.
static bool mw_undo(struct my_ways *x, u32 way) {
    struct Proc *a = x->s.a, *b = x->s.b;
    switch (way) {
    case MW_HYPHA: return handle_close(a, x->got[0]) == 0 && handle_close(a, x->got[1]) == 0;
    case MW_HOLE:  return handle_close(a, x->got[0]) == 0;
    case MW_SIZE:
        if (handle_close(a, x->bare) != 0) return false;
        return (x->bare = (hidx_t)sys_waterhole_for_proc(a, 0, 0)) >= 0;
    case MW_ALLOC: return handle_close(b, x->got[0]) == 0;
    case MW_FILES: return handle_close(b, x->got[0]) == 0 && handle_close(b, x->got[1]) == 0;
    case MW_SWAP:
        if (handle_close(b, x->swap) != 0) return false;
        return (x->swap = handle_dup(b, x->s.eb, MY_R)) >= 0;
    case MW_CLAIM:
        return handle_close(b, x->got[0]) == 0 && handle_close(b, x->got[1]) == 0 && mw_offer(x);
    default:
        my_end(x->kid);
        x->kid = NULL;
        return true;
    }
}
static bool mw_paid(const struct my_ways *x, u32 a, u32 b) {
    return my_held(x->s.a, a) && my_held(x->s.b, b);
}

// A claim takes a unit for each file and a member for each account above its holder, two
// here: refused at each of those in turn, every way leaves all as it was and works after.
void test_mycelium_a_refused_claim_changes_nothing(void) {
    struct my_books before = my_read();
    struct my_ways x;
    bool made = mw_make(&x) && mw_paid(&x, MW_A, MW_B);
    static const char *const cache[2] = { "retain_unit", "retain_member" };
    u32 units = 0, members = 0, clean = 0, works = 0, want = 0;
    for (u32 way = 0; made && way < MW_WAYS; way++) {
        want += g_my_way[way].files;
        for (u32 c = 0; c < 2; c++) {
            for (u32 skip = 0; ; skip++) {
                struct my_books now = my_read();
                u64 installs = handle_table_installs(x.s.a) + handle_table_installs(x.s.b);
                kmem_cache_test_refuse(cache[c], skip);
                s64  rc  = mw_go(&x, way);
                bool hit = kmem_cache_test_refused();
                if (!hit) {
                    bool paid = rc >= 0 && mw_paid(&x, g_my_way[way].a, g_my_way[way].b) &&
                                (!x.kid || my_held(x.kid, g_my_way[way].kid));
                    works += rc >= 0 && mw_undo(&x, way) && paid && mw_paid(&x, MW_A, MW_B);
                    break;
                }
                if (c) members++;
                else   units++;
                clean += rc == -T_E_NOMEM && my_books_are(&now) && mw_paid(&x, MW_A, MW_B) &&
                         handle_table_installs(x.s.a) + handle_table_installs(x.s.b) == installs;
                if (rc >= 0) (void)mw_undo(&x, way);
            }
        }
    }
    for (u32 i = 0; i < 2; i++) handle_put(&x.f[i]);
    my_two_end(&x.s);

    TEST_ASSERT(made, "two tables, two files, and an offer of both");
    TEST_EXPECT_EQ(units, want, "a unit for each file that a table comes to pay for, and no more");
    TEST_EXPECT_EQ(members, 2u * want, "and a member for its account and the root");
    TEST_EXPECT_EQ(clean, units + members, "each refused: ENOMEM, and all is as it was");
    TEST_EXPECT_EQ(works, 2u * MW_WAYS, "and with memory each works, and is paid for and given back");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// Between its two looks a claim holds no lock. What a peer can do then: end the offer, so
// that the file's memory is gone; take it first; or put another end at the number, one
// where an offer of the same number waits, or the maker's own.
enum { ML_DROP, ML_TAKE, ML_OTHER, ML_MAKERS, ML_WAYS };
struct my_look {
    struct my_two s;
    u32    way;
    u64    n;
    hidx_t other, makers;       // b's: an end of another hypha, and the end a offers through
    bool   ran, ok;
};
static void my_look_turn(void *arg) {
    struct my_look *l = arg;
    l->ran = true;
    switch (l->way) {
    case ML_DROP:
        l->ok = my_drop(l->s.a, l->s.ea, l->n) == 0 && my_held(l->s.a, 1);
        return;
    case ML_TAKE: {
        struct t_claim_file w = { .kinds = SYS_OFFER_KINDS_ALL, .rights = MY_R, .size = MY_ANY };
        struct Spoor *got;
        bool told;
        l->ok = mycelium_claim(l->s.b, l->s.eb, l->n, &w, 1, false, &got, &told) == 0;
        if (l->ok) spoor_clunk(got);
        return;
    }
    default:
        l->ok = handle_dup_to_checked(l->s.b, l->way == ML_OTHER ? l->other : l->makers,
                                      l->s.eb, false) == l->s.eb;
    }
}

void test_mycelium_the_offer_may_go_between_the_looks(void) {
    struct my_books before = my_read();
    s64  rc[ML_WAYS];
    bool fix = true, turns = true, freed = true, once = true, right = true, waits = true;
    for (u32 way = 0; way < ML_WAYS; way++) {
        struct my_look l = { .way = way };
        rc[way] = 0;
        hidx_t y[2] = { -1, -1 };
        bool ok = my_two_make(&l.s, 100, 100) && sys_hypha_for_proc(l.s.b, 0, 4096, y) == 0;
        hidx_t w = ok ? (hidx_t)sys_waterhole_for_proc(l.s.a, 2 * PAGE_SIZE, 0) : -1;
        hidx_t v = ok ? (hidx_t)sys_waterhole_for_proc(l.s.b, 3 * PAGE_SIZE, 0) : -1;
        u64 same = 0;
        if (w >= 0 && v >= 0) {
            l.n      = (u64)my_offer(l.s.a, l.s.ea, w, MY_R);
            same     = (u64)my_offer(l.s.b, y[0], v, MY_R);
            l.other  = y[1];
            l.makers = my_give(l.s.a, l.s.ea, l.s.b, MY_RWT);
            ok = handle_close(l.s.a, w) == 0 && handle_close(l.s.b, v) == 0 && l.n == 1 && same == 1 &&
                 l.makers >= 0 && my_held(l.s.a, 3) && my_held(l.s.b, 7);
        }
        fix = fix && ok && w >= 0 && v >= 0;
        if (ok && w >= 0 && v >= 0) {
            mycelium_looked_hook_for_test(l.s.b, my_look_turn, &l);
            rc[way] = my_take(l.s.b, l.s.eb, l.n, 1);
            mycelium_looked_hook_for_test(NULL, NULL, NULL);
            turns = turns && l.ran && l.ok;
            if (way == ML_DROP) freed = my_held(l.s.b, 7) && my_held(l.s.a, 1);
            if (way == ML_TAKE) once  = my_held(l.s.b, 9) && my_held(l.s.a, 1);
            // b's end has closed, and with it what a had offered there.
            if (way >= ML_OTHER) right = right && my_held(l.s.b, 6) && my_held(l.s.a, 1);
            if (way == ML_OTHER) waits = my_take(l.s.b, l.s.eb, same, 1) >= 0 && my_held(l.s.b, 6);
        }
        my_two_end(&l.s);
    }
    TEST_ASSERT(fix, "two hyphae, and an offer with the same number on each");
    TEST_ASSERT(turns, "the peer's turn came each time");
    TEST_EXPECT_EQ(rc[ML_DROP], (s64)-T_E_NOENT, "the offer dropped: ENOENT");
    TEST_ASSERT(freed, "and nobody pays for its file any more");
    TEST_EXPECT_EQ(rc[ML_TAKE], (s64)-T_E_NOENT, "taken first by a sibling: ENOENT");
    TEST_ASSERT(once, "and the two pay for the file once");
    TEST_EXPECT_EQ(rc[ML_OTHER], (s64)-T_E_BADF, "another hypha's end at the number: EBADF");
    TEST_EXPECT_EQ(rc[ML_MAKERS], (s64)-T_E_BADF, "or this one's other end");
    TEST_ASSERT(right, "with nothing installed or paid for");
    TEST_ASSERT(waits, "and the offer that waits there is untouched");
    TEST_ASSERT(my_books_are(&before), "nothing is left");
}

// The release of an offer can outlast its maker: here the maker's Proc ends inside the
// close of the first of its two files. Its claims keep its account until they are settled.
void test_mycelium_a_maker_gone_still_settles(void) {
    struct my_books before = my_read();
    u64 base = account_used(account_root(), CLASS_RETAIN);
    struct my_two s;
    bool ok = my_two_make(&s, 100, 100);
    g_my_self_file = NULL;
    g_my_load      = ~0u;                       // no close is the first or the last
    g_my_shut      = 1;
    g_my_pages     = 4;
    g_my_maker_left = 0;
    hidx_t h[2] = { -1, -1 };
    for (u32 i = 0; ok && i < 2; i++) {
        struct Spoor *c = my_dev_new(i);
        h[i] = c ? handle_alloc(s.a, KOBJ_SPOOR, MY_RWT, c) : -1;
        if (c && h[i] < 0) spoor_clunk(c);
        ok = h[i] >= 0;
        g_my_of[i] = (struct t_offer_file){ .fd = (u32)h[i], .rights = MY_R };
    }
    s64  n     = ok ? sys_offer_for_proc(s.a, s.ea, g_my_of, 2, 0) : -1;
    bool loose = n == 1 && handle_close(s.a, h[0]) == 0 && handle_close(s.a, h[1]) == 0 && my_held(s.a, 9);
    s64  drop  = -1;
    if (loose) {
        g_my_maker = s.a;
        drop = my_drop(s.b, s.eb, (u64)n);
        if (!g_my_maker) s.a = NULL;
        g_my_maker = NULL;
    }
    bool gone = loose && !s.a, paid = my_held(s.b, 1);
    my_two_end(&s);

    TEST_ASSERT(loose, "two files of four pages that only an offer names");
    TEST_ASSERT(drop == 0 && gone, "the offer is dropped, and its maker ends in the first close");
    TEST_EXPECT_EQ(g_my_maker_left, base + 8u + 1u, "both files are claimed still, on an account without a Proc");
    TEST_ASSERT(paid, "the other end's holder pays for its queue");
    TEST_ASSERT(my_books_are(&before), "nothing is left, the account included");
}

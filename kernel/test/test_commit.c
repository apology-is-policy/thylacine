// SYS_BURROW_COMMIT (ARCHITECTURE 6.5, "Commit"; SHARED-MEMORY-ACCOUNTING.md 21). What a
// range costs is not computed here: a second Proc touches the same pages in the same space,
// and what that took is what the call may take, to the page.
#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/fault.h"
#include "../../arch/arm64/mmu.h"
#include "../../mm/phys.h"

#define P       PAGE_SIZE
#define RW      ((u64)(BURROW_PROT_READ | BURROW_PROT_WRITE))
#define NOMEM   (-(s64)T_E_NOMEM)
#define INVAL   (-(s64)T_E_INVAL)
#define GIB     (1ull << 30)
#define CC(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)

static s64 commit(struct Proc *p, u64 va, u64 pages) { return sys_burrow_commit_for_proc(p, va, pages * P); }

static bool touch(struct Proc *p, u64 va, u32 pages) {
    for (u32 i = 0; i < pages; i++) {
        const struct fault_info fi = { .vaddr = va + i * P, .ec = 0x24, .fsc = 0x07, .fault_level = 3,
                                       .from_user = true, .is_write = true, .is_translation = true };
        if (userland_demand_page(p, &fi) != FAULT_HANDLED) return false;
    }
    return true;
}
static bool writable(struct Proc *p, u64 va, u32 pages) {
    bool all = true;
    for (u32 i = 0; i < pages; i++) all = all && mmu_user_pte_admits(p->as, va + i * P, true, false);
    return all;
}
static struct page *page_in(struct AddrSpace *as, u64 va) {
    struct Vma *v = vma_lookup_in(as, va);
    return v ? burrow_lazy_slot_for_test(v->burrow, (size_t)((v->burrow_offset + (va - v->vaddr_start)) / P)) : NULL;
}
static u32 *words(struct AddrSpace *as, u64 va) {
    struct page *pg = page_in(as, va);
    return pg ? (u32 *)pa_to_kva(page_to_pa(pg)) : NULL;
}
static u32 word(struct Proc *p, u64 va) {
    const u32 *w = words(p->as, va);
    return w ? w[0] : ~0u;
}

// What a refused call may not move.
struct held { u32 count, tables, pool; u64 free; };
static struct held held_by(struct Proc *p) {
    return (struct held){ p->as->page_count, p->as->pgtable_pages, capacity_pool_charged(), test_free_pages_settled() };
}
static bool as_held(struct Proc *p, struct held h) {
    const struct held n = held_by(p);
    return n.count == h.count && n.tables == h.tables && n.pool == h.pool && n.free == h.free;
}

static void end(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// 600 pages over the end of a table and of a leaf of the map. With one page less than the
// touches of its twin took, by the space's budget and then by the pool, nothing has moved;
// with exactly that all of it is there, and again for nothing, past a budget cut since too.
void test_commit_whole_or_nothing(void) {
    const char *error = NULL;
    u32 parked = 0;
    (void)image_cache_evict_idle_for_test();
    struct Proc *p = proc_alloc(), *q = proc_alloc(), *r = proc_alloc();
    CC(p && q && r, "three Procs");
    const s64 a = sys_burrow_reserve_for_proc(p, GIB, RW, 30), b = sys_burrow_reserve_for_proc(q, GIB, RW, 30);
    CC(a > 0 && b == a && sys_burrow_reserve_for_proc(r, GIB, RW, 30) == a, "a GiB in the same place of each");
    const u64 va = (u64)a + 100 * P;
    CC(touch(q, va, 600), "the twin's touches");
    const u32 need = q->as->page_count;
    CC(need > 600u && q->as->pgtable_pages == 4u, "over two leaf tables");

    p->as->page_budget = need - 1u;
    struct held h = held_by(p);
    CC(h.count == 0, "fixture: a space that holds nothing");
    CC(commit(p, va, 600) == NOMEM, "a page less than it needs is refused");
    CC(as_held(p, h), "and nothing has moved");
    p->as->page_budget = need;
    CC(commit(p, va, 600) == 0, "with exactly that it is made");
    CC(p->as->page_count == need && p->as->pgtable_pages == q->as->pgtable_pages, "for what the touches took");
    CC(capacity_pool_charged() == h.pool + need, "of the pool too");
    CC(writable(p, va, 600) && touch(p, va, 600), "and every write is admitted");
    CC(p->as->page_count == need, "for nothing more");
    bool zero = true;
    for (u32 i = 0; i < 600; i++) {
        u32 *w = words(p->as, va + i * P);
        for (u32 k = 0; k < P / 4u; k += 255u) zero = zero && w && w[k] == 0;
        if (w) w[0] = i + 1u;
    }
    CC(zero, "the pages are zero");
    p->as->page_budget = 10;
    h = held_by(p);
    CC(commit(p, va, 600) == 0 && as_held(p, h), "again it costs nothing, and is not refused past a budget cut since");
    bool same = true;
    for (u32 i = 0; i < 600; i++) same = same && word(p, va + i * P) == i + 1u;
    CC(same, "and what was written is there");

    const u32 room = capacity_pool_pages() - capacity_pool_charged();
    CC(room > need, "fixture: a pool with room");
    capacity_pool_park_for_test(parked = room - (need - 1u));
    h = held_by(r);
    CC(commit(r, va, 600) == NOMEM, "a page less in the pool is refused");
    CC(as_held(r, h), "and nothing has moved");
    capacity_pool_unpark_for_test(1);
    parked--;
    CC(commit(r, va, 600) == 0 && writable(r, va, 600), "with exactly that it is made");
    CC(capacity_pool_charged() == capacity_pool_pages(), "and the pool is full");
done:
    if (parked) capacity_pool_unpark_for_test(parked);
    end(p); end(q); end(r);
    TEST_ASSERT(error == NULL, error);
}

// Two Procs made alike: two mappings that meet, the first cut at its head so that the leaves
// of its map and the tables end at different pages, and a range over the place where they
// meet or over the end of a table. By `round` a few pages are touched before, or none, and
// all of it is shared by a fork, with a few touched after, or is not, or a third mapping lies
// in the middle, so that the range comes back to a map that it has been in.
static u32 draw(u32 *s, u32 below) {
    *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5;
    return *s % below;
}
struct alike { u64 at; u32 pages; struct AddrSpace *child; };
static bool make_alike(struct Proc *p, u32 round, struct alike *o) {
    const u64 x = EXEC_USER_BURROW_BASE + (1ull << 40), seam = x + 2 * GIB;
    u32 seed = (round + 1u) * 2654435761u;
    const u32 cut = draw(&seed, 1500);
    struct Burrow *one = burrow_create_anon_lazy(2 * GIB), *two = burrow_create_anon_lazy(4 * GIB);
    spin_lock(&p->as->lock);
    bool ok = one && two && burrow_map(p, one, x, 2 * GIB, VMA_PROT_RW) == 0 &&
              burrow_map(p, two, seam, 4 * GIB, VMA_PROT_RW) == 0;
    spin_unlock(&p->as->lock);
    burrow_unref(one);
    burrow_unref(two);
    ok = ok && (cut == 0 || sys_burrow_detach_for_proc(p, x, cut * P) == 0);
    const u64 around[4] = { seam, x + GIB, seam + GIB, x + GIB + 7 * 512 * P };
    o->pages = 2u + draw(&seed, 700);
    o->at    = around[round % 4u] - (1u + draw(&seed, o->pages - 1u)) * P;
    if (ok && round / 8u == 2u) {
        const u64 in = o->at + (1u + o->pages / 3u) * P;
        struct Burrow *three = burrow_create_anon_lazy(P);
        ok = three && sys_burrow_detach_for_proc(p, in, P) == 0;
        spin_lock(&p->as->lock);
        ok = ok && burrow_map(p, three, in, P, VMA_PROT_RW) == 0;
        spin_unlock(&p->as->lock);
        burrow_unref(three);
    }
    for (u32 i = round / 4u % 2u * draw(&seed, 40); ok && i > 0; i--)
        ok = touch(p, o->at + (u64)draw(&seed, o->pages + 200u) * P, 1);
    o->child = ok && round / 8u == 1u ? addrspace_clone(p->as, false) : NULL;
    for (u32 i = draw(&seed, 20); ok && o->child && i > 0; i--)
        ok = touch(p, o->at + (u64)draw(&seed, o->pages) * P, 1);
    return ok;
}
void test_commit_costs_what_the_touches_do(void) {
    const char *error = NULL;
    struct Proc *p = NULL, *q = NULL;
    struct alike a = { 0 }, b = { 0 };
    for (u32 round = 0; round < 24u && !error; round++) {
        p = proc_alloc(), q = proc_alloc();
        a.child = b.child = NULL;
        CC(p && q && make_alike(p, round, &a) && make_alike(q, round, &b), "two Procs alike");
        CC(a.at == b.at && a.pages == b.pages && p->as->page_count == q->as->page_count &&
           (a.child != NULL) == (round / 8u == 1u), "fixture: they are");
        u32 pool = capacity_pool_charged();
        CC(touch(q, b.at, b.pages), "one touches the range");
        const u32 took = capacity_pool_charged() - pool;
        p->as->page_budget = q->as->page_count;
        pool = capacity_pool_charged();
        CC(commit(p, a.at, a.pages) == 0, "for the other it is enough to the page");
        CC(p->as->page_count == q->as->page_count && p->as->pgtable_pages == q->as->pgtable_pages, "in its count");
        CC(capacity_pool_charged() - pool == took, "and in the pool's");
        CC(writable(p, a.at, a.pages), "and it can write to all of it");
done:
        if (a.child) addrspace_unref(a.child);
        if (b.child) addrspace_unref(b.child);
        end(p); end(q);
    }
    TEST_ASSERT(error == NULL, error);
}

// Of a range each part must be plain lazy memory that may be written.
void test_commit_refuses_what_is_not_plain(void) {
    const char *error = NULL;
    struct Proc *p = proc_alloc();
    CC(p != NULL, "proc_alloc");
    const u64 x = EXEC_USER_BURROW_BASE + (1ull << 40);
    struct Burrow *b[6] = {
        burrow_create_anon_lazy(P), burrow_create_anon_lazy(P), burrow_create_anon(P, false), burrow_create_code(P),
        burrow_create_anon_shared(P, p->as, false), burrow_create_anon(P, false),
    };
    static const char *const of[7] = { NULL, "a page that may only be read", "an eager one", "a code region's",
                                       "a shared anonymous one", "one shared in", "a hole" };
    bool made = true;
    spin_lock(&p->as->lock);
    for (u32 i = 0; i < 6u; i++) {                      // each at an odd page, a plain one behind it
        const u64 va = x + (2u * i + 1u) * P;
        struct Burrow *plain = burrow_create_anon_lazy(P);
        made = made && b[i] && plain && burrow_map(p, plain, va + P, P, VMA_PROT_RW) == 0 &&
               (i == 5u ? burrow_share_into(p, b[i], va, VMA_PROT_RW)
                        : burrow_map(p, b[i], va, P, i == 1u ? VMA_PROT_READ : VMA_PROT_RW)) == 0;
        burrow_unref(plain);
    }
    spin_unlock(&p->as->lock);
    for (u32 i = 0; i < 6u; i++) burrow_unref(b[i]);
    CC(made, "fixture: seven kinds of neighbour");
    const struct held h = held_by(p);
    for (u32 i = 1; i < 7u; i++) {
        const u64 va = x + (2u * i + 1u) * P;
        CC(commit(p, va, 1) == INVAL && commit(p, va - P, 2) == INVAL, of[i]);
        CC(i == 6u || commit(p, va, 2) == INVAL, "and with a plain one behind it");
    }
    CC(commit(p, x, 2) == INVAL, "nor a hole in front");
    CC(commit(p, x + P + 1, 1) == INVAL && commit(p, x + P, 0) == INVAL, "an odd address, and nothing");
    CC(sys_burrow_commit_for_proc(p, x + P, ~0ull) == INVAL && commit(p, USER_VA_TOP - P, 2) == INVAL &&
       commit(p, 0 - P, 2) == INVAL, "past the end");
    CC(as_held(p, h), "and nothing has moved");
    CC(sys_burrow_commit_for_proc(p, x + P, P + 1) == 0 && writable(p, x + P, 2), "control: two mappings of plain memory");
    struct Burrow *low = burrow_create_anon_lazy(2 * P);
    spin_lock(&p->as->lock);
    made = low && burrow_map(p, low, 0x10000000ull, 2 * P, VMA_PROT_RW) == 0;
    spin_unlock(&p->as->lock);
    burrow_unref(low);
    CC(made && commit(p, 0x10000000ull, 2) == 0 && writable(p, 0x10000000ull, 2), "a stack too, which no reserve made");
done:
    end(p);
    TEST_ASSERT(error == NULL, error);
}

// A write to a page that a fork shares copies it, and the copy is a page of the pool that
// the space has counted already.
void test_commit_copies_what_a_fork_shares(void) {
    const char *error = NULL;
    struct AddrSpace *child = NULL;
    u32 parked = 0;
    (void)image_cache_evict_idle_for_test();
    struct Proc *p = proc_alloc();
    CC(p != NULL, "proc_alloc");
    const s64 r = sys_burrow_reserve_for_proc(p, 512 * P, RW, 21);
    const u64 va = (u64)r;
    CC(r > 0 && touch(p, va, 300), "fixture: 300 pages of 512");
    for (u32 i = 0; i < 300; i++) words(p->as, va + i * P)[7] = i + 1u;
    CC((child = addrspace_clone(p->as, false)) != NULL, "a fork");
    const u32 room = capacity_pool_pages() - capacity_pool_charged(), count = p->as->page_count;
    CC(room > 400u, "fixture: a pool with room");
    capacity_pool_park_for_test(parked = room - 399u);
    const struct held h = held_by(p);
    CC(commit(p, va, 400) == NOMEM && as_held(p, h), "300 copies and 100 pages do not go into 399");
    capacity_pool_unpark_for_test(1);
    parked--;
    CC(commit(p, va, 400) == 0 && writable(p, va, 400), "but into 400");
    CC(capacity_pool_charged() == capacity_pool_pages(), "all of them");
    CC(p->as->page_count == count + 100u, "and the space counts the 100");
    bool own = true, same = true;
    for (u32 i = 0; i < 300; i++) {
        const u32 *mine = words(p->as, va + i * P), *its = words(child, va + i * P);
        own  = own && mine && its && mine != its;
        same = same && own && mine[7] == i + 1u && its[7] == i + 1u;
    }
    CC(own && same, "each has a page of its own, with what was in it");
    addrspace_unref(child);
    CC((child = addrspace_clone(p->as, false)) != NULL, "another fork");
    addrspace_unref(child);
    child = NULL;
    const struct held alone = held_by(p);
    CC(!writable(p, va, 1) && commit(p, va, 400) == 0 && writable(p, va, 400), "one that has gone");
    CC(as_held(p, alone), "leaves the pages to the space, and none is copied");
done:
    if (parked) capacity_pool_unpark_for_test(parked);
    if (child) addrspace_unref(child);
    end(p);
    TEST_ASSERT(error == NULL, error);
}

// What a sibling does while the lock is free between the first piece and the second: a
// range of 600 pages is looked at with two pauses, then put in with two.
enum { TOUCHES, GIVES_BACK, GIVES_BACK_WITH_LESS, UNMAPS, PROTECTS, FORKS, DIES };
static struct {
    struct Proc *p;
    struct AddrSpace *child;
    u64 va;
    u32 pauses, at;
    int what;
    bool ok;
} g_beside;
static void beside(struct AddrSpace *as, u64 at) {
    (void)as; (void)at;
    if (++g_beside.pauses != g_beside.at) return;
    struct Proc *p = g_beside.p;
    const u64 va = g_beside.va + 300 * P;
    g_beside.ok = writable(p, g_beside.va, 256) && !writable(p, g_beside.va + 256 * P, 1);
    u32 *w = words(p->as, g_beside.va + 5 * P);
    if (w) w[0] = 0xBE51DEu;                                    // a sibling's write to what is in
    switch (g_beside.what) {
    case TOUCHES:              g_beside.ok &= touch(p, va, 10); break;
    case GIVES_BACK_WITH_LESS: p->as->page_budget -= 5; /* fallthrough */
    case GIVES_BACK:           g_beside.ok &= sys_burrow_decommit_for_proc(p, va, 10 * P) == 0; break;
    case UNMAPS:               g_beside.ok &= sys_burrow_detach_for_proc(p, va, 10 * P) == 0; break;
    case PROTECTS:             g_beside.ok &= sys_burrow_protect_for_proc(p, va, 10 * P, BURROW_PROT_READ, 0) == 0; break;
    case FORKS:                g_beside.ok &= (g_beside.child = addrspace_clone(p->as, false)) != NULL; break;
    default:                   __atomic_store_n(&p->group_exit_msg, "killed", __ATOMIC_RELEASE); break;
    }
}
static s64 commit_beside(struct Proc *p, u64 va, int what) {
    g_beside.p = p, g_beside.va = va, g_beside.what = what;
    g_beside.pauses = 0, g_beside.at = 3, g_beside.ok = false;
    burrow_piece_pause_hook_for_test(beside);
    const s64 rc = commit(p, va, 600);
    burrow_piece_pause_hook_for_test(NULL);
    return rc;
}
// Is all that the space and the pool count in the range's Burrows, their maps and the tables?
static bool nothing_over(struct Proc *p, u64 va, u32 pool0) {
    u32 held = p->as->pgtable_pages;
    const struct Burrow *last = NULL;
    for (struct Vma *v = vma_lookup(p, va); v; v = v->next) {
        if (v->burrow != last) held += burrow_lazy_footprint(v->burrow);
        last = v->burrow;
    }
    return p->as->page_count == held && capacity_pool_charged() == pool0 + held;
}
void test_commit_beside_a_sibling(void) {
    static const char *const by[6] = {
        "a sibling that touches some", "one that gives some back", "one that gives back what there is no room for again",
        "one that unmaps some", "one that protects some", "one that forks",
    };
    const char *error = NULL;
    struct Proc *p = NULL;
    for (int what = TOUCHES; what <= FORKS && !error; what++) {
        const u32 pool0 = capacity_pool_charged();
        CC((p = proc_alloc()) != NULL, "proc_alloc");
        const s64 r = sys_burrow_reserve_for_proc(p, 1024 * P, RW, 21);
        const u64 va = (u64)r;
        const bool before = what == GIVES_BACK || what == GIVES_BACK_WITH_LESS || what == FORKS;
        CC(r > 0 && (!before || touch(p, va + 300 * P, 10)), "fixture: ten pages that are there already");
        const u32 need = 600u + 3u + 4u;                        // a root, two leaves; an L1, an L2, two L3
        if (what != TOUCHES) p->as->page_budget = need;         // its touch is paid for beside the stock
        const s64 rc = commit_beside(p, va, what);
        CC(g_beside.ok, "fixture: it comes between the first piece and the second");
        CC(rc == (what == GIVES_BACK_WITH_LESS ? NOMEM : 0), by[what]);
        CC(word(p, va + 5 * P) == 0xBE51DEu, "a page that was written to stays");
        if (what == FORKS) {
            const u32 *mine = words(p->as, va + 300 * P), *its = words(g_beside.child, va + 300 * P);
            CC(!writable(p, va, 1) && writable(p, va + 256 * P, 344), "what goes in after the fork may be written to");
            CC(mine && its && mine != its, "and is a copy where the child has the page too");
            addrspace_unref(g_beside.child);
            g_beside.child = NULL;
        }
        CC(nothing_over(p, va, pool0), "and nothing that is counted is in nobody's hands");
        if (what == GIVES_BACK_WITH_LESS) {
            CC(writable(p, va, 512) && !writable(p, va + 512 * P, 1),
               "what is in stays when the rest is refused, which is where the stock ends");
        } else if (what == FORKS) {
            CC(p->as->page_count == need, "for which the space pays no more");
        } else if (what == TOUCHES || what == GIVES_BACK) {
            CC(writable(p, va, 600) && p->as->page_count == need, "all of the range is there, and paid for once");
        } else {
            CC(writable(p, va, 300) && writable(p, va + 310 * P, 290) && p->as->page_count == need - 10u,
               "the rest is there, and those are not");
        }
done:
        if (g_beside.child) addrspace_unref(g_beside.child);
        g_beside.child = NULL;
        end(p);
        p = NULL;
    }
    TEST_ASSERT(error == NULL, error);
}

// A thread that is to die is told so where it gives the CPU away: between two pieces, and
// while the pages are fetched. Nothing that it had in hand is left.
static const char *volatile g_dying;
static void dying_child(void *arg) {
    (void)arg;
    struct Proc *p = current_thread()->proc;
    const char *error = NULL;
    const s64 r = sys_burrow_reserve_for_proc(p, 1024 * P, RW, 21);
    const u64 va = (u64)r;
    CC(r > 0, "fixture: a reserve");
    const u32 had = p->as->page_count;
    __atomic_store_n(&p->group_exit_msg, "killed", __ATOMIC_RELEASE);
    const s64 fetching = commit(p, va, 256);                    // and their nodes and tables: 256 and more
    const u32 fetched = p->as->page_count;
    const s64 few = commit(p, va + 900 * P, 64);
    __atomic_store_n(&p->group_exit_msg, NULL, __ATOMIC_RELEASE);
    CC(fetching == -(s64)T_E_IO && fetched == had, "it stops while it fetches");
    CC(few == 0, "control: 64 are made in one go");
    CC(sys_burrow_decommit_for_proc(p, va, 1024 * P) == 0 && p->as->page_count == had, "and given back");
    const s64 between = commit_beside(p, va, DIES);
    __atomic_store_n(&p->group_exit_msg, NULL, __ATOMIC_RELEASE);
    CC(g_beside.ok && between == -(s64)T_E_IO, "it stops between two pieces");
    CC(p->as->page_count > had + 256u && p->as->page_count < had + 256u + 8u, "and holds the first");
    CC(commit(p, va, 600) == 0 && writable(p, va, 600), "control: when it is not to die it gets them all");
done:
    g_dying = error;
    exits("ok");
}
void test_commit_stops_for_a_thread_that_is_to_die(void) {
    g_dying = "the child has not run";
    const u32 pool = capacity_pool_charged();
    int st = -1, pid = rfork(RFPROC, dying_child, NULL);
    const int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    TEST_ASSERT(pid > 0 && got == pid && st == 0, "fixture: a child");
    TEST_ASSERT(g_dying == NULL, g_dying);
    TEST_EXPECT_EQ(capacity_pool_charged(), pool, "nothing is left of it");
}

// A pool that finds its pages a few at a time, and in the end none: between two steps the CPU is
// offered, and a thread that is to die looks no further.
static struct { u32 steps; bool dies, started, ran; } g_steps;
static u32 gives_little(u32 want) {
    (void)want;
    if (++g_steps.steps == 1u) {
        if (g_steps.dies) __atomic_store_n(&current_thread()->proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
        else              g_steps.started = test_beside_start();
    }
    if (g_steps.steps == 3u) g_steps.ran = test_beside_ran();
    return g_steps.steps < 4u;
}
static const char *volatile g_looking;
static void looking_child(void *arg) {
    (void)arg;
    struct Proc *p = current_thread()->proc;
    const char *error = NULL;
    s64 rc[2];
    u32 steps[2];
    p->principal_id = 1000;                                     // the system's own is refused by no pool
    const s64 r = sys_burrow_reserve_for_proc(p, 512 * P, RW, 21);
    CC(r > 0 && !proc_resource_exempt(p), "fixture: a reserve, and a pool that can refuse it");
    const u32 parked = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(parked);
    capacity_reclaim_only_for_test(gives_little);
    for (u32 i = 0; i < 2; i++) {
        g_steps.steps = 0;
        g_steps.dies  = i != 0;
        rc[i]    = commit(p, (u64)r, 16);
        steps[i] = g_steps.steps;
    }
    capacity_reclaim_restore_for_test();
    capacity_pool_unpark_for_test(parked);
    __atomic_store_n(&p->group_exit_msg, NULL, __ATOMIC_RELEASE);
    CC(rc[0] == NOMEM && steps[0] == 4u, "it looks as long as something is given");
    CC(g_steps.started && g_steps.ran, "and lets another thread run between two steps");
    CC(rc[1] == -(s64)T_E_IO && steps[1] == 1u, "one that is to die looks no further");
    CC(commit(p, (u64)r, 16) == 0, "control: with room it is made");
done:
    g_looking = error;
    exits("ok");
}
void test_commit_looks_for_room_a_step_at_a_time(void) {
    g_looking = "the child has not run";
    g_steps.started = g_steps.ran = false;
    int st = -1, pid = rfork(RFPROC, looking_child, NULL);
    const int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    const bool ended = test_beside_end();
    TEST_ASSERT(pid > 0 && got == pid && st == 0, "fixture: a child");
    TEST_ASSERT(g_looking == NULL, g_looking);
    TEST_ASSERT(ended, "fixture: the thread beside it ends");
}

// By the call itself, in a Proc with an account of its own: its limit holds to the page, and
// the account hears of a refusal that is its own or the machine's, and of no other.
static struct { struct Proc *p; struct MemoryAccount *a; } g_heard;
static u64 generation(void) {
    struct account_query q;
    account_query_fill(g_heard.a, &q);
    return q.generation;
}
static bool most(u64 pages) {
    u64 lim[ACCOUNT_CLASSES];
    for (u32 c = 0; c < ACCOUNT_CLASSES; c++) lim[c] = ACCOUNT_LIMIT_NONE;
    lim[CLASS_ALLOC] = pages << PAGE_SHIFT;
    return account_set_limits(g_heard.a, lim) == 0;
}
static s64 call(u64 va, u64 length) {
    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[0] = va;
    ctx.regs[1] = length;
    ctx.regs[8] = 148;
    TEST_SYSCALL_DISPATCH(&ctx);
    return (s64)ctx.regs[0];
}
// The pool looks for room: until it has it, nobody has been charged.
static u32 g_looks, g_charged_then;
static struct held g_before;
static u32 looks_for_room(u32 want) {
    (void)want;
    g_looks++;
    g_charged_then += g_heard.p->as->page_count - g_before.count + (u32)account_used(g_heard.a, CLASS_ALLOC) - g_before.pool;
    return 0;
}
static long heard_legs(void *arg) {
    const char *error = NULL;
    struct Proc *p = g_heard.p;
    struct MemoryAccount *a = g_heard.a;
    const u32 pool = capacity_pool_pages(), budget = p->as->page_budget;
    const s64 r = sys_burrow_reserve_for_proc(p, 512 * P, RW, 21), big = sys_burrow_reserve_for_proc(p, (u64)pool * P, RW, 21);
    const u64 va = (u64)r;
    CC(r > 0 && big > 0 && touch(p, va, 1), "fixture: a page of 512");
    const u64 used = account_used(a, CLASS_ALLOC);
    CC(most(used + 299u), "a limit that leaves 299");
    const struct held h = held_by(p);
    u64 g = generation();
    p->as->page_peak = h.count;
    CC(call(va, 301 * P) == NOMEM && as_held(p, h), "300 more are refused, and nothing has moved");
    CC(account_used(a, CLASS_ALLOC) == used, "nor on the account");
    CC(p->as->page_peak == h.count, "and the space was not charged for a moment either");
    CC(generation() == g + 1u, "which hears of it");
    CC(most(used + 300u) && call(va, 301 * P) == 0 && writable(p, va, 301), "300 go into 300");
    CC(account_used(a, CLASS_ALLOC) == used + 300u, "and are the account's");
    CC(most(used), "a limit below what is there");
    g = generation();
    CC(call(va, 301 * P) == 0, "asks nothing of what is there");
    CC(call(va, 302 * P) == NOMEM && generation() == g + 1u, "control: but of the next page");
    CC(most(pool), "a limit that nothing here reaches");

    g = generation();
    p->as->page_budget = p->as->page_count;
    CC(call(va, 302 * P) == NOMEM && generation() == g, "the space's own budget is told to nobody");
    p->as->page_budget = pool * 2u;
    CC(call((u64)big, (u64)pool * P) == NOMEM && generation() == g, "nor what the machine never had");
    const u32 parked = pool - capacity_pool_charged();
    capacity_pool_park_for_test(parked);
    g_before = (struct held){ .count = p->as->page_count, .pool = (u32)account_used(a, CLASS_ALLOC) };
    g_looks = g_charged_then = 0;
    capacity_reclaim_only_for_test(looks_for_room);
    const s64 full = call(va, 302 * P);
    capacity_reclaim_restore_for_test();
    capacity_pool_unpark_for_test(parked);
    CC(full == NOMEM && generation() == g + 1u, "but a full pool is");
    CC(g_looks == 1u && g_charged_then == 0, "and while it looked for room nobody was charged");
    CC(call(va, 0) == INVAL && generation() == g + 1u, "and a bad range is not");
done:
    p->as->page_budget = budget;
    *(const char **)arg = error;
    return 0;
}
void test_commit_who_hears_of_a_refusal(void) {
    const char *error = "the legs have not run";
    (void)image_cache_evict_idle_for_test();
    struct Proc *p = g_heard.p = test_caught_proc(/*linux_pheno=*/false);
    const bool made = p && test_proc_own_account(p);
    if (made) account_ref(g_heard.a = p->account);
    struct test_caught_leg leg = test_caught_run(made ? p : NULL, heard_legs, NULL, NULL, &error, false);
    test_caught_proc_free(p, &leg);
    if (made) account_unref(g_heard.a);
    TEST_ASSERT(made && leg.joined, "fixture: a Proc with an account of its own, and a thread of it");
    TEST_ASSERT(error == NULL, error);
}

// The trusted base is refused by no limit, and still does not empty the machine to learn
// that it cannot have what it asks for.
void test_commit_exempt(void) {
    const char *error = NULL;
    u32 parked = 0;
    struct Proc *p = proc_alloc();
    CC(p != NULL, "proc_alloc");
    p->principal_id = PRINCIPAL_SYSTEM;
    const u64 all = phys_free_pages();
    const s64 r = sys_burrow_reserve_for_proc(p, 512 * P, RW, 21), big = sys_burrow_reserve_for_proc(p, all * P, RW, 21);
    CC(r > 0 && big > 0, "fixture: two reserves");
    p->as->page_budget = 1;
    capacity_pool_park_for_test(parked = capacity_pool_pages() - capacity_pool_charged());
    CC(commit(p, (u64)r, 300) == 0 && writable(p, (u64)r, 300), "past the budget and the pool it is served");
    const struct held h = held_by(p);
    CC(commit(p, (u64)big, all) == NOMEM && as_held(p, h), "but not with more than is free");
done:
    if (parked) capacity_pool_unpark_for_test(parked);
    end(p);
    TEST_ASSERT(error == NULL, error);
}

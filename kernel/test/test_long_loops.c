// A system call is not preempted (ARCH 8.12), so one whose length its program chooses
// gives the CPU away as it goes (sched_loop_pause), and ends with a thread that is to
// die. Each case below makes something of 64 pages in one go and of 600 with a pause,
// and undoes what it made. A thread pinned to the caller's CPU runs in between only if
// the call yielded; a call that held a spin lock at that point would stop the kernel.

#include "test.h"

#include "../../arch/arm64/fault.h"
#include "../../arch/arm64/mmu.h"
#include "../../mm/phys.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/elf.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vivarium.h>
#include <thylacine/vma.h>

struct ll_case {
    bool (*make)(struct Proc *self, size_t pages);   // true: made, and undone
    bool fires;         // it says itself when what is armed happens: at the call that counts
};

enum { LL_NOTHING, LL_BESIDE, LL_DIE };
static int           g_ll_armed;
static bool          g_ll_started;
static volatile bool g_ll[6];

static void ll_fire(void) {
    int what   = g_ll_armed;
    g_ll_armed = LL_NOTHING;
    if (what == LL_BESIDE) g_ll_started = test_beside_start();
    if (what == LL_DIE)
        __atomic_store_n(&current_thread()->proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
}

static bool ll_run(const struct ll_case *c, size_t pages, int what) {
    struct Proc *self = current_thread()->proc;
    g_ll_armed = what;
    if (!c->fires) ll_fire();
    bool made = c->make(self, pages);
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
    return made;
}

static void ll_child(void *arg) {
    const struct ll_case *c = (const struct ll_case *)arg;
    struct Proc *self = current_thread()->proc;
    const u32 paid = self->as->page_count;
    g_ll[0] = ll_run(c, 64, LL_BESIDE) && g_ll_started && !test_beside_ran();
    g_ll[1] = ll_run(c, 600, LL_NOTHING) && test_beside_ran();
    g_ll[2] = !ll_run(c, 600, LL_DIE);
    g_ll[3] = ll_run(c, 64, LL_DIE);
    g_ll[4] = ll_run(c, 600, LL_NOTHING);
    g_ll[5] = self->as->page_count == paid;
    exits("ok");
}

static const char *ll_judge(const struct ll_case *c) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    g_ll_started = false;
    u64 live = burrow_total_created() - burrow_total_destroyed();
    int pid = rfork(RFPROC, ll_child, (void *)c), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    if (!(pid > 0 && got == pid && st == 0 && beside)) return "fixture: a child, and a thread beside it";
    if (!g_ll[0]) return "control: 64 pages are made in one go";
    if (!g_ll[1]) return "600 let the thread beside it run";
    if (!g_ll[2]) return "a thread that is to die makes no 600";
    if (!g_ll[3] || !g_ll[4]) return "control: it makes 64, and 600 when it is not";
    if (!g_ll[5]) return "every page is given back to the budget";
    if (burrow_total_created() - burrow_total_destroyed() != live) return "nothing is left";
    return NULL;
}

// What it took to undo the case does not end with the thread that is to die.
static void ll_live_on(struct Proc *self) {
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
}

// By faults, one at a time: no loop of the kernel's that could give the CPU away.
static bool ll_touch(struct Proc *p, u64 va, size_t pages, u64 stride) {
    for (size_t i = 0; i < pages; i++) {
        struct fault_info fi;
        for (u32 k = 0; k < sizeof(fi); k++) ((u8 *)&fi)[k] = 0;
        fi.vaddr       = va + i * stride;
        fi.ec          = 0x24;
        fi.fsc         = 0x07;
        fi.fault_level = 3;
        fi.from_user   = fi.is_write = fi.is_translation = true;
        if (userland_demand_page(p, &fi) != FAULT_HANDLED) return false;
    }
    return true;
}

static void ll_give_back(struct AddrSpace *as, struct Burrow *b) {
    u32 paid = burrow_lazy_footprint(b);
    spin_lock(&as->lock);
    addrspace_uncharge_pages(as, paid);
    spin_unlock(&as->lock);
    burrow_unref(b);
}

static bool ll_attach(struct Proc *self, size_t pages) {
    s64 va = sys_burrow_attach_for_proc(self, pages * PAGE_SIZE);
    return va > 0 && sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0;
}

static bool ll_populate(struct Proc *self, size_t pages) {
    struct Burrow *b = burrow_create_anon_lazy(pages * PAGE_SIZE);
    if (!b) return false;
    if (burrow_lazy_populate(self->as, true, b, 0, pages) != 0) {
        burrow_unref(b);
        return false;
    }
    ll_give_back(self->as, b);
    return true;
}

// A program: a page of text at file offset one page, and data from the second on.
#define LL_TEXT  ((s64)PAGE_SIZE)
#define LL_DATA  (2 * (s64)PAGE_SIZE)
static u8 g_ll_head[PAGE_SIZE] __attribute__((aligned(8)));
static s64 g_ll_size;

static long ll_dev_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c;
    if (n <= 0 || off < 0 || off >= g_ll_size) return 0;
    if (off >= LL_DATA) ll_fire();
    if (n > g_ll_size - off) n = (long)(g_ll_size - off);
    for (long i = 0; i < n; i++)
        ((u8 *)buf)[i] = off + i < (s64)PAGE_SIZE ? g_ll_head[off + i] : (u8)0x5A;
    return n;
}
static struct Dev g_ll_dev = { .dc = '?', .name = "long file", .read = ll_dev_read,
                               .may_back_mapping = true };

static bool ll_copy(struct Proc *self, size_t pages) {
    struct Spoor *s = spoor_alloc(&g_ll_dev);
    if (!s) return false;
    g_ll_size = LL_DATA + (s64)(pages * PAGE_SIZE);
    struct Burrow *b = mmap_eager_copy_for_test(self->as, true, s, (u64)LL_DATA, pages * PAGE_SIZE);
    if (b) ll_give_back(self->as, b);
    spoor_clunk(s);
    return b != NULL;
}

static bool ll_exec(struct Proc *self, size_t pages) {
    (void)self;
    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)g_ll_head;
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(g_ll_head + sizeof(*eh));
    for (u32 i = 0; i < PAGE_SIZE; i++) g_ll_head[i] = 0;
    eh->e_ident[EI_MAG0]    = ELFMAG0;
    eh->e_ident[EI_MAG1]    = ELFMAG1;
    eh->e_ident[EI_MAG2]    = ELFMAG2;
    eh->e_ident[EI_MAG3]    = ELFMAG3;
    eh->e_ident[EI_CLASS]   = ELFCLASS64;
    eh->e_ident[EI_DATA]    = ELFDATA2LSB;
    eh->e_ident[EI_VERSION] = EV_CURRENT;
    eh->e_type      = ET_EXEC;
    eh->e_machine   = EM_AARCH64;
    eh->e_version   = EV_CURRENT;
    eh->e_entry     = 0x10000;
    eh->e_phoff     = sizeof(*eh);
    eh->e_ehsize    = sizeof(*eh);
    eh->e_phentsize = sizeof(*ph);
    eh->e_phnum     = 2;
    const u64 size[2] = { PAGE_SIZE, pages * PAGE_SIZE };
    for (u32 i = 0; i < 2; i++) {
        ph[i].p_type   = PT_LOAD;
        ph[i].p_flags  = i == 0 ? PF_R | PF_X : PF_R | PF_W;
        ph[i].p_offset = i == 0 ? (u64)LL_TEXT : (u64)LL_DATA;
        ph[i].p_vaddr  = ph[i].p_paddr = i == 0 ? 0x10000 : 0x20000;
        ph[i].p_filesz = ph[i].p_memsz = size[i];
        ph[i].p_align  = PAGE_SIZE;
    }
    g_ll_size = LL_DATA + (s64)size[1];

    struct Proc *p = proc_alloc();
    struct Spoor *exe = spoor_alloc(&g_ll_dev);
    u64 entry = 0, sp = 0;
    int rc = p && exe ? exec_setup_from_spoor(p, exe, (size_t)g_ll_size, NULL, 0, NULL, 0, 0,
                                              &entry, &sp) : -1;
    if (p) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
    }
    (void)image_cache_evict_idle_for_test();
    if (exe) spoor_clunk(exe);
    return rc == 0;
}

// No page of the region has been touched: the call's steps are pages all the same.
static bool ll_cache_sync(struct Proc *self, size_t pages) {
    u64 w = 0, x = 0;
    self->caps |= CAP_JIT;
    if (sys_jit_create_region(self, pages * PAGE_SIZE, &w, &x) != 0) return false;
    s64 rc = sys_icache_sync_for_proc(self, w, pages * PAGE_SIZE);
    ll_live_on(self);
    return sys_jit_destroy_for_proc(self, w) == 0 && rc == 0;
}

// A thread that is to die leaves the region whole, to be named again.
static bool ll_jit_destroy(struct Proc *self, size_t pages) {
    u64 w = 0, x = 0;
    self->caps |= CAP_JIT;
    if (sys_jit_create_region(self, pages * PAGE_SIZE, &w, &x) != 0) return false;
    if (!ll_touch(self, w, pages, PAGE_SIZE)) return false;
    ll_fire();
    bool gone = sys_jit_destroy_for_proc(self, w) == 0;
    ll_live_on(self);
    if (!gone) (void)sys_jit_destroy_for_proc(self, w);
    return gone;
}

static bool ll_decommit(struct Proc *self, size_t pages) {
    s64 va = sys_burrow_attach_lazy_for_proc(self, pages * PAGE_SIZE);
    if (va <= 0 || !ll_touch(self, (u64)va, pages, PAGE_SIZE)) return false;
    ll_fire();
    s64 rc = sys_burrow_decommit_for_proc(self, (u64)va, pages * PAGE_SIZE);
    ll_live_on(self);
    return sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0 && rc == 0;
}

static bool ll_detach(struct Proc *self, size_t pages) {
    s64 va = sys_burrow_attach_lazy_for_proc(self, pages * PAGE_SIZE);
    if (va <= 0 || !ll_touch(self, (u64)va, pages, PAGE_SIZE)) return false;
    ll_fire();
    bool gone = sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0;
    ll_live_on(self);
    if (!gone) (void)sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE);
    return gone;
}

static bool ll_protect(struct Proc *self, size_t pages) {
    s64 va = sys_burrow_attach_lazy_for_proc(self, pages * PAGE_SIZE);
    if (va <= 0 || !ll_touch(self, (u64)va, pages, PAGE_SIZE)) return false;
    ll_fire();
    bool made = sys_burrow_protect_for_proc(self, (u64)va, pages * PAGE_SIZE, BURROW_PROT_READ, 0) == 0;
    ll_live_on(self);
    struct Vma *v = vma_lookup(self, (u64)va);
    bool changed = v && v->prot == VMA_PROT_READ;
    return sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0 && made && changed;
}

static bool ll_map_over(struct Proc *self, size_t pages) {
    s64 va = sys_burrow_attach_lazy_for_proc(self, pages * PAGE_SIZE);
    if (va <= 0 || !ll_touch(self, (u64)va, pages, PAGE_SIZE)) return false;
    ll_fire();
    s64 at = sys_mmap_fixed_anon_for_proc(self, (u64)va, pages * PAGE_SIZE,
                                          VIV_PROT_READ | VIV_PROT_WRITE);
    ll_live_on(self);
    return sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0 && at == va;
}

void test_long_loops_attach(void) {
    static const struct ll_case c = { ll_attach, false };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

// The place is looked for when the memory is there: with none, all of it goes back.
void test_long_loops_attach_with_no_room(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    const u64 window = EXEC_USER_BURROW_TOP - EXEC_USER_BURROW_BASE;
    s64 all  = sys_burrow_attach_lazy_for_proc(p, window);
    u32 paid = p->as->page_count;
    s64 none = sys_burrow_attach_for_proc(p, 4 * PAGE_SIZE);
    bool back = p->as->page_count == paid;
    s64 gone = all > 0 ? sys_burrow_detach_for_proc(p, (u64)all, window) : -1;
    s64 some = sys_burrow_attach_for_proc(p, 4 * PAGE_SIZE);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(all > 0 && gone == 0, "fixture: one mapping takes the whole window");
    TEST_EXPECT_EQ(none, (s64)-1, "an attach beside it is refused");
    TEST_ASSERT(back, "and the budget has its pages back");
    TEST_ASSERT(some > 0, "control: with room it is made");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

void test_long_loops_populate(void) {
    static const struct ll_case c = { ll_populate, false };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

void test_long_loops_copy_of_a_file(void) {
    static const struct ll_case c = { ll_copy, true };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

void test_long_loops_exec(void) {
    static const struct ll_case c = { ll_exec, true };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

void test_long_loops_cache_sync(void) {
    static const struct ll_case c = { ll_cache_sync, false };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

void test_long_loops_jit_destroy(void) {
    static const struct ll_case c = { ll_jit_destroy, true };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

// 256 pages are one hold, so the switch can only come from their free: after the unlock.
static void ll_jit_free_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    u64 w = 0, x = 0;
    self->caps |= CAP_JIT;
    g_ll[0] = sys_jit_create_region(self, SCHED_LOOP_STRIDE * PAGE_SIZE, &w, &x) == 0 &&
              ll_touch(self, w, SCHED_LOOP_STRIDE, PAGE_SIZE) && test_beside_start();
    g_ll[1] = sys_jit_destroy_for_proc(self, w) == 0;
    g_ll[2] = test_beside_ran();
    exits("ok");
}
void test_long_loops_jit_free(void) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    int pid = rfork(RFPROC, ll_jit_free_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    TEST_ASSERT(got == pid && st == 0 && beside && g_ll[0], "fixture: a code region of 256 pages, and a thread beside");
    TEST_ASSERT(g_ll[1], "the region goes");
    TEST_ASSERT(g_ll[2], "its pages are freed with no lock held");
}

static struct Proc *g_ll_jit;
static u64          g_ll_writer;
static s64          g_ll_beside_rc;
static void ll_destroy_beside(struct AddrSpace *as, u64 at) {
    (void)as; (void)at;
    struct Proc *p = g_ll_jit;
    g_ll_jit = NULL;                 // its own pauses come here too
    if (p) g_ll_beside_rc = sys_jit_destroy_for_proc(p, g_ll_writer);
}
void test_long_loops_jit_destroyed_beside(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    u64 x = 0;
    p->caps |= CAP_JIT;
    bool ok = sys_jit_create_region(p, 600 * PAGE_SIZE, &g_ll_writer, &x) == 0 &&
              ll_touch(p, g_ll_writer, 600, PAGE_SIZE);
    const u32 paid = p->as->page_count;
    g_ll_jit       = p;
    g_ll_beside_rc = -1;
    burrow_piece_pause_hook_for_test(ll_destroy_beside);
    s64 rc = ok ? sys_jit_destroy_for_proc(p, g_ll_writer) : 0;
    burrow_piece_pause_hook_for_test(NULL);
    g_ll_jit = NULL;
    const u32 left = p->as->page_count;
    const bool none = !vma_lookup(p, g_ll_writer) && !vma_lookup(p, x);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && paid >= 600u, "fixture: a code region of 600 touched pages");
    TEST_EXPECT_EQ(g_ll_beside_rc, 0, "a sibling destroys it between two pieces");
    TEST_EXPECT_EQ(rc, -(s64)T_E_INVAL, "the call finds no region any more");
    TEST_ASSERT(none && left == 0, "both aliases are gone, and paid back once");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

void test_long_loops_decommit(void) {
    static const struct ll_case c = { ll_decommit, true };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

void test_long_loops_detach(void) {
    static const struct ll_case c = { ll_detach, true };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

void test_long_loops_protect(void) {
    static const struct ll_case c = { ll_protect, true };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

void test_long_loops_map_over(void) {
    static const struct ll_case c = { ll_map_over, true };
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

static struct Burrow *ll_filled(struct Proc *self, size_t pages) {
    struct Burrow *b = burrow_create_anon_lazy(pages * PAGE_SIZE);
    if (b && burrow_lazy_populate(self->as, true, b, 0, pages) == 0) return b;
    if (b) burrow_unref(b);
    return NULL;
}

// A free cannot stop, and does not know who called it: it gives the CPU away where a
// syscall body may, and not under a lock.
static void ll_free_child(void *arg) {
    (void)arg;
    static spin_lock_t lock = SPIN_LOCK_INIT;
    struct Proc *self = current_thread()->proc;
    struct Burrow *few = ll_filled(self, 64), *held = ll_filled(self, 600), *many = ll_filled(self, 600);
    g_ll[0] = few && held && many && test_beside_start();
    if (g_ll[0]) {
        ll_give_back(self->as, few);
        g_ll[1] = !test_beside_ran();
        u32 paid = burrow_lazy_footprint(held);
        spin_lock(&lock);
        burrow_unref(held);
        g_ll[2] = !test_beside_ran();
        spin_unlock(&lock);
        spin_lock(&self->as->lock);
        addrspace_uncharge_pages(self->as, paid);
        spin_unlock(&self->as->lock);
        ll_give_back(self->as, many);
        g_ll[3] = test_beside_ran();
    }
    exits("ok");
}

void test_long_loops_last_drop(void) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    u64 live = burrow_total_created() - burrow_total_destroyed();
    int pid = rfork(RFPROC, ll_free_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    TEST_ASSERT(got == pid && st == 0 && beside && g_ll[0], "fixture: three regions, and a thread beside");
    TEST_ASSERT(g_ll[1], "control: 64 pages are freed in one go");
    TEST_ASSERT(g_ll[2], "600 under a lock too");
    TEST_ASSERT(g_ll[3], "600 let the thread beside it run");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// A space that holds no page: mappings that were never touched, or tables whose leaves
// name a page that is not the space's.
static struct Proc *ll_space(size_t mappings, size_t tables) {
    struct Proc *p = proc_alloc();
    struct page *pg = tables ? alloc_pages(0, KP_ZERO) : NULL;
    bool ok = p && (pg || !tables);
    if (ok && mappings) {
        s64 va = sys_burrow_attach_lazy_for_proc(p, mappings * PAGE_SIZE);
        ok = va > 0;
        for (size_t i = 0; ok && i < mappings; i += 2)
            ok = sys_burrow_protect_for_proc(p, (u64)va + i * PAGE_SIZE, PAGE_SIZE, BURROW_PROT_READ, 0) == 0;
    }
    for (size_t i = 0; ok && i < tables; i++)
        ok = mmu_install_user_pte(p->as, true, 0x40000000ull + i * (2ull << 20), page_to_pa(pg),
                                  VMA_PROT_READ, false) == 0;
    if (pg) free_pages(pg, 0);           // never read through: the space never runs
    if (ok) return p;
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    return NULL;
}
static void ll_space_free(struct Proc *p) {
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}
static void ll_space_child(void *arg) {
    const bool tables = arg != NULL;
    struct Proc *few = tables ? ll_space(0, 64) : ll_space(64, 0);
    struct Proc *many = tables ? ll_space(0, 600) : ll_space(600, 0);
    g_ll[0] = few && many && test_beside_start();
    if (few) ll_space_free(few);
    g_ll[1] = !test_beside_ran();
    if (many) ll_space_free(many);
    g_ll[2] = test_beside_ran();
    exits("ok");
}
static const char *ll_judge_space(bool tables) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    int pid = rfork(RFPROC, ll_space_child, tables ? (void *)g_ll : NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    if (!(got == pid && st == 0 && beside && g_ll[0])) return "fixture: two spaces, and a thread beside";
    if (!g_ll[1]) return "control: 64 go in one go";
    if (!g_ll[2]) return "600 let the thread beside it run";
    return NULL;
}
void test_long_loops_drain_of_mappings(void) {
    const char *err = ll_judge_space(false);
    TEST_ASSERT(err == NULL, err);
}
void test_long_loops_tables(void) {
    const char *err = ll_judge_space(true);
    TEST_ASSERT(err == NULL, err);
}

static u32          g_ll_pauses;
static struct Proc *g_ll_other;      // whose sibling maps something else at the first pause
static u64          g_ll_tail;       // from here on, 100 pages
static s64          g_ll_block;

static struct Proc *g_ll_joins;      // whose sibling maps the first piece's place again
static bool         g_ll_joined;
static bool         g_ll_clean;      // at each pause: gone below it, whole from it on

static void ll_count_pause(struct AddrSpace *as, u64 at) {
    struct Vma *v = vma_lookup_in(as, at);
    if (vma_lookup_in(as, at - PAGE_SIZE) || !v || !v->burrow ||
        (v->burrow->type == BURROW_TYPE_ANON_LAZY &&
         !burrow_lazy_slot_for_test(v->burrow, (size_t)((v->burrow_offset + at - v->vaddr_start) / PAGE_SIZE))))
        g_ll_clean = false;
    if (g_ll_pauses++ != 0) return;
    if (g_ll_joins) {
        const u64 length = SCHED_LOOP_STRIDE * PAGE_SIZE;
        s64 va = sys_burrow_attach_lazy_for_proc(g_ll_joins, length);
        g_ll_joined = va > 0 && (u64)va + length == at && vma_lookup_in(as, (u64)va) == vma_lookup_in(as, at);
        vma_refuse_alloc_for_test(true);
        return;
    }
    if (!g_ll_other || at > g_ll_tail) return;
    if (sys_burrow_detach_for_proc(g_ll_other, g_ll_tail, 100 * PAGE_SIZE) != 0) return;
    g_ll_block = sys_burrow_attach_for_proc(g_ll_other, 100 * PAGE_SIZE);
    if (g_ll_block > 0 && !ll_touch(g_ll_other, (u64)g_ll_block, 1, PAGE_SIZE)) g_ll_block = 0;
}

static s64 ll_counted(s64 (*call)(struct Proc *, u64, u64), struct Proc *p, u64 va, u64 length) {
    g_ll_pauses = 0;
    g_ll_clean  = true;
    burrow_piece_pause_hook_for_test(ll_count_pause);
    s64 rc = call(p, va, length);
    burrow_piece_pause_hook_for_test(NULL);
    return rc;
}
static s64 ll_counted_decommit(struct Proc *p, u64 va, u64 length) {
    return ll_counted(sys_burrow_decommit_for_proc, p, va, length);
}
static s64 ll_counted_detach(struct Proc *p, u64 va, u64 length) {
    return ll_counted(sys_burrow_detach_for_proc, p, va, length);
}

// A range is released in pieces of what it holds: neither the pages it only reserves
// nor the cuts in it make a piece longer.
void test_long_loops_decommit_pieces(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u64 wide = 2ull << 20;
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * wide);
    bool ok = va > 0 && ll_touch(p, (u64)va, 600, wide);
    s64 sparse = ok ? ll_counted_decommit(p, (u64)va, 600 * wide) : -1;
    u32 for_sparse = g_ll_pauses, left = p->as->page_count;
    s64 again = ok ? ll_counted_decommit(p, (u64)va, 600 * wide) : -1;
    u32 for_none = g_ll_pauses;
    bool cut = ok;
    for (u32 i = 0; cut && i < 600; i += 2)
        cut = sys_burrow_protect_for_proc(p, (u64)va + i * PAGE_SIZE, PAGE_SIZE, BURROW_PROT_READ, 0) == 0;
    s64 cuts = cut ? ll_counted_decommit(p, (u64)va, 600 * PAGE_SIZE) : -1;
    u32 for_cuts = g_ll_pauses;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && cut, "fixture: 600 pages 2 MiB apart, then 600 mappings of one page");
    TEST_ASSERT(sparse == 0 && again == 0 && cuts == 0, "each range is released");
    TEST_EXPECT_EQ(for_sparse, 2u, "600 pages far apart are three pieces");
    TEST_EXPECT_EQ(left, 0u, "and give everything back");
    TEST_EXPECT_EQ(for_none, 0u, "a range that holds nothing is one");
    TEST_EXPECT_EQ(for_cuts, 2u, "600 mappings that hold nothing are three");
}

// Between two pieces a sibling may map what it likes into the rest of the range.
void test_long_loops_decommit_of_what_changed(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 600, PAGE_SIZE);
    g_ll_other = p;
    g_ll_tail  = (u64)va + 500 * PAGE_SIZE;
    g_ll_block = 0;
    s64 rc = ok ? ll_counted_decommit(p, (u64)va, 600 * PAGE_SIZE) : -1;
    g_ll_other = NULL;
    u32 tables = p->as->pgtable_pages, paid = p->as->page_count - tables;
    struct Vma *v = vma_lookup(p, g_ll_tail);
    bool there = v && v->burrow && v->burrow->type == BURROW_TYPE_ANON;
    s64 next = ll_counted_decommit(p, (u64)va, 600 * PAGE_SIZE);
    s64 gone = sys_burrow_detach_for_proc(p, (u64)va, 600 * PAGE_SIZE);
    u32 after = p->as->page_count;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && g_ll_block == (s64)g_ll_tail, "fixture: an eager block took the range's tail at a pause");
    TEST_EXPECT_EQ(rc, 0, "the call that was admitted ends well");
    TEST_ASSERT(there && tables > 0, "and leaves the block alone, the page that was touched mapped");
    TEST_EXPECT_EQ(paid, (u32)burrow_backing_pages(100 * PAGE_SIZE), "its pages are all that is paid for");
    TEST_EXPECT_EQ(next, (s64)-1, "control: a call that finds it there is refused");
    TEST_ASSERT(gone == 0 && after == 0, "and nothing is left to pay for");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nor any memory");
}

static s64 ll_map_fixed(struct Proc *p, u64 va, u64 length) {
    return sys_mmap_fixed_anon_for_proc(p, va, length, VIV_PROT_READ | VIV_PROT_WRITE);
}

// Each piece of an unmap is one of its own part: at a pause the range is gone below it
// and holds what it held from it on. An eager block has no page to give before its last
// piece goes, but as many leaves.
void test_long_loops_detach_pieces(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 eager = sys_burrow_attach_for_proc(p, 600 * PAGE_SIZE);
    bool ok = eager > 0 && ll_touch(p, (u64)eager, 600, PAGE_SIZE);
    s64 gone = ok ? ll_counted_detach(p, (u64)eager, 600 * PAGE_SIZE) : -1;
    u32 for_eager = g_ll_pauses, left = p->as->page_count;
    bool eager_clean = g_ll_clean;
    s64 lazy = sys_burrow_attach_lazy_for_proc(p, 1200 * PAGE_SIZE);
    ok = ok && lazy > 0 && ll_touch(p, (u64)lazy, 1200, PAGE_SIZE);
    s64 one = ok ? ll_counted_detach(p, (u64)lazy, SCHED_LOOP_STRIDE * PAGE_SIZE) : -1;
    u32 for_one = g_ll_pauses;
    u64 mid = (u64)lazy + 400 * PAGE_SIZE;
    s64 cut = ok ? ll_counted_detach(p, mid, 600 * PAGE_SIZE) : -1;
    u32 for_cut = g_ll_pauses;
    bool cut_clean = g_ll_clean;
    struct Vma *below = vma_lookup(p, mid - PAGE_SIZE);
    u32 data = below && below->burrow ? burrow_lazy_resident_count(below->burrow) : 0;
    bool hole = !vma_lookup(p, mid) && vma_lookup(p, mid + 600 * PAGE_SIZE);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok, "fixture: 600 pages of a block and 1200 lazy ones, all touched");
    TEST_ASSERT(gone == 0 && left == 0, "the block goes, and its pages with it");
    TEST_EXPECT_EQ(for_eager, 2u, "its 600 leaves are three pieces");
    TEST_ASSERT(one == 0 && for_one == 0, "a range of one piece goes in one hold");
    TEST_ASSERT(cut == 0 && hole, "the middle of a mapping goes");
    TEST_EXPECT_EQ(for_cut, 2u, "in three pieces");
    TEST_ASSERT(eager_clean && cut_clean, "each a whole unmap of its own part");
    TEST_EXPECT_EQ(data, 1200u - SCHED_LOOP_STRIDE - 600u, "and what is beside it stays");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "until the space goes");
}

// With no struct for a mapping a call is refused before anything goes, unless the range
// as a whole needs none: then it goes in one hold.
void test_long_loops_no_struct(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 lazy = sys_burrow_attach_lazy_for_proc(p, 1200 * PAGE_SIZE);
    bool ok = lazy > 0 && ll_touch(p, (u64)lazy, 1200, PAGE_SIZE) &&
              sys_burrow_protect_for_proc(p, (u64)lazy + 700 * PAGE_SIZE, 500 * PAGE_SIZE,
                                          BURROW_PROT_READ, 0) == 0;
    const u64 mid = (u64)lazy + 50 * PAGE_SIZE, len = 600 * PAGE_SIZE;
    const u32 before = p->as->page_count;
    vma_refuse_alloc_for_test(true);
    s64 middle = ok ? ll_counted_detach(p, mid, len) : 0;
    s64 over_middle = ok ? ll_counted(ll_map_fixed, p, mid, len) : 0;
    s64 over_whole  = ok ? ll_counted(ll_map_fixed, p, (u64)lazy, 700 * PAGE_SIZE) : 0;
    const u32 after = p->as->page_count;
    s64 across = ok ? ll_counted_detach(p, (u64)lazy + 400 * PAGE_SIZE, len) : -1;
    const u32 holds = g_ll_pauses;
    vma_refuse_alloc_for_test(false);
    struct Vma *v = vma_lookup(p, (u64)lazy);
    u32 data = v && v->burrow ? burrow_lazy_resident_count(v->burrow) : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok, "fixture: 700 pages to write beside 500 to read");
    TEST_EXPECT_EQ(middle, (s64)-1, "a middle needs a struct for its tail");
    TEST_ASSERT(over_middle == -(s64)T_E_NOMEM && over_whole == -(s64)T_E_NOMEM, "a mapping over it one of its own");
    TEST_EXPECT_EQ(after, before, "and a refused call changes nothing");
    TEST_ASSERT(across == 0 && holds == 0, "the end of one and the start of the next need none");
    TEST_EXPECT_EQ(data, 600u, "and go all the same");
}

// What the range's far end refuses is refused before its first piece goes.
void test_long_loops_refused_at_the_end(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->caps |= CAP_JIT;
    s64 lazy = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = lazy > 0 && ll_touch(p, (u64)lazy, 600, PAGE_SIZE);
    u64 w = 0, x = 0;
    ok = ok && sys_jit_create_region(p, PAGE_SIZE, &w, &x) == 0;
    const u64 code = w < x ? w : x;
    const u32 before = p->as->page_count;
    s64 rc = ok ? ll_counted_detach(p, (u64)lazy, code + PAGE_SIZE - (u64)lazy) : 0;
    const u32 after = p->as->page_count, pauses = g_ll_pauses;
    s64 short_of = ok ? ll_counted_detach(p, (u64)lazy, code - (u64)lazy) : -1;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && code >= (u64)lazy + 600 * PAGE_SIZE, "fixture: a code region above 600 lazy pages");
    TEST_ASSERT(rc == -1 && pauses == 0, "a range that ends in a code region is refused");
    TEST_EXPECT_EQ(after, before, "with nothing changed");
    TEST_EXPECT_EQ(short_of, 0, "control: short of it, the range goes");
}

// A sibling's mapping can take the place of the first piece and join what is left. The
// next piece then ends inside a mapping: with no struct for a tail, the rest goes whole.
void test_long_loops_joined_from_below(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 lazy = sys_burrow_attach_lazy_for_proc(p, 700 * PAGE_SIZE);
    bool ok = lazy > 0 && ll_touch(p, (u64)lazy, 700, PAGE_SIZE);
    g_ll_joins  = p;
    g_ll_joined = false;
    s64 rc = ok ? ll_counted_detach(p, (u64)lazy, 700 * PAGE_SIZE) : -1;
    vma_refuse_alloc_for_test(false);
    g_ll_joins = NULL;
    const u32 pauses = g_ll_pauses, paid = p->as->page_count;
    struct Vma *v = vma_lookup(p, (u64)lazy);
    const u64 stays = v ? v->vaddr_end - v->vaddr_start : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && g_ll_joined, "fixture: the sibling's mapping lies below the rest and is one with it");
    TEST_EXPECT_EQ(rc, 0, "the call takes its range");
    TEST_EXPECT_EQ(pauses, 1u, "the rest in one hold");
    TEST_EXPECT_EQ(stays, (u64)SCHED_LOOP_STRIDE * PAGE_SIZE, "and leaves the sibling's mapping");
    TEST_EXPECT_EQ(paid, 0u, "which holds nothing yet");
}

static struct Proc *g_ll_writes;
static u64          g_ll_first;
static bool         g_ll_wrote;
static void ll_write_beside(struct AddrSpace *as, u64 at) {
    struct Vma *v = vma_lookup_in(as, g_ll_first);
    if (!v || v->prot != VMA_PROT_RW || vma_lookup_in(as, at) != v) g_ll_clean = false;
    if (g_ll_pauses++ == 0)
        g_ll_wrote = !mmu_user_pte_admits(as, g_ll_first, true, false) &&
                     ll_touch(g_ll_writes, g_ll_first, 1, PAGE_SIZE) &&
                     mmu_user_pte_admits(as, g_ll_first, true, false);
}

// The permission of a range changes in one step however long it is, and a leaf that a
// sibling's write put back before that step does not outlive it.
void test_long_loops_protect_in_one_step(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 600, PAGE_SIZE);
    const u32 pages = p->as->page_count - p->as->pgtable_pages;
    g_ll_writes = p;
    g_ll_first  = (u64)va;
    g_ll_wrote  = false;
    g_ll_pauses = 0;
    g_ll_clean  = true;
    burrow_piece_pause_hook_for_test(ll_write_beside);
    s64 rc = ok ? sys_burrow_protect_for_proc(p, (u64)va, 600 * PAGE_SIZE, BURROW_PROT_READ, 0) : -1;
    burrow_piece_pause_hook_for_test(NULL);
    const u32 after = p->as->page_count - p->as->pgtable_pages;
    bool writable = false;
    for (u32 i = 0; i < 600; i++) writable |= mmu_user_pte_admits(p->as, (u64)va + i * PAGE_SIZE, true, false);
    struct Vma *v = vma_lookup(p, (u64)va);
    const bool one = v && v->prot == VMA_PROT_READ && v->vaddr_end == (u64)va + 600 * PAGE_SIZE;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && g_ll_wrote, "fixture: a sibling writes to a page whose leaf went");
    TEST_ASSERT(rc == 0 && one, "all of the range is read-only");
    TEST_EXPECT_EQ(g_ll_pauses, 2u, "its leaves went in three pieces");
    TEST_ASSERT(g_ll_clean, "and it was writable whole at each pause");
    TEST_ASSERT(!writable, "no leaf lets a write through any more");
    TEST_EXPECT_EQ(after, pages, "and the pages are all there");
}

static hidx_t g_ll_fd;
static s64 ll_map_file_fixed(struct Proc *p, u64 va, u64 length) {
    return sys_mmap_fixed_file_for_proc(p, va, (u64)g_ll_fd, length,
                                        VIV_PROT_READ | VIV_PROT_WRITE, (u64)LL_DATA);
}

// A file's private copy over touched memory: what was there goes in pieces, and the
// copy is all that is there and paid for.
void test_long_loops_map_file_over(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    p->territory = territory_alloc();
    struct Spoor *f = spoor_alloc(&g_ll_dev);
    g_ll_size = LL_DATA + 600 * (s64)PAGE_SIZE;
    g_ll_fd = p->territory && f ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, f) : -1;
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = g_ll_fd >= 0 && va > 0 && ll_touch(p, (u64)va, 600, PAGE_SIZE);
    const u32 before = p->as->page_count - p->as->pgtable_pages;
    s64 at = ok ? ll_counted(ll_map_file_fixed, p, (u64)va, 600 * PAGE_SIZE) : -1;
    const u32 pauses = g_ll_pauses, after = p->as->page_count - p->as->pgtable_pages;
    struct Vma *v = vma_lookup(p, (u64)va);
    struct page *pg = v && v->burrow && v->burrow->type == BURROW_TYPE_ANON_LAZY
                    ? burrow_lazy_slot_for_test(v->burrow, 599) : NULL;
    const u8 last = pg ? ((const u8 *)pa_to_kva(page_to_pa(pg)))[PAGE_SIZE - 1] : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok, "fixture: a file, and 600 touched pages to map it over");
    TEST_EXPECT_EQ(at, va, "it is mapped there");
    TEST_EXPECT_EQ(pauses, 2u, "the pages there went in three pieces");
    TEST_EXPECT_EQ((u32)last, 0x5Au, "the file's bytes are there");
    TEST_EXPECT_EQ(after, before, "and are all that is paid for");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

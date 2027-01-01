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
#include <thylacine/dma_handle.h>
#include <thylacine/elf.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>
#include <thylacine/larder.h>
#include <thylacine/memaccount.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/retain.h>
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
static u8 *fx_ll_head(void) {
    static void *slot;
    return test_fixture(&slot, PAGE_SIZE);
}
static s64 g_ll_size;

static long ll_dev_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c;
    if (n <= 0 || off < 0 || off >= g_ll_size) return 0;
    if (off >= LL_DATA) ll_fire();
    if (n > g_ll_size - off) n = (long)(g_ll_size - off);
    for (long i = 0; i < n; i++)
        ((u8 *)buf)[i] = off + i < (s64)PAGE_SIZE ? fx_ll_head()[off + i] : (u8)0x5A;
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
    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)fx_ll_head();
    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(fx_ll_head() + sizeof(*eh));
    for (u32 i = 0; i < PAGE_SIZE; i++) fx_ll_head()[i] = 0;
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

static bool ll_fork_it(struct Proc *self, size_t pages) {
    s64 va = sys_burrow_attach_lazy_for_proc(self, pages * PAGE_SIZE);
    if (va <= 0 || !ll_touch(self, (u64)va, pages, PAGE_SIZE)) return false;
    ll_fire();
    struct AddrSpace *c = addrspace_clone(self->as, true);
    ll_live_on(self);
    if (c) addrspace_unref(c);
    return sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0 && c;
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
    // The case empties the cache of what any test left in it, and that is not its own to count.
    (void)image_cache_evict_idle_for_test();
    const char *err = ll_judge(&c);
    TEST_ASSERT(err == NULL, err);
}

// What the unmap of many shared-in mappings owes: a claim for each, all of them in one list.
static struct retain_hold *ll_owe(struct retain_unit **obj, u32 n) {
    struct retain_hold *owed = NULL;
    for (u32 i = 0; i < n; i++) {
        struct retain_hold *h = NULL;
        if (!retain_hold_new((struct retainee){ obj, 1 }, account_root(), &h)) break;
        retain_hold_drop(h, &owed);
    }
    return owed;
}
static void ll_claims_child(void *arg) {
    (void)arg;
    struct retain_unit *obj = NULL;
    struct retain_hold *few = ll_owe(&obj, 64), *many = ll_owe(&obj, 600);
    g_ll[0] = few && many && test_beside_start();
    retain_settle_owed(few);
    g_ll[1] = !test_beside_ran();
    retain_settle_owed(many);
    g_ll[2] = test_beside_ran();
    retain_object_gone(&obj);
    exits("ok");
}
void test_long_loops_claims(void) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    struct test_retained was = test_retained_now();
    int pid = rfork(RFPROC, ll_claims_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    TEST_ASSERT(got == pid && st == 0 && beside && g_ll[0], "fixture: two lists of claims, and a thread beside");
    TEST_ASSERT(g_ll[1], "control: 64 claims are settled in one go");
    TEST_ASSERT(g_ll[2], "600 let the thread beside run");
    TEST_ASSERT(test_retained_same(&was), "every claim is settled");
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

static bool ll_commit(struct Proc *self, size_t pages) {
    s64 va = sys_burrow_attach_lazy_for_proc(self, pages * PAGE_SIZE);
    bool made = va > 0 && sys_burrow_commit_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0;
    ll_live_on(self);
    return va > 0 && sys_burrow_detach_for_proc(self, (u64)va, pages * PAGE_SIZE) == 0 && made;
}
void test_long_loops_commit(void) {
    static const struct ll_case c = { ll_commit, false };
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

void test_long_loops_fork(void) {
    static const struct ll_case c = { ll_fork_it, true };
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

// A page fault sleeps in its read with a hold on the image, and a sibling may unmap what is
// left of it meanwhile. Then the fault's is the last drop, which frees every page of it.
static u64 g_ll_drop_va;             // the read of the page there unmaps it: the sibling
static s64 g_ll_drop_off;
static long ll_drop_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c;
    if (off == g_ll_drop_off) {
        struct AddrSpace *as = current_thread()->proc->as;
        struct vma_dead dead = { 0 };
        spin_lock(&as->lock);
        (void)vma_detach_range_in(as, true, NULL, g_ll_drop_va, PAGE_SIZE, 0, &dead);
        spin_unlock(&as->lock);
        vma_dead_finish(&dead);
    }
    for (long i = 0; i < n; i++) ((u8 *)buf)[i] = 0x5A;
    return n;
}
static struct Dev g_ll_drop_dev = { .dc = '?', .name = "a file", .read = ll_drop_read };

// As a fault from EL0 comes: interrupts masked, and no syscall's marker.
static bool ll_fault_from_el0(struct Proc *self, u64 va, enum fault_result want) {
    struct Thread *t = current_thread();
    const u8 marker = t->in_syscall;
    struct fault_info fi;
    for (u32 k = 0; k < sizeof(fi); k++) ((u8 *)&fi)[k] = 0;
    fi.vaddr       = va;
    fi.ec          = 0x24;
    fi.fsc         = 0x07;
    fi.fault_level = 3;
    fi.from_user   = fi.is_translation = true;
    const bool masked = irqs_masked();
    irq_mask_local();
    t->in_syscall = 0u;
    const enum fault_result got = userland_demand_page(self, &fi);
    const bool as_it_was = irqs_masked() && t->in_syscall == 0u;
    t->in_syscall = marker;
    if (!masked) irq_unmask_local();
    return got == want && as_it_was;
}

// An image of `pages` and one more, resident but for that one, which alone is still mapped.
static bool ll_image_dropped_by_a_fault(struct Proc *self, size_t pages) {
    const u64 va = 0x40000000ull, last = va + pages * PAGE_SIZE;
    struct Spoor *s = spoor_alloc(&g_ll_drop_dev);
    struct Burrow *b = s ? image_lookup_or_create(s, 0, (pages + 1) * PAGE_SIZE, false,
                                                  BURROW_FILE_LIMIT_UNKNOWN, self->as, true) : NULL;
    if (!b) { if (s) spoor_clunk(s); return false; }
    g_ll_drop_off = -1;
    spin_lock(&self->as->lock);
    bool ok = burrow_map(self, b, va, (pages + 1) * PAGE_SIZE, VMA_PROT_READ) == 0;
    spin_unlock(&self->as->lock);
    for (size_t i = 0; ok && i < pages; i++)
        ok = ll_fault_from_el0(self, va + i * PAGE_SIZE, FAULT_HANDLED);
    ok = ok && burrow_image_resident_count(b) == pages;
    struct vma_dead dead = { 0 };
    spin_lock(&self->as->lock);
    ok = ok && vma_detach_range_in(self->as, true, NULL, va, pages * PAGE_SIZE, 0, &dead) == 0;
    spin_unlock(&self->as->lock);
    vma_dead_finish(&dead);
    burrow_unref(b);
    g_ll_drop_va  = last;
    g_ll_drop_off = (s64)(pages * PAGE_SIZE);
    return ok && !test_beside_ran() && ll_fault_from_el0(self, last, FAULT_UNHANDLED_USER);
}

static void ll_fault_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 paid = self->as->page_count - self->as->pgtable_pages;
    g_ll[0] = test_beside_start();
    g_ll[1] = ll_image_dropped_by_a_fault(self, 64) && !test_beside_ran();
    g_ll[2] = ll_image_dropped_by_a_fault(self, 640) && test_beside_ran();
    g_ll[3] = self->as->page_count - self->as->pgtable_pages == paid;
    exits("ok");
}

void test_long_loops_drop_by_a_fault(void) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    u64 live = burrow_total_created() - burrow_total_destroyed();
    int pid = rfork(RFPROC, ll_fault_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    TEST_ASSERT(got == pid && st == 0 && beside && g_ll[0], "fixture: a child, and a thread beside it");
    TEST_ASSERT(g_ll[1], "control: a fault frees an image of 64 pages in one go");
    TEST_ASSERT(g_ll[2], "one of 640 lets the thread beside it run, and all is as it was");
    TEST_ASSERT(g_ll[3], "every page is given back to the budget");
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

// The end of a thing that a system call may drop, small and then large, with a thread
// beside it: the large one lets it run.
struct ll_end {
    void *(*make)(u32 n);
    void  (*end)(void *thing);
    u32    few, many;
};
static void ll_end_child(void *arg) {
    const struct ll_end *e = (const struct ll_end *)arg;
    void *few = e->make(e->few), *many = e->make(e->many);
    g_ll[0] = few && many && test_beside_start();
    if (few) e->end(few);
    g_ll[1] = !test_beside_ran();
    if (many) e->end(many);
    g_ll[2] = test_beside_ran();
    exits("ok");
}
static const char *ll_judge_end(const struct ll_end *e) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    int pid = rfork(RFPROC, ll_end_child, (void *)e), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    if (!(got == pid && st == 0 && beside && g_ll[0])) return "fixture: a small one, a large one, and a thread beside";
    if (!g_ll[1]) return "control: the small one goes in one go";
    if (!g_ll[2]) return "the large one lets the thread beside it run";
    return NULL;
}
static void  ll_space_end(void *p)    { ll_space_free((struct Proc *)p); }
static void *ll_of_mappings(u32 n)    { return ll_space(n, 0); }
static void *ll_of_tables(u32 n)      { return ll_space(0, n); }

// The end of a space of small Burrows is as long as its pages.
static void *ll_small(u32 burrows) {
    struct Proc *p = proc_alloc();
    bool ok = p != NULL;
    for (u32 i = 0; ok && i < burrows; i++) {
        s64 va = sys_burrow_attach_lazy_for_proc(p, 200 * PAGE_SIZE);
        ok = va > 0 && ll_touch(p, (u64)va, 200, PAGE_SIZE) &&
             sys_burrow_reserve_for_proc(p, PAGE_SIZE, BURROW_PROT_READ, 0) > 0;     // no merge
    }
    if (p && !ok) ll_space_free(p);
    return ok ? p : NULL;
}

// A payer's end takes its name off each record, under a lock that every mint takes. The
// Burrows outlive it, for somebody holds each.
#define LL_OWED 664u
static struct Burrow **ll_owed(void) {
    static void *slot;
    return test_fixture(&slot, LL_OWED * sizeof(struct Burrow *));
}
static u32            g_ll_nowed;
static void *ll_payer(u32 records) {
    struct Proc *p = proc_alloc();
    for (; p && records > 0; records--) {
        struct Burrow *b = burrow_create_anon_shared(PAGE_SIZE, p->as, true);
        if (!b) { ll_space_free(p); return NULL; }
        ll_owed()[g_ll_nowed++] = b;
    }
    return p;
}

// A namespace's mounts, each on a point of its own.
static struct Dev g_ll_quiet_dev = { .dc = '?', .name = "nothing to close" };
static struct Spoor *ll_dir(u32 at) {
    struct Spoor *c = spoor_alloc(&g_ll_quiet_dev);
    if (c) { c->qid.path = 0xD7000000u + at; c->qid.type = QTDIR; }
    return c;
}
static void *ll_namespace(u32 mounts) {
    struct Territory *t = territory_alloc();
    bool ok = t != NULL;
    for (u32 i = 0; ok && i < mounts; i++) {
        struct Spoor *src = ll_dir(2 * i), *point = ll_dir(2 * i + 1);
        ok = src && point && mount(t, src, point, 0) == 0;
        if (src)   spoor_unref(src);
        if (point) spoor_unref(point);
    }
    if (t && !ok) territory_unref(t);
    return ok ? t : NULL;
}
static void ll_namespace_end(void *t) { territory_unref((struct Territory *)t); }

void test_long_loops_small_burrows(void) {
    const char *err = ll_judge_end(&(struct ll_end){ ll_small, ll_space_end, 1, 10 });
    TEST_ASSERT(err == NULL, err);
}
void test_long_loops_drain_of_mappings(void) {
    const char *err = ll_judge_end(&(struct ll_end){ ll_of_mappings, ll_space_end, 64, 600 });
    TEST_ASSERT(err == NULL, err);
}
void test_long_loops_tables(void) {
    const char *err = ll_judge_end(&(struct ll_end){ ll_of_tables, ll_space_end, 64, 600 });
    TEST_ASSERT(err == NULL, err);
}
void test_long_loops_namespace_end(void) {
    const char *err = ll_judge_end(&(struct ll_end){ ll_namespace, ll_namespace_end, 64, 600 });
    TEST_ASSERT(err == NULL, err);
}
void test_long_loops_records_lapse(void) {
    g_ll_nowed = 0;
    const char *err = ll_judge_end(&(struct ll_end){ ll_payer, ll_space_end, 64, 600 });
    u32 named = 0;
    for (u32 i = 0; i < g_ll_nowed; i++) named += burrow_payer_for_test(ll_owed()[i]) != NULL;
    for (u32 i = 0; i < g_ll_nowed && !named; i++) burrow_unref(ll_owed()[i]);
    TEST_ASSERT(err == NULL, err);
    TEST_ASSERT(g_ll_nowed == LL_OWED && named == 0, "no record names either payer any more");
}

static u32          g_ll_pauses;     // between pieces, with the range as it was
static u32          g_ll_gaps;       // and while an unmap gives back what it took
static struct Proc *g_ll_p;
static u64          g_ll_lo, g_ll_hi;
static bool         g_ll_clean;      // the range was there whole at each pause, and gone at each gap
static void       (*g_ll_beside)(u64 at);    // a sibling's turn: at each of them
static bool         g_ll_did;
static s64          g_ll_made;       // and what it was answered

static bool ll_there(struct AddrSpace *as, u64 va) {
    struct Vma *v = vma_lookup_in(as, va);
    if (!v || !v->burrow) return false;
    return v->burrow->type != BURROW_TYPE_ANON_LAZY ||
           burrow_lazy_slot_for_test(v->burrow, (size_t)((v->burrow_offset + va - v->vaddr_start) / PAGE_SIZE));
}
static void ll_count_pause(struct AddrSpace *as, u64 at) {
    const bool lo = ll_there(as, g_ll_lo), hi = ll_there(as, g_ll_hi - PAGE_SIZE);
    if (at ? !(lo && hi) : lo || hi) g_ll_clean = false;
    if (at) g_ll_pauses++;
    else    g_ll_gaps++;
    if (g_ll_beside) g_ll_beside(at);
}

static s64 ll_counted(s64 (*call)(struct Proc *, u64, u64), struct Proc *p, u64 va, u64 length) {
    g_ll_pauses = g_ll_gaps = 0;
    g_ll_clean  = true;
    g_ll_did    = false;
    g_ll_p      = p;
    g_ll_lo     = va;
    g_ll_hi     = va + length;
    burrow_piece_pause_hook_for_test(ll_count_pause);
    s64 rc = call(p, va, length);
    burrow_piece_pause_hook_for_test(NULL);
    g_ll_beside = NULL;
    return rc;
}
static s64 ll_counted_decommit(struct Proc *p, u64 va, u64 length) {
    return ll_counted(sys_burrow_decommit_for_proc, p, va, length);
}
static s64 ll_counted_detach(struct Proc *p, u64 va, u64 length) {
    return ll_counted(sys_burrow_detach_for_proc, p, va, length);
}
static u32 ll_held(struct Proc *p, u64 va) {
    struct Vma *v = vma_lookup(p, va);
    return v && v->burrow ? burrow_lazy_resident_count(v->burrow) : 0;
}

static s64 ll_dontneed(struct Proc *p, u64 va, u64 length) { return burrow_dontneed(p, va, length); }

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
    bool again_ok = cut && ll_touch(p, (u64)va + PAGE_SIZE, 300, 2 * PAGE_SIZE);
    s64 unneeded = again_ok ? ll_counted(ll_dontneed, p, (u64)va, 600 * PAGE_SIZE) : -1;
    u32 for_unneeded = g_ll_pauses, left_then = ll_held(p, (u64)va);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && cut, "fixture: 600 pages 2 MiB apart, then 600 mappings of one page");
    TEST_ASSERT(sparse == 0 && again == 0 && cuts == 0, "each range is released");
    TEST_EXPECT_EQ(for_sparse, 2u, "600 pages far apart are three pieces");
    TEST_EXPECT_EQ(left, 0u, "and give everything back");
    TEST_EXPECT_EQ(for_none, 0u, "a range that holds nothing is one");
    TEST_EXPECT_EQ(for_cuts, 2u, "600 mappings that hold nothing are three");
    TEST_ASSERT(again_ok && unneeded == 0 && for_unneeded == 2 && left_then == 0,
                "and so with a page in every other one, for the phenotype's advice");
}

static u64 g_ll_tail;       // from here on, 100 pages
static s64 g_ll_block;
static void ll_block_in_the_tail(u64 at) {
    if (g_ll_did || at > g_ll_tail) return;
    g_ll_did = true;
    if (sys_burrow_detach_for_proc(g_ll_p, g_ll_tail, 100 * PAGE_SIZE) != 0) return;
    g_ll_block = sys_burrow_attach_for_proc(g_ll_p, 100 * PAGE_SIZE);
    if (g_ll_block > 0 && !ll_touch(g_ll_p, (u64)g_ll_block, 1, PAGE_SIZE)) g_ll_block = 0;
}

// Between two pieces a sibling may map what it likes into the rest of the range.
void test_long_loops_decommit_of_what_changed(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 600, PAGE_SIZE);
    g_ll_tail   = (u64)va + 500 * PAGE_SIZE;
    g_ll_block  = 0;
    g_ll_beside = ll_block_in_the_tail;
    s64 rc = ok ? ll_counted_decommit(p, (u64)va, 600 * PAGE_SIZE) : -1;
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

// A long unmap is one step for whoever looks: its leaves go ahead in pieces with the
// range as it was, and what it took is given back in pieces with the range gone.
void test_long_loops_detach_pieces(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 eager = sys_burrow_attach_for_proc(p, 600 * PAGE_SIZE);
    bool ok = eager > 0 && ll_touch(p, (u64)eager, 600, PAGE_SIZE);
    s64 gone = ok ? ll_counted_detach(p, (u64)eager, 600 * PAGE_SIZE) : -1;
    u32 for_eager = g_ll_pauses, gaps_eager = g_ll_gaps, left = p->as->page_count;
    bool eager_clean = g_ll_clean;
    s64 lazy = sys_burrow_attach_lazy_for_proc(p, 1200 * PAGE_SIZE);
    ok = ok && lazy > 0 && ll_touch(p, (u64)lazy, 1200, PAGE_SIZE);
    s64 one = ok ? ll_counted_detach(p, (u64)lazy, SCHED_LOOP_STRIDE * PAGE_SIZE) : -1;
    u32 for_one = g_ll_pauses + g_ll_gaps;
    u64 mid = (u64)lazy + 400 * PAGE_SIZE;
    s64 cut = ok ? ll_counted_detach(p, mid, 600 * PAGE_SIZE) : -1;
    u32 for_cut = g_ll_pauses, gaps_cut = g_ll_gaps;
    bool cut_clean = g_ll_clean;
    u32 data = ll_held(p, mid - PAGE_SIZE), paid = p->as->page_count - p->as->pgtable_pages;
    bool hole = !vma_lookup(p, mid) && vma_lookup(p, mid + 600 * PAGE_SIZE) && !p->as->leaving;
    struct Vma *below = vma_lookup(p, mid - PAGE_SIZE);
    u32 owed = below && below->burrow ? burrow_lazy_footprint(below->burrow) : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok, "fixture: 600 pages of a block and 1200 lazy ones, all touched");
    TEST_ASSERT(gone == 0 && left == 0, "the block goes, and its pages with it");
    TEST_ASSERT(for_eager == 2 && gaps_eager == 0, "its 600 leaves are three pieces, its pages one");
    TEST_ASSERT(one == 0 && for_one == 0, "a range of one piece goes in one hold");
    TEST_ASSERT(cut == 0 && hole, "the middle of a mapping goes");
    TEST_EXPECT_EQ(for_cut, 2u, "its leaves in three pieces");
    TEST_EXPECT_EQ(gaps_cut, 3u, "its pages in three");
    TEST_ASSERT(eager_clean && cut_clean, "and nobody sees a part of it");
    TEST_EXPECT_EQ(data, 1200u - SCHED_LOOP_STRIDE - 600u, "what is beside it stays");
    TEST_EXPECT_EQ(paid, owed, "and is all that is paid for");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "until the space goes");
}

// A place mapped over is the old mapping or the new one, for whoever looks.
void test_long_loops_map_over_in_one_step(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 va = sys_burrow_attach_lazy_for_proc(p, 700 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 700, PAGE_SIZE);
    s64 at = ok ? ll_counted(ll_map_fixed, p, (u64)va, 600 * PAGE_SIZE) : -1;
    const u32 pauses = g_ll_pauses, gaps = g_ll_gaps;
    const u32 new_holds = ll_held(p, (u64)va), old_holds = ll_held(p, (u64)va + 600 * PAGE_SIZE);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && at == va, "fixture: 600 of 700 touched pages are mapped over");
    TEST_ASSERT(pauses == 2 && gaps == 3, "the leaves went in pieces, and the pages");
    TEST_ASSERT(g_ll_clean, "with all of the old there at each pause, and all of the new at each gap");
    TEST_ASSERT(new_holds == 0 && old_holds == 100, "the new holds nothing, the old what is left of it");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// Many mappings are as long as many pages, and each has a Burrow that dies.
// `n` mappings of a page side by side, which nothing merges, each with its Burrow: the
// address of the first, or 0.
static u64 ll_many(struct Proc *p, u32 n) {
    s64 va = 0;
    for (u32 i = 0; i < n; i++) {
        s64 at = sys_burrow_reserve_for_proc(p, PAGE_SIZE, i % 2 ? BURROW_PROT_READ
                                             : BURROW_PROT_READ | BURROW_PROT_WRITE, 0);
        if (i == 0) va = at;
        if (at <= 0 || at != va + (s64)(i * PAGE_SIZE)) return 0;
    }
    return (u64)va;
}
static u32 ll_data(const struct Proc *p) { return p->as->page_count - p->as->pgtable_pages; }

void test_long_loops_many_mappings(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    u64 va = ll_many(p, 600);
    bool ok = va && ll_touch(p, (u64)va, 300, 2 * PAGE_SIZE);
    u64 made = burrow_total_created() - burrow_total_destroyed() - live;
    s64 rc = ok ? ll_counted_detach(p, (u64)va, 600 * PAGE_SIZE) : -1;
    const u32 pauses = g_ll_pauses, gaps = g_ll_gaps, paid = p->as->page_count, maps = p->as->vma_count;
    u64 kept = burrow_total_created() - burrow_total_destroyed() - live;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && made == 600, "fixture: 600 mappings of a page, each with a Burrow, half of them touched");
    TEST_EXPECT_EQ(rc, 0, "they go");
    TEST_EXPECT_EQ(pauses, 2u, "the leaves go ahead in three pieces, for a mapping passed counts as one does");
    TEST_EXPECT_EQ(gaps, 2u, "256 of the mappings go in the hold, and the rest in two pieces");
    TEST_ASSERT(paid == 0 && maps == 0, "with nothing left to pay for");
    TEST_EXPECT_EQ(kept, 0ull, "and no Burrow");
}

// What leaves is counted nowhere, so a long unmap starts when nothing of another's does:
// here a sibling fills 600 mappings and unmaps them while 88 of the first 600 are left.
static u32 g_ll_most;
static void ll_unmap_at_a_gap(u64 at) {
    if (at) return;
    u32 holding = 0;
    for (struct vma_gone *g = g_ll_p->as->leaving; g; g = g->next) holding += g->leaving != NULL;
    if (holding > g_ll_most) g_ll_most = holding;
    if (g_ll_did) return;
    g_ll_did = true;
    u64 va = ll_many(g_ll_p, 600);
    g_ll_made = va ? sys_burrow_detach_for_proc(g_ll_p, va, 600 * PAGE_SIZE) : -1;
}
void test_long_loops_one_leaves_at_a_time(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    u64 va = ll_many(p, 600);
    g_ll_most   = 0;
    g_ll_made   = -1;
    g_ll_beside = ll_unmap_at_a_gap;
    s64 rc = va ? ll_counted_detach(p, va, 600 * PAGE_SIZE) : -1;
    const bool none = !p->as->leaving && !p->as->vmas;
    ll_space_free(p);
    TEST_ASSERT(va && rc == 0 && g_ll_made == 0, "fixture: 600 mappings go, and 600 more meanwhile");
    TEST_EXPECT_EQ(g_ll_most, 1u, "the second unmap waited for the first's mappings");
    TEST_ASSERT(none, "nothing is mapped or leaving");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// A fork finishes what another's unmap has still to give back, and frees what dies of it: left
// to the unmap, it would be as much as that had mappings, and another long unmap may begin.
static u64 g_ll_live, g_ll_kept;
static void ll_help_at_a_gap(u64 at) {
    if (at || g_ll_did) return;
    g_ll_did = true;
    spin_lock(&g_ll_p->as->lock);
    if (burrow_leaving_finish(g_ll_p->as)) return;
    bool left = false;
    for (struct vma_gone *g = g_ll_p->as->leaving; g; g = g->next) left |= g->leaving != NULL;
    spin_unlock(&g_ll_p->as->lock);
    g_ll_made = left ? -1 : 0;
    g_ll_kept = burrow_total_created() - burrow_total_destroyed() - g_ll_live;
}
void test_long_loops_help_frees_what_it_takes(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    g_ll_live   = burrow_total_created() - burrow_total_destroyed();
    u64 va      = ll_many(p, 600);
    g_ll_made   = -1;
    g_ll_kept   = 0;
    g_ll_beside = ll_help_at_a_gap;
    s64 rc = va ? ll_counted_detach(p, va, 600 * PAGE_SIZE) : -1;
    const u64 after = burrow_total_created() - burrow_total_destroyed() - g_ll_live;
    ll_space_free(p);
    TEST_ASSERT(va && rc == 0 && g_ll_made == 0, "fixture: a fork takes over the last of 600 mappings");
    TEST_EXPECT_EQ(g_ll_kept, 0ull, "and leaves none of their Burrows to the unmap");
    TEST_EXPECT_EQ(after, 0ull, "nothing is left");
}

// An unmap whose last piece another call has taken: it ends when that one has freed it, and
// not before, for its program may ask for as much again. One that is to die does not wait,
// and its helpers end without it. The piece is held here, in the place of three helpers, of
// which the middle one ends first and the last to come ends last.
static u32 g_ll_devices, g_ll_shared, g_ll_counted;     // the last: pages the space counts as lent, then
static void ll_who_leaves_at_a_gap(u64 at);
static struct vma_gone g_ll_helped;
static struct Proc    *g_ll_owner;
static u32             g_ll_ended;
static bool            g_ll_exited;
static u64             g_ll_at_end;
static void ll_owner(void *arg) {
    burrow_gone_end((struct AddrSpace *)arg, &g_ll_helped);
    g_ll_at_end = burrow_total_created() - burrow_total_destroyed();
    __atomic_store_n(&g_ll_ended, 1u, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_ll_exited);
}
static bool ll_owner_ended(void) { return __atomic_load_n(&g_ll_ended, __ATOMIC_ACQUIRE) != 0; }
static const char *ll_helped_unmap(struct Proc *p, bool dies) {
    struct AddrSpace *as = p->as;
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    const u64 va   = ll_many(p, 400);
    struct vma_dead dead = { 0 };
    struct vma_help help[3];
    if (!va) return "fixture: 400 mappings";
    spin_lock(&as->lock);
    const int rc = vma_unmap_in(as, true, p, va, 400 * PAGE_SIZE, &g_ll_helped);
    if (rc == 0) vma_leaving_piece_in(as, &g_ll_helped, &dead);
    for (u32 i = 0; i < 3; i++) vma_help_begin_in(&g_ll_helped, &help[i]);
    const bool all = rc == 0 && !g_ll_helped.leaving && dead.burrows;
    spin_unlock(&as->lock);
    g_ll_ended  = 0;
    g_ll_exited = false;
    g_ll_at_end = 0;
    struct Thread *t = thread_create_with_arg(g_ll_owner, ll_owner, as);
    const int tid = t ? t->tid : 0;
    if (t) ready(t);
    TEST_YIELD_UNTIL_SOFT(test_thread_sleeping(g_ll_owner, tid) || ll_owner_ended());
    const bool waits = t && test_thread_sleeping(g_ll_owner, tid) && !ll_owner_ended();
    if (dies) {
        __atomic_store_n(&g_ll_owner->group_exit_msg, "killed", __ATOMIC_RELEASE);
        (void)wakeup(&g_ll_helped.unhelped);
        TEST_YIELD_UNTIL_SOFT(ll_owner_ended());
    }
    const bool early = ll_owner_ended();
    u32 let_go = 0;
    for (u32 i = 0; i < 3; i++) let_go += help[i].of == NULL;
    if (early) g_ll_helped = (struct vma_gone){ 0 };    // its stack is another call's
    vma_dead_finish(&dead);
    bool each = true;
    for (u32 i = 0; i < 3; i++) {
        static const u8 order[3] = { 1, 0, 2 };
        each = each && (dies || (t && test_thread_sleeping(g_ll_owner, tid)));
        spin_lock(&as->lock);
        vma_help_end_in(&help[order[i]]);
        spin_unlock(&as->lock);
    }
    TEST_YIELD_UNTIL_SOFT(ll_owner_ended());
    const bool back = ll_owner_ended();
    if (t && !back) {                                   // or the join below never ends
        spin_lock(&as->lock);
        vma_help_forget_in(&g_ll_helped);
        (void)wakeup(&g_ll_helped.unhelped);
        spin_unlock(&as->lock);
        TEST_YIELD_UNTIL_SOFT(ll_owner_ended());
    }
    if (t) test_thread_join_reaped(g_ll_owner, tid, &g_ll_exited);
    __atomic_store_n(&g_ll_owner->group_exit_msg, NULL, __ATOMIC_RELEASE);
    if (!all || !t)        return "fixture: an unmap of 400 mappings, and helpers with the last 144";
    if (!waits)            return "the unmap waits for its helper";
    if (early != dies)     return dies ? "one that is to die does not" : "until that has freed its piece";
    if (let_go != (dies ? 3u : 0u)) return "and its helpers know it";
    if (!each)             return "it waits for each of its helpers";
    if (!back)             return "and comes back when the last has ended";
    if (!dies && g_ll_at_end != live) return "all of it is free when it returns";
    if (as->leaving || burrow_total_created() - burrow_total_destroyed() != live) return "nothing is left";
    return NULL;
}
static void ll_helped_case(bool dies) {
    struct Proc *p = proc_alloc();
    g_ll_owner     = proc_alloc();
    const char *err = p && g_ll_owner ? ll_helped_unmap(p, dies) : "proc_alloc";
    if (p) ll_space_free(p);
    if (g_ll_owner) ll_space_free(g_ll_owner);
    g_ll_owner = NULL;
    TEST_ASSERT(err == NULL, err);
}
void test_long_loops_the_unmap_waits_for_its_helper(void) { ll_helped_case(false); }
void test_long_loops_a_dying_unmap_does_not_wait(void)    { ll_helped_case(true); }

// A waterhole is mapped as often as its program likes, and each mapping has a claim: they
// leave as other memory does, so no hold and no thread has all of them at once.
void test_long_loops_waterholes_leave(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    struct test_retained was = test_retained_now();
    s64 h  = sys_waterhole_for_proc(p, PAGE_SIZE, 0), va = 0;
    bool ok = h >= 0;
    for (u32 i = 0; ok && i < 600; i++) {
        s64 at = sys_burrow_map_file_for_proc(p, (u64)h, 0, PAGE_SIZE, BURROW_PROT_READ, BURROW_MAP_SHARED, 0);
        if (i == 0) va = at;
        ok = at > 0 && at == va + (s64)(i * PAGE_SIZE);
    }
    ok = h >= 0 && handle_close(p, (hidx_t)h) == 0 && ok;
    const u32 counted = p->as->shared_map_pages;
    g_ll_devices = g_ll_shared = g_ll_counted = 0;
    g_ll_beside  = ll_who_leaves_at_a_gap;
    s64 rc = ok ? ll_counted_detach(p, (u64)va, 600 * PAGE_SIZE) : -1;
    const u32 gaps = g_ll_gaps, left = p->as->shared_map_pages;
    ll_space_free(p);
    TEST_ASSERT(ok && counted == 600, "fixture: a page mapped 600 times");
    TEST_ASSERT(rc == 0 && left == 0, "all of it is unmapped");
    TEST_EXPECT_EQ(gaps, 2u, "256 go in the hold and the rest in two pieces");
    TEST_EXPECT_EQ(g_ll_shared, 88u, "the last of them seen after the first piece");
    TEST_EXPECT_EQ(g_ll_counted, 88u, "and counted while they are held");
    TEST_ASSERT(test_retained_same(&was), "every claim is settled");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// Two calls give back at once and the one that began first ends first: only its own entry
// goes, for the other's is on a stack that is still in use.
void test_long_loops_the_older_ends_first(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 va = ll_many(p, 1200);
    struct vma_gone a, b;
    int one = -1, two = -1;
    bool first = false, second = false;
    if (va) {
        spin_lock(&p->as->lock);
        one = vma_unmap_in(p->as, true, p, va, 600 * PAGE_SIZE, &a);
        two = vma_unmap_in(p->as, true, p, va + 600 * PAGE_SIZE, 600 * PAGE_SIZE, &b);
        spin_unlock(&p->as->lock);
        first  = p->as->leaving == &b && b.next == &a;
        burrow_gone_end(p->as, &a);
        second = p->as->leaving == &b && !b.next && b.leaving;
        burrow_gone_end(p->as, &b);
    }
    const bool none = !p->as->leaving;
    ll_space_free(p);
    TEST_ASSERT(va && one == 0 && two == 0 && first, "fixture: two unmaps of 600 mappings leave");
    TEST_ASSERT(second, "after the first has ended the second is still known");
    TEST_ASSERT(none, "and then nothing is");
}

// Every kind of memory may leave: a block paid for whole, shared memory, a guard, a file.
// What each cost comes back with it, and memory that another Proc lent is counted until then.
// A device's window may not: its claim is free when the call returns, whatever came first.
// What leaves last goes back first, and the look comes after a piece: 300 mappings behind the
// two have them still there if they left too.
static void ll_who_leaves_at_a_gap(u64 at) {
    if (at) return;
    for (struct vma_gone *g = g_ll_p->as->leaving; g; g = g->next)
        for (struct Vma *v = g->leaving; v; v = v->next) {
            g_ll_devices += v->burrow && v->burrow->type == BURROW_TYPE_DMA;
            if (!(v->flags & VMA_FLAG_SHARED_IN)) continue;
            g_ll_shared++;
            g_ll_counted = g_ll_p->as->shared_map_pages;
        }
}
void test_long_loops_kinds_that_leave(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    const u32 paid = ll_data(p);
    u64 va = ll_many(p, 300), at = va + 300 * PAGE_SIZE;
    bool ok = va && sys_burrow_attach_for_proc(p, 8 * PAGE_SIZE) == (s64)at;
    ok = ok && sys_mmap_fixed_anon_core(p, at + 8 * PAGE_SIZE, 4 * PAGE_SIZE, VIV_PROT_READ | VIV_PROT_WRITE,
                                        VMA_PROT_RW, true) == (s64)(at + 8 * PAGE_SIZE) &&
         ll_touch(p, at + 8 * PAGE_SIZE, 4, PAGE_SIZE);
    struct Vma *guard = vma_alloc_guard(at + 12 * PAGE_SIZE, at + 13 * PAGE_SIZE);
    spin_lock(&p->as->lock);
    ok = ok && guard && vma_insert_in(p->as, true, guard) == 0;
    spin_unlock(&p->as->lock);
    struct Spoor *f = spoor_alloc(&g_ll_dev);
    struct Burrow *file = f ? burrow_create_file(f, 0, 4 * PAGE_SIZE, false) : NULL;
    struct KObj_DMA *k = kobj_dma_create(PAGE_SIZE, NULL);
    struct Burrow *window = k ? burrow_create_dma(k) : NULL;
    ok = ok && file && window &&
         burrow_map(p, file, at + 13 * PAGE_SIZE, 4 * PAGE_SIZE, VMA_PROT_READ) == 0 &&
         burrow_map(p, window, at + 17 * PAGE_SIZE, PAGE_SIZE, VMA_PROT_RW) == 0;
    if (file)   burrow_unref(file);
    else if (f) spoor_clunk(f);
    if (window) burrow_unref(window);
    if (k)      kobj_dma_unref(k);
    struct Burrow *theirs = burrow_create_anon(PAGE_SIZE, false);
    spin_lock(&p->as->lock);
    ok = ok && theirs && burrow_share_into(p, theirs, at + 18 * PAGE_SIZE, VMA_PROT_RW) == 0;
    spin_unlock(&p->as->lock);
    if (theirs) burrow_unref(theirs);
    ok = ok && p->as->shared_map_pages == 1 && ll_many(p, 300) == at + 19 * PAGE_SIZE;
    const u32 then = ll_data(p);
    g_ll_devices = g_ll_shared = g_ll_counted = 0;
    g_ll_beside  = ll_who_leaves_at_a_gap;
    s64 rc = ok ? ll_counted_detach(p, va, 619 * PAGE_SIZE) : -1;
    const u32 gaps = g_ll_gaps, after = ll_data(p);
    const bool none = !p->as->vmas && p->as->vma_count == 0 && p->as->shared_map_pages == 0;
    ll_space_free(p);
    TEST_ASSERT(ok && then >= paid + 12, "fixture: a block, shared memory, a guard, a file, a window and a share between 300 mappings and 300");
    TEST_ASSERT(rc == 0 && gaps == 2 && none, "256 go in the hold, the rest in two pieces");
    TEST_EXPECT_EQ(g_ll_devices, 0u, "but the window in the hold");
    TEST_EXPECT_EQ(g_ll_shared, 1u, "what another Proc lent leaves as the others do");
    TEST_EXPECT_EQ(g_ll_counted, 1u, "and is counted while it is held");
    TEST_EXPECT_EQ(after, paid, "and every page they cost is back");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// Memory that another program lent, mapped to be read: a waterhole, whose leaves all come with
// the mapping, a ring, a weave and a GPU buffer, whose leaves come with the touch. *word is
// the first word of its sixth page.
enum ll_lent { LL_HOLE, LL_RING, LL_WEAVE, LL_GPU, LL_LENT_KINDS };
static struct Proc *ll_borrower(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = 0x1234u;           // no exemption: what a touch needs, it is asked for
    if (test_proc_own_account(p)) return p;
    ll_space_free(p);
    return NULL;
}
static bool ll_access(struct Proc *p, u64 va, bool write) {
    struct fault_info fi;
    for (u32 k = 0; k < sizeof(fi); k++) ((u8 *)&fi)[k] = 0;
    fi.vaddr       = va;
    fi.ec          = 0x24;
    fi.fsc         = 0x07;
    fi.fault_level = 3;
    fi.is_write    = write;
    fi.from_user   = fi.is_translation = true;
    return userland_demand_page(p, &fi) == FAULT_HANDLED;
}
static u64 ll_lend(struct Proc *p, enum ll_lent kind, u32 pages, u32 **word) {
    const u64 size = (u64)pages * PAGE_SIZE;
    *word = NULL;
    if (kind == LL_HOLE) {
        s64 h  = sys_waterhole_for_proc(p, size, 0);
        s64 va = h < 0 ? h : sys_burrow_map_file_for_proc(p, (u64)h, 0, size, BURROW_PROT_READ, BURROW_MAP_SHARED, 0);
        if (h < 0 || handle_close(p, (hidx_t)h) != 0 || va <= 0) return 0;
        *word = burrow_waterhole_kva(vma_lookup(p, (u64)va)->burrow, 5);
        return (u64)va;
    }
    const u64 va = EXEC_USER_BURROW_BASE;
    struct KObj_DMA *k = kind == LL_WEAVE ? kobj_dma_create_weave(size, NULL)
                       : kind == LL_GPU   ? kobj_dma_create_gpu_bo(size, NULL) : NULL;
    struct Burrow *b = kind == LL_RING ? burrow_create_anon(size, false) : k ? burrow_create_dma(k) : NULL;
    bool ok = b != NULL;
    if (ok) *word = pa_to_kva(k ? kobj_dma_pa_at(k, 5 * PAGE_SIZE) : page_to_pa(b->pages) + 5 * PAGE_SIZE);
    spin_lock(&p->as->lock);
    ok = ok && burrow_share_into(p, b, va, VMA_PROT_READ) == 0;
    spin_unlock(&p->as->lock);
    for (u32 i = 0; ok && i < pages; i++) ok = ll_access(p, va + i * PAGE_SIZE, false);
    if (b) burrow_unref(b);
    if (k) kobj_dma_unref(k);
    return ok ? va : 0;
}

// Its leaves go ahead of the hold as those of other memory do, and one that is touched
// meanwhile comes back: the same page, with the mapping's rights and no more. A waterhole's does
// in a space that has no page left to pay for a table. At the last pause, for by then all
// leaves that go have gone from the table of the sixth page.
static u32 *g_ll_word;
static u32  g_ll_costs;                  // the tables that the touch may need
static void ll_read_what_was_lent(u64 at) {
    if (g_ll_did || at < g_ll_lo + 768 * PAGE_SIZE) return;
    g_ll_did = true;
    struct AddrSpace *as = g_ll_p->as;
    const u64 va = g_ll_lo + 5 * PAGE_SIZE;
    const u32 paid = as->page_count, tables = as->pgtable_pages, budget = as->page_budget;
    u32 read = 0;
    as->page_budget = paid + g_ll_costs;
    bool ok = !mmu_user_pte_admits(as, va, false, false) && ll_access(g_ll_p, va, false);
    ok = ok && mmu_user_pte_admits(as, va, false, false) && !mmu_user_pte_admits(as, va, true, false) &&
         !ll_access(g_ll_p, va, true);
    ok = ok && mmu_cross_proc_read(as->pgtable_root, va, &read, 4) == 4 && read == *g_ll_word;
    as->page_budget = budget;
    g_ll_made = ok && as->page_count == paid + g_ll_costs && as->pgtable_pages == tables + g_ll_costs ? 0 : -1;
}
void test_long_loops_lent_comes_back(void) {
    struct test_retained was = test_retained_now();
    u32 made = 0, back = 0, clean = 0;
    u64 live = burrow_total_created() - burrow_total_destroyed(), dma = kobj_dma_live_count();
    for (enum ll_lent kind = LL_HOLE; kind < LL_LENT_KINDS; kind++) {
        struct Proc *p = ll_borrower();
        const u64 va = p ? ll_lend(p, kind, 1024, &g_ll_word) : 0;
        if (va) {
            made++;
            *g_ll_word  = 0x1E570000u + kind;
            g_ll_costs  = kind == LL_HOLE ? 0 : 1;
            g_ll_made   = -1;
            g_ll_beside = ll_read_what_was_lent;
            s64 rc = ll_counted_detach(p, va, 1024 * PAGE_SIZE);
            back  += rc == 0 && g_ll_pauses == 3 && g_ll_gaps == 0 && g_ll_made == 0;
            clean += !p->as->vmas && p->as->shared_map_pages == 0 && p->as->page_count == 0 &&
                     !mmu_user_pte_admits(p->as, va, false, false) && test_proc_retains(p) == 0;
        }
        if (p) ll_space_free(p);
    }
    TEST_EXPECT_EQ(made, (u32)LL_LENT_KINDS, "fixture: 1024 pages of each kind, lent to be read");
    TEST_EXPECT_EQ(back, (u32)LL_LENT_KINDS, "the leaves go in four pieces, and a touch puts one back, a waterhole's for nothing");
    TEST_EXPECT_EQ(clean, (u32)LL_LENT_KINDS, "which goes with the rest, and with all that it cost");
    TEST_ASSERT(burrow_total_created() - burrow_total_destroyed() == live && kobj_dma_live_count() == dma &&
                test_retained_same(&was), "nothing is left");
}

// Many mappings of one waterhole, nothing else holding it: they leave as other mappings do,
// each counted until it has gone, and the last one ends the memory and what it cost.
static u32 g_ll_counted_in[4], g_ll_kept_for[4];
static void ll_count_what_was_lent(u64 at) {
    if (at || g_ll_gaps > 4) return;
    g_ll_counted_in[g_ll_gaps - 1] = g_ll_p->as->shared_map_pages;
    g_ll_kept_for[g_ll_gaps - 1]   = (u32)test_proc_retains(g_ll_p);
}
void test_long_loops_many_lent_mappings(void) {
    struct test_retained was = test_retained_now();
    struct Proc *p = ll_borrower();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 h = sys_waterhole_for_proc(p, 2 * PAGE_SIZE, 0), va = 0;
    bool ok = h >= 0;
    for (u32 i = 0; ok && i < 600; i++) {
        s64 at = sys_burrow_map_file_for_proc(p, (u64)h, (i % 2) * PAGE_SIZE, PAGE_SIZE, BURROW_PROT_READ,
                                              BURROW_MAP_SHARED, 0);
        if (i == 0) va = at;
        ok = at > 0 && at == va + (s64)(i * PAGE_SIZE);
    }
    ok = ok && handle_close(p, (hidx_t)h) == 0 && p->as->shared_map_pages == 1200 && test_proc_retains(p) == 2;
    for (u32 i = 0; i < 4; i++) g_ll_counted_in[i] = g_ll_kept_for[i] = 0;
    g_ll_beside = ll_count_what_was_lent;
    s64 rc = ok ? ll_counted_detach(p, (u64)va, 600 * PAGE_SIZE) : -1;
    const u32 pauses = g_ll_pauses, gaps = g_ll_gaps;
    const bool none = !p->as->vmas && !p->as->leaving && p->as->shared_map_pages == 0 && p->as->page_count == 0 &&
                      p->as->vma_count == 0 && test_proc_retains(p) == 0;
    const u64 after = burrow_total_created() - burrow_total_destroyed();
    ll_space_free(p);
    TEST_ASSERT(ok, "fixture: 600 mappings of a page, side by side, of one waterhole with two");
    TEST_ASSERT(rc == 0 && pauses == 2 && gaps == 2, "the leaves go in three pieces, the mappings in three");
    TEST_EXPECT_EQ(g_ll_counted_in[0], 2 * 88u, "the 88 left after two pieces are counted, two pages each");
    TEST_EXPECT_EQ(g_ll_kept_for[0], 2u, "and keep the memory");
    TEST_ASSERT(g_ll_counted_in[1] == 0 && none, "after the last nothing is counted");
    TEST_ASSERT(after == live && test_retained_same(&was), "or left");
}

// Behind the first 256 the mappings of a range leave as they are linked, in one step, if the
// space's list is all that knows them. Shared memory is in one record more and a waterhole in
// another, and a device's window may not leave, so with one of those among them each is
// taken out by itself. Either way the list
// closes over the range, between a mapping cut at its end and one cut at its start, and no
// count or list of the space has what is leaving.
enum ll_run { LL_RUN_PLAIN, LL_RUN_SHARED, LL_RUN_HOLE, LL_RUN_WINDOW, LL_RUNS };
static u32 g_ll_closed, g_ll_uncounted, g_ll_going;
static void ll_look_at_the_list(u64 at) {
    if (at || g_ll_did) return;
    g_ll_did = true;
    struct AddrSpace *as = g_ll_p->as;
    const struct Vma *a = as->vmas, *b = a ? a->next : NULL;
    g_ll_closed    += b && !a->prev && b->prev == a && !b->next && a->vaddr_end == g_ll_lo && b->vaddr_start == g_ll_hi;
    g_ll_uncounted += as->vma_count == 2 && vma_keyed_count_for_test(as) == 0 && as->shared_maps == 0;
    for (struct vma_gone *g = as->leaving; g; g = g->next)
        for (const struct Vma *v = g->leaving; v; v = v->next) {
            g_ll_going++;
            g_ll_devices += v->burrow && v->burrow->type == BURROW_TYPE_DMA;
        }
}
static s64 ll_run_middle(struct Proc *p, enum ll_run kind, u64 at) {
    if (kind == LL_RUN_PLAIN) return sys_burrow_attach_for_proc(p, PAGE_SIZE);
    if (kind == LL_RUN_SHARED)
        return sys_mmap_fixed_anon_core(p, at, PAGE_SIZE, VIV_PROT_READ | VIV_PROT_WRITE, VMA_PROT_RW, true);
    if (kind == LL_RUN_WINDOW) {
        struct KObj_DMA *k = kobj_dma_create(PAGE_SIZE, NULL);
        struct Burrow *window = k ? burrow_create_dma(k) : NULL;
        spin_lock(&p->as->lock);
        const bool in = window && burrow_map(p, window, at, PAGE_SIZE, VMA_PROT_RW) == 0;
        spin_unlock(&p->as->lock);
        if (window) burrow_unref(window);
        if (k)      kobj_dma_unref(k);
        return in ? (s64)at : -1;
    }
    const s64 h  = sys_waterhole_for_proc(p, PAGE_SIZE, 0);
    const s64 va = h < 0 ? h : sys_burrow_map_file_for_proc(p, (u64)h, 0, PAGE_SIZE, BURROW_PROT_READ, BURROW_MAP_SHARED, 0);
    return h >= 0 && handle_close(p, (hidx_t)h) == 0 ? va : -1;
}
void test_long_loops_a_run_leaves(void) {
    struct test_retained was = test_retained_now();
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    u32 made = 0, gone = 0, after = 0;
    g_ll_closed = g_ll_uncounted = g_ll_going = g_ll_devices = 0;
    for (enum ll_run kind = LL_RUN_PLAIN; kind < LL_RUNS; kind++) {
        struct Proc *p = ll_borrower();
        if (!p) break;
        const s64 head = sys_burrow_attach_for_proc(p, 4 * PAGE_SIZE);
        const u64 va = head > 0 ? ll_many(p, 300) : 0, mid = va + 300 * PAGE_SIZE;
        bool ok = va == (u64)head + 4 * PAGE_SIZE && ll_touch(p, va, 150, 2 * PAGE_SIZE) &&
                  ll_run_middle(p, kind, mid) == (s64)mid && ll_many(p, 300) == mid + PAGE_SIZE;
        const s64 tail = ok ? sys_burrow_attach_lazy_for_proc(p, 4 * PAGE_SIZE) : -1;
        ok = ok && tail == (s64)(mid + 301 * PAGE_SIZE) && ll_touch(p, (u64)tail, 4, PAGE_SIZE) && p->as->vma_count == 603;
        made += ok;
        g_ll_beside = ll_look_at_the_list;
        const s64 rc = ok ? ll_counted_detach(p, (u64)head + 2 * PAGE_SIZE, 605 * PAGE_SIZE) : -1;
        gone += rc == 0 && g_ll_gaps == 2 && !p->as->leaving;
        const bool rest = ok && ll_held(p, (u64)tail + 2 * PAGE_SIZE) == 2 &&
                          sys_burrow_detach_for_proc(p, (u64)head, 2 * PAGE_SIZE) == 0 &&
                          sys_burrow_detach_for_proc(p, (u64)tail + 2 * PAGE_SIZE, 2 * PAGE_SIZE) == 0;
        after += rest && !p->as->vmas && p->as->vma_count == 0 && p->as->page_count == 0 &&
                 p->as->shared_map_pages == 0 && test_proc_retains(p) == 0;
        ll_space_free(p);
    }
    TEST_EXPECT_EQ(made, (u32)LL_RUNS, "fixture: 601 mappings of a page between two of four");
    TEST_EXPECT_EQ(gone, (u32)LL_RUNS, "all but the first 256 leave, and go in two pieces");
    TEST_EXPECT_EQ(g_ll_closed, (u32)LL_RUNS, "the two that are cut are next to each other");
    TEST_EXPECT_EQ(g_ll_uncounted, (u32)LL_RUNS, "and all that the space counts or looks through");
    TEST_EXPECT_EQ(g_ll_going, (u32)LL_RUNS * 92u - 1u, "with 92 still leaving after the first piece, a window not among them");
    TEST_EXPECT_EQ(g_ll_devices, 0u, "for it goes in the hold");
    TEST_EXPECT_EQ(after, (u32)LL_RUNS, "in the end nothing is paid for");
    TEST_ASSERT(burrow_total_created() - burrow_total_destroyed() == live && test_retained_same(&was), "or left");
}

// The map of a waterhole puts its leaves in a piece a hold. Between two of them a sibling that
// guesses the address touches the mapping, or unmaps it, or puts another there, or memory of
// its own; and one whose tables are refused half way goes, but not what stands in its place by
// then, be it another waterhole or more of the same.
enum ll_guess { LL_TOUCHES, LL_UNMAPS, LL_SWAPS, LL_OWN, LL_REFUSED, LL_REFUSED_SWAPS, LL_REFUSED_GROWS, LL_GUESSES };
#define LL_HOLE_PAGES 1024u
#define LL_HOLE_MORE  100u
static enum ll_guess g_ll_guess;
static hidx_t        g_ll_hole, g_ll_other;
static u32           g_ll_calls;
static s64 ll_map_hole(struct Proc *p, hidx_t h, u32 pages, u64 prot) {
    return sys_burrow_map_file_for_proc(p, (u64)h, 0, pages * PAGE_SIZE, prot, BURROW_MAP_SHARED, 0);
}
static bool ll_swap_hole(void) {
    const bool grows = g_ll_guess == LL_REFUSED_GROWS;
    return sys_burrow_detach_for_proc(g_ll_p, g_ll_lo, LL_HOLE_PAGES * PAGE_SIZE) == 0 &&
           ll_map_hole(g_ll_p, grows ? g_ll_hole : g_ll_other, LL_HOLE_PAGES + (grows ? LL_HOLE_MORE : 0u),
                       BURROW_PROT_READ) == (s64)g_ll_lo;
}
static void ll_guess_the_address(struct AddrSpace *as, u64 at) {
    if (g_ll_did) return;                // the pauses of what this does itself
    g_ll_calls++;
    const u32 full = as->page_budget;
    const u64 far  = g_ll_lo + 1000 * PAGE_SIZE;
    if (g_ll_calls == 1) {
        g_ll_clean = at == g_ll_lo + 256 * PAGE_SIZE && mmu_user_pte_admits(as, at - PAGE_SIZE, true, false) &&
                     !mmu_user_pte_admits(as, at, false, false) &&
                     as->shared_map_pages == LL_HOLE_PAGES + LL_HOLE_MORE;      // the whole of it, if a part is mapped
        g_ll_did   = true;
        switch (g_ll_guess) {
        case LL_TOUCHES: g_ll_made = ll_access(g_ll_p, far, true) && mmu_user_pte_admits(as, far, true, false) ? 0 : -1; break;
        case LL_UNMAPS:  g_ll_made = sys_burrow_detach_for_proc(g_ll_p, g_ll_lo, LL_HOLE_PAGES * PAGE_SIZE); break;
        case LL_SWAPS:   g_ll_made = ll_swap_hole() ? 0 : -1; break;
        case LL_OWN:     g_ll_made = sys_burrow_detach_for_proc(g_ll_p, g_ll_lo, LL_HOLE_PAGES * PAGE_SIZE) == 0 &&
                                     sys_burrow_attach_lazy_for_proc(g_ll_p, LL_HOLE_PAGES * PAGE_SIZE) == (s64)g_ll_lo ? 0 : -1; break;
        default:         g_ll_made = 0; as->page_budget = as->page_count; break;
        }
        g_ll_did = false;
    } else if (g_ll_guess >= LL_REFUSED_SWAPS && g_ll_calls == 3) {
        g_ll_did        = true;          // the refused one's leaves are on their way out
        as->page_budget = full + LL_HOLE_PAGES + 2u * LL_HOLE_MORE;   // the whole of a waterhole must fit
        g_ll_made       = ll_swap_hole() ? 0 : -1;
    }
}
static u32 ll_leaves(struct AddrSpace *as, bool write) {
    u32 n = 0;
    for (u32 i = 0; i < LL_HOLE_PAGES; i++) n += mmu_user_pte_admits(as, g_ll_lo + i * PAGE_SIZE, write, false);
    return n;
}
void test_long_loops_map_a_waterhole(void) {
    struct test_retained was = test_retained_now();
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    u32 made = 0, first = 0, beside = 0, answered = 0, right = 0;
    for (g_ll_guess = LL_TOUCHES; g_ll_guess < LL_GUESSES; g_ll_guess++) {
        struct Proc *p = ll_borrower();
        const s64 h = p ? sys_waterhole_for_proc(p, (LL_HOLE_PAGES + LL_HOLE_MORE) * PAGE_SIZE, 0) : -1;
        const s64 o = p ? sys_waterhole_for_proc(p, LL_HOLE_PAGES * PAGE_SIZE, 0) : -1;
        if (h >= 0 && o >= 0) {
            made++;
            struct AddrSpace *as = p->as;
            const u32 budget = as->page_budget;
            g_ll_p     = p;
            g_ll_lo    = EXEC_USER_BURROW_BASE;
            g_ll_hole  = (hidx_t)h;
            g_ll_other = (hidx_t)o;
            g_ll_calls = 0;
            g_ll_did   = g_ll_clean = false;
            g_ll_made  = -1;
            burrow_piece_pause_hook_for_test(ll_guess_the_address);
            const s64 rc = ll_map_hole(p, (hidx_t)h, LL_HOLE_PAGES, BURROW_PROT_READ | BURROW_PROT_WRITE);
            burrow_piece_pause_hook_for_test(NULL);
            as->page_budget = budget;
            const struct Vma *v = vma_lookup(p, g_ll_lo);
            const u32 r = ll_leaves(as, false), w = ll_leaves(as, true);
            const bool refused = g_ll_guess >= LL_REFUSED;
            const bool swapped = g_ll_guess == LL_SWAPS   || g_ll_guess == LL_REFUSED_SWAPS;
            first    += g_ll_clean;
            beside   += g_ll_made == 0;
            answered += rc == (refused ? -(s64)T_E_NOMEM : (s64)g_ll_lo);
            if (g_ll_guess == LL_TOUCHES)
                right += v && r == LL_HOLE_PAGES && w == LL_HOLE_PAGES && g_ll_calls == 3;
            else if (swapped)            // a leaf that the refused one's unmap took comes back
                right += v && w == 0 && as->vma_count == 1 && as->shared_map_pages == LL_HOLE_PAGES &&
                         (refused ? ll_access(p, g_ll_lo + 1000 * PAGE_SIZE, false) : r == LL_HOLE_PAGES);
            else if (g_ll_guess == LL_REFUSED_GROWS)
                right += v && v->vaddr_end == g_ll_lo + (LL_HOLE_PAGES + LL_HOLE_MORE) * PAGE_SIZE && r == LL_HOLE_PAGES &&
                         w == 0 && as->vma_count == 1 && as->shared_map_pages == LL_HOLE_PAGES + LL_HOLE_MORE;
            else if (g_ll_guess == LL_OWN)       // nothing is put into it
                right += v && v->burrow->type == BURROW_TYPE_ANON_LAZY && r == 0 && as->shared_map_pages == 0;
            else
                right += !v && !as->vmas && r == 0 && as->page_count == 0 && as->shared_map_pages == 0;
        }
        if (p) ll_space_free(p);
    }
    TEST_EXPECT_EQ(made, (u32)LL_GUESSES, "fixture: two waterholes of 1024 pages or more each time");
    TEST_EXPECT_EQ(first, (u32)LL_GUESSES, "at the first pause a quarter of the leaves is in, and all is counted");
    TEST_EXPECT_EQ(beside, (u32)LL_GUESSES, "a sibling touches it, unmaps it, and maps another there");
    TEST_EXPECT_EQ(answered, (u32)LL_GUESSES, "the address, or ENOMEM for a table that is refused");
    TEST_EXPECT_EQ(right, (u32)LL_GUESSES, "every leaf is there, or none, or those of the mapping put in its place");
    TEST_ASSERT(burrow_total_created() - burrow_total_destroyed() == live && test_retained_same(&was), "nothing is left");
}

// With no struct for a mapping a call that needs one is refused, and one that does not
// releases in the hold what it could not take along.
void test_long_loops_no_struct(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 lazy = sys_burrow_attach_lazy_for_proc(p, 1200 * PAGE_SIZE);
    bool ok = lazy > 0 && ll_touch(p, (u64)lazy, 1200, PAGE_SIZE) &&
              sys_burrow_protect_for_proc(p, (u64)lazy + 700 * PAGE_SIZE, 500 * PAGE_SIZE,
                                          BURROW_PROT_READ, 0) == 0;
    const u64 mid = (u64)lazy + 50 * PAGE_SIZE, len = 600 * PAGE_SIZE;
    vma_refuse_alloc_for_test(true);
    s64 middle = ok ? ll_counted_detach(p, mid, len) : 0;
    s64 over_middle = ok ? ll_counted(ll_map_fixed, p, mid, len) : 0;
    s64 over_whole  = ok ? ll_counted(ll_map_fixed, p, (u64)lazy, 700 * PAGE_SIZE) : 0;
    const u32 after = ll_held(p, (u64)lazy);
    s64 across = ok ? ll_counted_detach(p, (u64)lazy + 400 * PAGE_SIZE, len) : -1;
    const u32 gaps = g_ll_gaps;
    vma_refuse_alloc_for_test(false);
    u32 data = ll_held(p, (u64)lazy);
    struct Vma *v = vma_lookup(p, (u64)lazy);
    const u32 paid = p->as->page_count - p->as->pgtable_pages;
    const u32 owed = v && v->burrow ? burrow_lazy_footprint(v->burrow) : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok, "fixture: 700 pages to write beside 500 to read");
    TEST_EXPECT_EQ(middle, (s64)-1, "a middle needs a struct for its tail");
    TEST_ASSERT(over_middle == -(s64)T_E_NOMEM && over_whole == -(s64)T_E_NOMEM, "a mapping over it one of its own");
    TEST_EXPECT_EQ(after, 1200u, "and a refused call changes nothing");
    TEST_ASSERT(across == 0 && gaps == 0, "the end of one and the start of the next need none");
    TEST_ASSERT(data == 600 && paid == owed, "and go all the same, in the hold");
}

// What the range's far end refuses is refused with every page in its place.
void test_long_loops_refused_at_the_end(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->caps |= CAP_JIT;
    s64 lazy = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = lazy > 0 && ll_touch(p, (u64)lazy, 600, PAGE_SIZE);
    u64 w = 0, x = 0;
    ok = ok && sys_jit_create_region(p, PAGE_SIZE, &w, &x) == 0;
    const u64 code = w < x ? w : x;
    s64 rc = ok ? ll_counted_detach(p, (u64)lazy, code + PAGE_SIZE - (u64)lazy) : 0;
    const u32 after = ll_held(p, (u64)lazy), gaps = g_ll_gaps;
    s64 short_of = ok ? ll_counted_detach(p, (u64)lazy, code - (u64)lazy) : -1;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && code >= (u64)lazy + 600 * PAGE_SIZE, "fixture: a code region above 600 lazy pages");
    TEST_ASSERT(rc == -1 && gaps == 0, "a range that ends in a code region is refused");
    TEST_EXPECT_EQ(after, 600u, "with nothing changed");
    TEST_EXPECT_EQ(short_of, 0, "control: short of it, the range goes");
}

static void ll_shared_across_the_end(u64 at) {
    (void)at;
    if (g_ll_did) return;
    g_ll_did  = true;
    g_ll_made = sys_burrow_reserve_for_proc(g_ll_p, 500 * PAGE_SIZE, BURROW_PROT_READ, 0);
    struct Vma *v = g_ll_made > 0 ? vma_lookup(g_ll_p, (u64)g_ll_made) : NULL;
    if (v) v->flags |= VMA_FLAG_SHARED_IN;
}
static void ll_one_more_mapping(u64 at) {
    (void)at;
    if (g_ll_did) return;
    g_ll_did  = true;
    g_ll_made = sys_burrow_reserve_for_proc(g_ll_p, PAGE_SIZE, BURROW_PROT_READ | BURROW_PROT_WRITE, 0);
}

// What a sibling maps meanwhile can have the call refused, and then too it has changed
// nothing: the refusal and the change are one hold.
void test_long_loops_refused_by_a_sibling(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 va = sys_burrow_attach_lazy_for_proc(p, 400 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 400, PAGE_SIZE);
    g_ll_made   = 0;
    g_ll_beside = ll_shared_across_the_end;
    s64 cut = ok ? ll_counted_detach(p, (u64)va, 700 * PAGE_SIZE) : 0;
    const bool across = g_ll_made == va + 400 * (s64)PAGE_SIZE;
    const u32 after_cut = ll_held(p, (u64)va);
    struct Vma *v = g_ll_made > 0 ? vma_lookup(p, (u64)g_ll_made) : NULL;
    if (v) v->flags &= ~VMA_FLAG_SHARED_IN;
    ok = ok && ll_touch(p, (u64)va, 400, PAGE_SIZE);    // the leaves that went ahead of the refusal

    const u32 count = p->as->vma_count;          // the two there are; then two short of the cap
    p->as->vma_count = (u32)PROC_VMA_MAX - 2u;
    g_ll_made   = 0;
    g_ll_beside = ll_one_more_mapping;
    s64 over = ok ? ll_counted(ll_map_fixed, p, (u64)va + 10 * PAGE_SIZE, 380 * PAGE_SIZE) : 0;
    const bool took = g_ll_made > 0;
    p->as->vma_count = count + (took ? 1u : 0u);
    const u32 after_over = ll_held(p, (u64)va);
    s64 alone = ok ? ll_counted(ll_map_fixed, p, (u64)va + 10 * PAGE_SIZE, 380 * PAGE_SIZE) : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && across && took, "fixture: shared memory across the range's end, then the last mapping but one");
    TEST_ASSERT(cut == -1 && after_cut == 400, "an unmap that would cut it is refused with every page there");
    TEST_ASSERT(over == -(s64)T_E_NOMEM && after_over == 400, "and so is a mapping over the middle, short of a slot");
    TEST_EXPECT_EQ(alone, va + 10 * (s64)PAGE_SIZE, "control: with room it is made");
}

// The touch of a waterhole cannot fail (docs/BROWSER-IPC-DESIGN.md section 5), and an unmap
// that is refused after its leaves went ahead changes nothing: every page is there to be read
// in a space that can pay for no table.
void test_long_loops_lent_and_refused(void) {
    struct Proc *p = ll_borrower();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u32 *word;
    const u64 va = ll_lend(p, LL_HOLE, 700, &word);
    g_ll_made   = 0;
    g_ll_beside = ll_shared_across_the_end;
    s64 cut = va ? ll_counted_detach(p, va, 900 * PAGE_SIZE) : 0;
    const u32 pauses = g_ll_pauses, paid = p->as->page_count, budget = p->as->page_budget;
    const bool across = va && g_ll_made == (s64)(va + 700 * PAGE_SIZE);
    const bool out = va && !mmu_user_pte_admits(p->as, va, false, false);
    p->as->page_budget = paid;
    u32 there = 0;
    for (u32 i = 0; va && i < 700; i++) there += ll_access(p, va + i * PAGE_SIZE, false);
    p->as->page_budget = budget;
    const bool same = p->as->page_count == paid && p->as->shared_map_pages == 700;
    struct Vma *v = across ? vma_lookup(p, (u64)g_ll_made) : NULL;
    if (v) v->flags &= ~VMA_FLAG_SHARED_IN;
    s64 whole = va ? ll_counted_detach(p, va, 1200 * PAGE_SIZE) : -1;
    const bool none = !p->as->vmas && p->as->shared_map_pages == 0 && p->as->page_count == 0;
    ll_space_free(p);
    TEST_ASSERT(across && pauses == 2 && out, "fixture: the leaves of 700 pages went, and then something is across the range's end");
    TEST_EXPECT_EQ(cut, (s64)-1, "the unmap is refused");
    TEST_EXPECT_EQ(there, 700u, "and every page can be read, with no memory to be had");
    TEST_ASSERT(same, "none was taken");
    TEST_ASSERT(whole == 0 && none, "control: with nothing across it, the range goes");
}

// A page table serves whatever is mapped in its 2 MiB, the program's own memory too. Neither
// the refused unmap of a waterhole and what lies beside it, nor the unmap of that alone, may
// empty the table that a touch of the waterhole needs.
void test_long_loops_lent_beside_own(void) {
    struct Proc *p = ll_borrower();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u32 *word;
    const u64 va  = ll_lend(p, LL_HOLE, 64, &word);
    const s64 own = va ? sys_burrow_attach_lazy_for_proc(p, 960 * PAGE_SIZE) : -1;
    const bool beside = own == (s64)(va + 64 * PAGE_SIZE) && ll_touch(p, (u64)own, 960, PAGE_SIZE);
    g_ll_made   = 0;
    g_ll_beside = ll_shared_across_the_end;
    s64 cut = beside ? ll_counted_detach(p, va, 1200 * PAGE_SIZE) : 0;
    const bool across = beside && g_ll_made == (s64)(va + 1024 * PAGE_SIZE);
    const bool out = beside && !mmu_user_pte_admits(p->as, va, false, false) && !mmu_user_pte_admits(p->as, (u64)own, false, false);
    s64 alone = beside ? sys_burrow_detach_for_proc(p, (u64)own, 960 * PAGE_SIZE) : -1;
    const u32 paid = p->as->page_count, budget = p->as->page_budget;
    p->as->page_budget = paid;
    u32 there = 0;
    for (u32 i = 0; beside && i < 64; i++) there += ll_access(p, va + i * PAGE_SIZE, false);
    p->as->page_budget = budget;
    const bool same = p->as->page_count == paid;
    struct Vma *v = across ? vma_lookup(p, (u64)g_ll_made) : NULL;
    if (v) v->flags &= ~VMA_FLAG_SHARED_IN;
    s64 whole = va ? ll_counted_detach(p, va, 1600 * PAGE_SIZE) : -1;
    const bool none = !p->as->vmas && p->as->shared_map_pages == 0 && p->as->page_count == 0;
    ll_space_free(p);
    TEST_ASSERT(across && out, "fixture: a waterhole and 960 pages beside it, whose leaves went ahead of a refusal");
    TEST_EXPECT_EQ(cut, (s64)-1, "the unmap is refused");
    TEST_EXPECT_EQ(alone, 0, "then the memory beside it goes");
    TEST_EXPECT_EQ(there, 64u, "and every page of the waterhole can be read, with no memory to be had");
    TEST_ASSERT(same, "none was taken");
    TEST_ASSERT(whole == 0 && none, "control: with nothing across it, the range goes, and all that it cost");
}

static struct AddrSpace *g_ll_child;
static bool g_ll_still_leaves;
static void ll_fork_at_a_gap(u64 at) {
    if (at || g_ll_did) return;
    g_ll_did   = true;
    g_ll_child = addrspace_clone(g_ll_p->as, true);
    g_ll_still_leaves = g_ll_p->as->leaving && g_ll_p->as->leaving->leaving;
}
static void ll_map_at_a_gap(u64 at) {
    if (at || g_ll_did) return;
    g_ll_did  = true;
    g_ll_made = sys_burrow_attach_lazy_for_proc(g_ll_p, 300 * PAGE_SIZE);
}

// While an unmap gives back what it took, a fork must not copy it: no mapping of the child
// names it. And no copy runs beside that, for the space stands still: the fork gives back
// what is left first.
void test_long_loops_beside_what_leaves(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 va = sys_burrow_attach_lazy_for_proc(p, 1600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 1600, PAGE_SIZE);
    g_ll_child  = NULL;
    g_ll_beside = ll_fork_at_a_gap;
    g_ll_still_leaves = true;
    s64 one = ok ? ll_counted_detach(p, (u64)va + 200 * PAGE_SIZE, 600 * PAGE_SIZE) : -1;
    const u32 gaps = g_ll_gaps;
    struct Vma *cv = g_ll_child ? vma_lookup_in(g_ll_child, (u64)va) : NULL;
    const u32 copied = cv && cv->burrow ? burrow_lazy_resident_count(cv->burrow) : 0;
    if (g_ll_child) addrspace_unref(g_ll_child);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && one == 0 && cv, "fixture: a fork while 600 of 1600 pages leave");
    TEST_EXPECT_EQ(copied, 1000u, "the child has the pages it maps and no other");
    TEST_ASSERT(!g_ll_still_leaves, "the fork gave the rest back before it copied");
    TEST_EXPECT_EQ(gaps, 3u, "and the unmap found it done");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// Nor may a mapping made there grow over the slots of what leaves. No fork has been here:
// a mapping that one has marked grows over nothing.
void test_long_loops_mapped_where_it_leaves(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    s64 va = sys_burrow_attach_lazy_for_proc(p, 1600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 1600, PAGE_SIZE);
    const u64 cut = (u64)va + 1000 * PAGE_SIZE;
    g_ll_made   = 0;
    g_ll_beside = ll_map_at_a_gap;
    s64 rc = ok ? ll_counted_detach(p, cut, 600 * PAGE_SIZE) : -1;
    struct Vma *head = vma_lookup(p, (u64)va), *made = vma_lookup(p, cut);
    const bool apart = head && made && made != head && made->burrow != head->burrow;
    const u32 holds = made && made->burrow ? burrow_lazy_resident_count(made->burrow) : 1;
    const bool gone  = sys_burrow_detach_for_proc(p, cut, 300 * PAGE_SIZE) == 0;
    const bool again = gone && sys_burrow_attach_lazy_for_proc(p, 300 * PAGE_SIZE) == (s64)cut;
    const bool one   = again && vma_lookup(p, cut) == vma_lookup(p, (u64)va);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok && rc == 0 && g_ll_made == (s64)cut, "fixture: a mapping where 600 pages are leaving");
    TEST_ASSERT(apart && holds == 0, "it is one of its own, and empty");
    TEST_ASSERT(one, "control: with nothing leaving, the mapping below it grows");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

static u32 g_ll_gaps_then;
static void ll_dying_fork_at_a_gap(u64 at) {
    if (at || g_ll_did) return;
    g_ll_did = true;
    __atomic_store_n(&g_ll_p->group_exit_msg, "killed", __ATOMIC_RELEASE);
    g_ll_child     = addrspace_clone(g_ll_p->as, true);
    g_ll_gaps_then = g_ll_gaps;
    ll_live_on(g_ll_p);
}
static void ll_dying_fork_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 paid = ll_data(self);
    s64 va = sys_burrow_attach_lazy_for_proc(self, 1600 * PAGE_SIZE);
    g_ll[0] = va > 0 && ll_touch(self, (u64)va, 1600, PAGE_SIZE) && ll_data(self) >= paid + 1600u;
    g_ll_beside = ll_dying_fork_at_a_gap;
    g_ll[1] = g_ll[0] && ll_counted_detach(self, (u64)va, 1600 * PAGE_SIZE) == 0 && g_ll_did;
    g_ll[2] = !g_ll_child;
    g_ll[3] = ll_data(self) == paid;
    if (g_ll_child) addrspace_unref(g_ll_child);
    exits("ok");
}

// Others may unmap for as long as they like, so the fork of a thread that is to die does
// not wait until nothing is leaving. The unmap itself gives all of it back.
void test_long_loops_dying_fork(void) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    g_ll_child     = NULL;
    g_ll_gaps_then = 0;
    int pid = rfork(RFPROC, ll_dying_fork_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    TEST_ASSERT(got == pid && st == 0 && g_ll[0] && g_ll[1], "fixture: a fork while 1600 pages leave");
    TEST_ASSERT(g_ll[2], "a thread that is to die makes no copy");
    TEST_EXPECT_EQ(g_ll_gaps_then, 2u, "it waited for one piece of 256, and 1088 more were leaving");
    TEST_ASSERT(g_ll[3], "and the unmap gave every page back");
}

// Nor does a long unmap of such a thread wait: it takes nothing.
static u64 g_ll_second;
static void ll_dying_unmap_at_a_gap(u64 at) {
    if (at || g_ll_did) return;
    g_ll_did = true;
    __atomic_store_n(&g_ll_p->group_exit_msg, "killed", __ATOMIC_RELEASE);
    g_ll_made      = burrow_detach_range(g_ll_p, g_ll_second, 600 * PAGE_SIZE);   // the call says -1 for each refusal
    g_ll_gaps_then = g_ll_gaps;
    ll_live_on(g_ll_p);
}
static void ll_dying_unmap_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    const u32 paid = ll_data(self);
    s64 va = sys_burrow_attach_lazy_for_proc(self, 1600 * PAGE_SIZE);
    g_ll[0] = va > 0 && ll_touch(self, (u64)va, 1600, PAGE_SIZE) &&
              sys_burrow_reserve_for_proc(self, PAGE_SIZE, BURROW_PROT_READ, 0) > 0;    // no merge
    g_ll_second = ll_many(self, 600);
    const u32 maps = self->as->vma_count;
    g_ll_beside = ll_dying_unmap_at_a_gap;
    g_ll[1] = g_ll[0] && g_ll_second && ll_counted_detach(self, (u64)va, 1600 * PAGE_SIZE) == 0 && g_ll_did;
    g_ll[2] = self->as->vma_count == maps - 1u;
    g_ll[3] = ll_data(self) == paid;
    g_ll[4] = sys_burrow_detach_for_proc(self, g_ll_second, 600 * PAGE_SIZE) == 0 &&
              self->as->vma_count == maps - 601u;
    exits("ok");
}
void test_long_loops_dying_unmap(void) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    g_ll_gaps_then = 0;
    int pid = rfork(RFPROC, ll_dying_unmap_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    TEST_ASSERT(got == pid && st == 0 && g_ll[0] && g_ll[1], "fixture: an unmap of 600 mappings while 1600 pages leave");
    TEST_EXPECT_EQ(g_ll_made, -(s64)T_E_IO, "a thread that is to die is told so");
    TEST_EXPECT_EQ(g_ll_gaps_then, 2u, "after one piece of what was leaving");
    TEST_ASSERT(g_ll[2], "and every one of the 600 is there");
    TEST_ASSERT(g_ll[3], "the first unmap gave every page back");
    TEST_ASSERT(g_ll[4], "control: one that is not to die unmaps them");
}

// The wait for another's unmap is as long as that is, so the leaves go after it: what is
// touched meanwhile is not left for the one hold.
static u64 g_ll_late;
static u32 g_ll_in_the_hold;
static void ll_touch_and_unmap_at_a_gap(u64 at) {
    if (at == 0 && !g_ll_did) {
        g_ll_did  = true;
        g_ll_made = sys_burrow_detach_for_proc(g_ll_p, g_ll_late, 600 * PAGE_SIZE);
        return;
    }
    if (!vma_lookup(g_ll_p, g_ll_late)) return;     // the second's hold has taken it
    if (at == 0) (void)ll_touch(g_ll_p, g_ll_late, 600, PAGE_SIZE);
    g_ll_in_the_hold = 0;
    for (u32 i = 0; i < 600; i++)
        g_ll_in_the_hold += mmu_user_pte_admits(g_ll_p->as, g_ll_late + i * PAGE_SIZE, false, false);
}
void test_long_loops_leaves_go_last(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 va = sys_burrow_attach_lazy_for_proc(p, 1600 * PAGE_SIZE);
    s64 apart = sys_burrow_reserve_for_proc(p, PAGE_SIZE, BURROW_PROT_READ, 0);     // no merge
    s64 late = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = va > 0 && apart > 0 && late > 0 && ll_touch(p, (u64)va, 1600, PAGE_SIZE) &&
              ll_touch(p, (u64)late, 600, PAGE_SIZE);
    g_ll_late        = (u64)late;
    g_ll_in_the_hold = ~0u;
    g_ll_made        = -1;
    g_ll_beside      = ll_touch_and_unmap_at_a_gap;
    s64 rc = ok ? ll_counted_detach(p, (u64)va, 1600 * PAGE_SIZE) : -1;
    ll_space_free(p);
    TEST_ASSERT(ok && rc == 0 && g_ll_made == 0, "fixture: 600 pages are unmapped while 1600 leave, and touched meanwhile");
    TEST_ASSERT(g_ll_in_the_hold <= SCHED_LOOP_STRIDE, "the second's hold finds at most a piece of leaves");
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

// A sibling cuts a hole into the range while its leaves go: the call's one hold refuses
// it, and no part of the range has changed.
static void ll_hole_beside(struct AddrSpace *as, u64 at) {
    (void)as; (void)at;
    if (g_ll_did) return;
    g_ll_did  = true;
    g_ll_made = sys_burrow_detach_for_proc(g_ll_writes, g_ll_first + 300 * PAGE_SIZE, PAGE_SIZE);
}
void test_long_loops_protect_refused_late(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 600, PAGE_SIZE);
    g_ll_writes = p;
    g_ll_first  = (u64)va;
    g_ll_did    = false;
    g_ll_made   = -1;
    burrow_piece_pause_hook_for_test(ll_hole_beside);
    s64 rc = ok ? sys_burrow_protect_for_proc(p, (u64)va, 600 * PAGE_SIZE, BURROW_PROT_READ, 0) : 0;
    burrow_piece_pause_hook_for_test(NULL);
    struct Vma *lo = vma_lookup(p, (u64)va), *hi = vma_lookup(p, (u64)va + 599 * PAGE_SIZE);
    const bool as_it_was = lo && hi && lo->prot == VMA_PROT_RW && hi->prot == VMA_PROT_RW;
    ll_space_free(p);
    TEST_ASSERT(ok && g_ll_made == 0, "fixture: a hole while the leaves of 600 pages go");
    TEST_ASSERT(rc < 0, "the call is refused");
    TEST_ASSERT(as_it_was, "and both ends are as they were");
}

static s64 ll_fork(struct Proc *p, u64 va, u64 length) {
    (void)va; (void)length;
    g_ll_child = addrspace_clone(p->as, true);
    return g_ll_child ? 0 : -1;
}

// Between two pieces of a copy: what is copied has no leaf, what is not has its own, and no
// mapping is flagged.
static u64 g_ll_piece;                                      // bytes a piece passes
static void ll_look_at_the_copy(struct AddrSpace *as) {
    const u64 upto = g_ll_lo + ++g_ll_pauses * g_ll_piece;
    for (u64 va = g_ll_lo; va < g_ll_hi; va += PAGE_SIZE)
        if (mmu_user_pte_admits(as, va, true, false) != (va >= upto)) g_ll_clean = false;
    if (vma_lookup_in(as, g_ll_lo)->flags & VMA_FLAG_COW) g_ll_clean = false;
}
static s64 ll_looked_at_fork(struct Proc *p, u64 va, u64 length, u64 piece) {
    g_ll_lo     = va;
    g_ll_hi     = va + length;
    g_ll_piece  = piece;
    g_ll_pauses = 0;
    g_ll_clean  = true;
    addrspace_copy_hook_for_test(ll_look_at_the_copy);
    s64 rc = ll_fork(p, 0, 0);
    addrspace_copy_hook_for_test(NULL);
    return rc;
}

// A fork copies in pieces, and each takes the parent's leaves of its own pages. Their
// tables stay for the parent to put them back.
void test_long_loops_fork_pieces(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 live = burrow_total_created() - burrow_total_destroyed();
    const u64 piece = SCHED_LOOP_STRIDE * PAGE_SIZE;
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 200, PAGE_SIZE);
    s64 few = ok ? ll_looked_at_fork(p, (u64)va, 200 * PAGE_SIZE, piece) : -1;
    const u32 for_few = g_ll_pauses;
    if (few == 0) addrspace_unref(g_ll_child);
    ll_space_free(p);

    p  = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    ok = ok && va > 0 && ll_touch(p, (u64)va, 600, PAGE_SIZE);
    const u32 tables = p->as->pgtable_pages, paid = ll_data(p);
    s64 rc = ok ? ll_looked_at_fork(p, (u64)va, 600 * PAGE_SIZE, piece) : -1;
    const u32 pauses = g_ll_pauses, tables_then = p->as->pgtable_pages;
    const bool clean = g_ll_clean;
    bool leaf = false;
    for (u32 i = 0; i < 600; i++) leaf |= mmu_user_pte_admits(p->as, (u64)va + i * PAGE_SIZE, false, false);
    const bool flagged = vma_lookup(p, (u64)va)->flags & VMA_FLAG_COW;
    struct Vma *cv = rc == 0 ? vma_lookup_in(g_ll_child, (u64)va) : NULL;
    const u32 copied = cv && cv->burrow ? burrow_lazy_resident_count(cv->burrow) : 0;
    const u32 child_pays = rc == 0 ? g_ll_child->page_count : 0;
    if (rc == 0) addrspace_unref(g_ll_child);
    ll_space_free(p);
    TEST_ASSERT(ok && few == 0 && for_few == 0, "control: a space of 200 pages is copied in one hold");
    TEST_EXPECT_EQ(rc, 0, "600 pages are forked");
    TEST_EXPECT_EQ(pauses, 2u, "in three pieces");
    TEST_ASSERT(clean, "a piece takes the leaves of its own pages, and flags nothing");
    TEST_ASSERT(!leaf && flagged, "at the end the parent has no leaf, and its mapping is copy-on-write");
    TEST_EXPECT_EQ(tables_then, tables, "but the tables they were in");
    TEST_EXPECT_EQ(copied, 600u, "and the child has every page");
    TEST_EXPECT_EQ(child_pays, paid, "and pays what the parent does");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// Pages far apart: each costs the child a node of its own, which is as long as a page. The
// tables that stay have no leaf, and whoever clears them reads a line and not the table.
void test_long_loops_fork_of_far_pages(void) {
    const u64 stride = 512 * PAGE_SIZE;
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * stride);
    bool ok = va > 0 && ll_touch(p, (u64)va, 600, stride);
    const u32 paid = ll_data(p);
    s64 rc = ok ? ll_looked_at_fork(p, (u64)va, PAGE_SIZE, PAGE_SIZE) : -1;
    const u32 pauses = g_ll_pauses, child_pays = rc == 0 ? g_ll_child->page_count : 0;
    struct Vma *cv = rc == 0 ? vma_lookup_in(g_ll_child, (u64)va) : NULL;
    const u32 copied = cv && cv->burrow ? burrow_lazy_resident_count(cv->burrow) : 0;
    if (rc == 0) addrspace_unref(g_ll_child);
    long cleared = -1;
    u64 read = mmu_uninstall_pte_calls();
    spin_lock(&p->as->lock);
    struct user_clear keeps = { .tables = 0 };
    if (ok) cleared = mmu_clear_user_range(p->as, (u64)va, (u64)va + 600 * stride, &keeps);
    mmu_clear_end(&keeps);
    spin_unlock(&p->as->lock);
    read = mmu_uninstall_pte_calls() - read;
    ll_space_free(p);
    TEST_ASSERT(ok && rc == 0 && copied == 600, "fixture: 600 pages, each in a table of its own, are forked");
    TEST_EXPECT_EQ(pauses, 4u, "1203 pages and nodes are five pieces");
    TEST_EXPECT_EQ(child_pays, paid, "the child pays for its nodes too");
    TEST_ASSERT(cleared == 0 && read < 600u * 16u, "the tables have no leaf, and nobody reads them for one");
}

// Another's unmap, asleep between its one hold and its end: at a long unmap's first pause,
// and at the first after that unmap has finished it.
// the first after the fork has finished that for it.
#define LL_ASLEEP 6u
static struct vma_gone g_ll_asleep[LL_ASLEEP];
static u64             g_ll_asleep_at[LL_ASLEEP];
static u32             g_ll_nasleep, g_ll_asleep_max;
static size_t          g_ll_asleep_pages;
static void ll_sleep_beside(struct AddrSpace *as, u64 at) {
    if (at == 0) return;                                // a piece of another's
    g_ll_pauses++;
    if (g_ll_nasleep == g_ll_asleep_max || (g_ll_nasleep > 0 && g_ll_asleep[g_ll_nasleep - 1].leaving)) return;
    spin_lock(&as->lock);
    if (vma_unmap_in(as, true, NULL, g_ll_asleep_at[g_ll_nasleep], g_ll_asleep_pages * PAGE_SIZE,
                     &g_ll_asleep[g_ll_nasleep]) != 0 || !g_ll_asleep[g_ll_nasleep].leaving)
        g_ll_clean = false;
    spin_unlock(&as->lock);
    g_ll_nasleep++;
}

// `n` ranges of `pages` touched pages, apart so that none merges, for the sibling to take.
static bool ll_asleep_make(struct Proc *p, u32 n, size_t pages) {
    bool ok = true;
    for (u32 i = 0; i < n && ok; i++) {
        s64 apart = sys_burrow_reserve_for_proc(p, PAGE_SIZE, BURROW_PROT_READ, 0);
        s64 other = sys_burrow_attach_lazy_for_proc(p, pages * PAGE_SIZE);
        ok = apart > 0 && other > 0 && ll_touch(p, (u64)other, pages, PAGE_SIZE);
        g_ll_asleep_at[i] = (u64)other;
        g_ll_asleep[i]    = (struct vma_gone){ 0 };
    }
    g_ll_nasleep = g_ll_pauses = 0;
    g_ll_asleep_max   = n;
    g_ll_asleep_pages = pages;
    g_ll_clean        = true;
    return ok;
}

// 600 mappings that nobody touched: to pass over them takes pauses, each time. A sibling that
// unmaps at each look has a long unmap look four times and no more, and what it took last is
// given back too.
void test_long_loops_unmap_looks_four_times(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u64 va = ll_many(p, 600);
    bool ok = va && ll_asleep_make(p, LL_ASLEEP, 300);
    burrow_piece_pause_hook_for_test(ll_sleep_beside);
    s64 rc = ok ? burrow_detach_range(p, va, 600 * PAGE_SIZE) : -1;
    burrow_piece_pause_hook_for_test(NULL);
    const u32 asleep = g_ll_nasleep;
    const bool finished = asleep > 0 && !g_ll_asleep[asleep - 1].leaving;
    for (u32 i = 0; i < asleep; i++) burrow_gone_end(p->as, &g_ll_asleep[i]);
    ll_space_free(p);
    TEST_ASSERT(ok && rc == 0 && g_ll_clean, "fixture: 600 mappings are unmapped beside a sibling that unmaps");
    TEST_EXPECT_EQ(asleep, 4u, "which gets a turn at each of four looks");
    TEST_ASSERT(finished, "and the long unmap gives back what it took at the last");
}

// What the hold after the last pause reads and gives back, for `gibs` GiB with a touched
// page at the end of each and untouched memory between: the page is lent, so its table stays
// for that hold.
static u64 g_ll_reads, g_ll_read_in_hold;
static u32 g_ll_tables, g_ll_tables_in_hold;
static void ll_reads_beside(struct AddrSpace *as, u64 at) {
    const u64 now = mmu_uninstall_pte_calls();
    const u32 tables = __atomic_load_n(&as->pgtable_pages, __ATOMIC_RELAXED);
    if (at == 0 && g_ll_pauses > 0 && g_ll_read_in_hold == 0) {     // the first gap: the hold is over
        g_ll_read_in_hold   = now - g_ll_reads;
        g_ll_tables_in_hold = g_ll_tables - tables;
    }
    if (at) g_ll_pauses++;
    g_ll_reads  = now;
    g_ll_tables = tables;
}
// A file mapped in front of them: its last drop may sleep, so the tables are back by then.
static struct AddrSpace *g_ll_closed_in;
static u32 g_ll_tables_at_close;
static int ll_close_beside_tables(struct Spoor *c) {
    (void)c;
    g_ll_tables_at_close = __atomic_load_n(&g_ll_closed_in->pgtable_pages, __ATOMIC_RELAXED);
    return 0;
}
static struct Dev g_ll_counting_dev = { .dc = '?', .name = "counts tables when it is closed", .close = ll_close_beside_tables };
static bool ll_map_counting_file(struct Proc *p, u64 va) {
    struct Spoor *c = spoor_alloc(&g_ll_counting_dev);
    struct Burrow *b = c ? image_lookup_or_create(c, 0, PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, p->as, true) : NULL;
    if (!b) { if (c) spoor_clunk(c); return false; }
    g_ll_closed_in = p->as;
    spin_lock(&p->as->lock);
    const bool ok = burrow_map(p, b, va, PAGE_SIZE, VMA_PROT_READ) == 0;
    spin_unlock(&p->as->lock);
    burrow_unref(b);
    g_ll_tables_at_close = ~0u;
    return ok;
}
static const char *ll_sparse(struct Proc *p) {
    const u64 gib = 1ull << 30;
    const u32 gibs = 300;
    const u32 tables = p->as->pgtable_pages;
    s64 va = sys_burrow_reserve_for_proc(p, gibs * gib, BURROW_PROT_READ, 30);
    if (va <= 0 || burrow_detach_range(p, (u64)va, gibs * gib) != 0) return "fixture: 300 GiB of the window";
    struct Burrow *server = burrow_create_anon(PAGE_SIZE, true);
    bool ok = server != NULL && ll_map_counting_file(p, (u64)va);
    for (u32 i = 0; ok && i < gibs; i++) {
        const u64 at = (u64)va + i * gib, last = at + gib - PAGE_SIZE;
        const u64 free = i ? at : at + PAGE_SIZE;                   // past the file
        struct Burrow *between = burrow_create_anon_lazy(last - free);
        spin_lock(&p->as->lock);
        ok = between && burrow_map(p, between, free, last - free, VMA_PROT_RW) == 0 &&
             burrow_share_into(p, server, last, VMA_PROT_RW) == 0;
        spin_unlock(&p->as->lock);
        burrow_unref(between);
        ok = ok && ll_touch(p, last, 1, PAGE_SIZE);
    }
    g_ll_pauses = 0;
    g_ll_read_in_hold = g_ll_tables_in_hold = 0;
    s64 rc = -1;
    if (ok) {
        burrow_piece_pause_hook_for_test(ll_reads_beside);
        rc = burrow_detach_range(p, (u64)va, gibs * gib);
        burrow_piece_pause_hook_for_test(NULL);
    }
    burrow_unref(server);
    if (!ok || rc != 0 || g_ll_pauses == 0)           return "fixture: a page touched in each of 300 GiB";
    if (g_ll_read_in_hold == 0)                       return "control: the hold reads something";
    if (g_ll_read_in_hold > 2ull * gibs * 24u)        return "a line of each table, and not the table";
    // 64 leaf tables, and what they empty above them. A number, so that it does not follow the
    // kernel's constant: all of the 300 GiB are 601.
    if (g_ll_tables_in_hold > 200u)                   return "few tables go back in the hold";
    if (p->as->pgtable_pages != tables)               return "and all of them before the call returns";
    if (g_ll_tables_at_close != tables)               return "and before the file is closed";
    return NULL;
}
void test_long_loops_hold_reads_lines(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    const char *err = ll_sparse(p);
    ll_space_free(p);
    TEST_ASSERT(err == NULL, err);
}

// Mappings that hold nothing are copied too, and the walk at the end goes over them again.
static void ll_count_a_piece(struct AddrSpace *as) { (void)as; g_ll_pauses++; }
void test_long_loops_fork_of_many_mappings(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    const u64 va = ll_many(p, 600);
    g_ll_pauses = 0;
    addrspace_copy_hook_for_test(ll_count_a_piece);
    s64 rc = va ? ll_fork(p, 0, 0) : -1;
    addrspace_copy_hook_for_test(NULL);
    const u32 pauses = g_ll_pauses, maps = rc == 0 ? g_ll_child->vma_count : 0;
    bool flagged = rc == 0;
    for (u32 i = 0; i < 600; i++) flagged = flagged && (vma_lookup(p, va + i * PAGE_SIZE)->flags & VMA_FLAG_COW);
    if (rc == 0) addrspace_unref(g_ll_child);
    ll_space_free(p);
    TEST_ASSERT(va && rc == 0, "fixture: 600 mappings that nobody touched are forked");
    TEST_EXPECT_EQ(pauses, 4u, "600 to copy and 600 to flag are five pieces");
    TEST_ASSERT(maps == 600 && flagged, "the child has them all, and each is copy-on-write");
}

// Images go from the cache in one call, and one of a page does not offer the CPU itself.
static bool ll_same_bytes(struct Spoor *c) { (void)c; return true; }
static struct Dev g_ll_image_dev = { .dc = 'L', .name = "files", .content_versioned = ll_same_bytes };
static u64 g_ll_images[2] = { 1, 100 };                     // how many, and the device's number
static void *ll_images(u32 n) {
    bool ok = true;
    for (u32 i = 0; ok && i < n; i++) {
        struct Spoor *c = spoor_alloc(&g_ll_image_dev);
        if (c) { c->devno = n; c->qid.path = 0xE7000000u + i; c->qid.type = QTFILE; }
        struct Burrow *b = c ? image_lookup_or_create(c, 0, PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false) : NULL;
        if (c && !b) spoor_clunk(c);
        if (b) burrow_unref(b);
        ok = b != NULL;
    }
    return ok ? &g_ll_images[n > 1] : NULL;
}
static void ll_images_go(void *n) { (void)image_cache_reclaim_dev('L', *(const u64 *)n); }

// Live images on the stack of the dead, as an unmap leaves them that only the cache still
// holds: each drop may free a whole one, so an offer comes between two.
static struct Burrow *g_ll_chain[2];                        // the head of each chain
static void *ll_image_chain(u32 n) {
    void *made = ll_images(n);
    struct Burrow *head = NULL;
    for (u32 i = 0; made && i < n; i++) {
        struct Spoor *c = spoor_alloc(&g_ll_image_dev);
        if (!c) return NULL;
        c->devno = n; c->qid.path = 0xE7000000u + i; c->qid.type = QTFILE;
        struct Burrow *b = image_lookup_or_create(c, 0, PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
        if (!b) { spoor_clunk(c); return NULL; }
        b->deferred_free_next = head;
        head = b;
    }
    g_ll_chain[n > 1] = head;
    return made ? &g_ll_chain[n > 1] : NULL;
}
static void ll_chain_goes(void *head) { burrow_free_deferred(*(struct Burrow **)head); }
void test_long_loops_images_let_go_one_by_one(void) {
    image_cache_evict_idle_for_test();
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    const char *err = ll_judge_end(&(struct ll_end){ ll_image_chain, ll_chain_goes, 1, 100 });
    image_cache_evict_idle_for_test();
    TEST_ASSERT(err == NULL, err);
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "each of them has gone");
}
void test_long_loops_images_let_go(void) {
    image_cache_evict_idle_for_test();
    const int live = image_cache_live_count_for_test();
    const char *err = ll_judge_end(&(struct ll_end){ ll_images, ll_images_go, 1, 100 });
    TEST_ASSERT(err == NULL, err);
    TEST_EXPECT_EQ(image_cache_live_count_for_test(), live, "all of them went");
}

// An unmap that looks again, for something was taken while its leaves went, pays for the
// leaves that are there and not for the pages: here none, so no other can come between.
void test_long_loops_unmap_looks_again(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    s64 va = sys_burrow_attach_lazy_for_proc(p, 1600 * PAGE_SIZE);
    bool ok = va > 0 && ll_touch(p, (u64)va, 1600, PAGE_SIZE) && ll_asleep_make(p, 2, 600);
    burrow_piece_pause_hook_for_test(ll_sleep_beside);
    s64 rc = ok ? burrow_detach_range(p, (u64)va, 1600 * PAGE_SIZE) : -1;
    burrow_piece_pause_hook_for_test(NULL);
    const u32 pauses = g_ll_pauses, asleep = g_ll_nasleep;
    const bool finished = !g_ll_asleep[0].leaving, gone = !vma_lookup(p, (u64)va);
    for (u32 i = 0; i < asleep; i++) burrow_gone_end(p->as, &g_ll_asleep[i]);
    ll_space_free(p);
    TEST_ASSERT(ok && rc == 0 && gone && g_ll_clean && asleep > 0, "fixture: an unmap of 600 pages sleeps while 1600 are unmapped");
    TEST_ASSERT(finished, "the longer unmap gives back what that had taken");
    TEST_ASSERT(pauses <= 1600u / SCHED_LOOP_STRIDE, "and goes through its leaves once");
    TEST_EXPECT_EQ(asleep, 1u, "so nothing else is taken meanwhile");
}

static bool g_ll_close_served, g_ll_close_body;
static int ll_dev_close(struct Spoor *c) {
    (void)c;
    g_ll_close_served = !irqs_masked();
    g_ll_close_body   = current_thread()->in_syscall != 0;
    return 0;
}
static struct Dev g_ll_closing_dev = { .dc = '?', .name = "says how it is closed", .close = ll_dev_close };

// The last closes of a Proc that dies on its way back to EL0, where interrupts are masked,
// serve them all the same, and are a syscall body for the preemption: those of its handles
// and those of its namespace. Both are as they were when they end.
void test_long_loops_exit_close(void) {
    struct Thread *t = current_thread();
    bool ok = true, served = true, body = true, back = true;
    for (u32 i = 0; i < 4; i++) {
        const bool masked = i & 1, mounts = i & 2;
        struct Proc *p = proc_alloc();
        struct Spoor *c = spoor_alloc(&g_ll_closing_dev);
        ok = ok && p && c;
        if (ok && mounts) {
            p->territory = territory_alloc();
            ok = p->territory != NULL;
            if (ok) p->territory->root_spoor = c;
        } else if (ok) {
            ok = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, c) >= 0;
        }
        g_ll_close_served = g_ll_close_body = false;
        const u8 marker = t->in_syscall;
        if (ok) {
            if (masked) irq_mask_local();
            if (mounts) proc_release_territory_at_exit_for_test(p);
            else        proc_close_handles_at_exit_for_test(p);
            back = back && irqs_masked() == masked && t->in_syscall == marker;
            if (masked) irq_unmask_local();
        }
        served = served && g_ll_close_served;
        body   = body && g_ll_close_body;
        if (p) ll_space_free(p);
    }
    TEST_ASSERT(ok, "fixture: a Proc that holds a file, by a handle and by its namespace");
    TEST_ASSERT(served, "interrupts are served while it closes");
    TEST_ASSERT(body, "and no switch comes but its own");
    TEST_ASSERT(back, "then all is as it was");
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
    const u32 pauses = g_ll_pauses, gaps = g_ll_gaps, after = p->as->page_count - p->as->pgtable_pages;
    struct Vma *v = vma_lookup(p, (u64)va);
    struct page *pg = v && v->burrow && v->burrow->type == BURROW_TYPE_ANON_LAZY
                    ? burrow_lazy_slot_for_test(v->burrow, 599) : NULL;
    const u8 last = pg ? ((const u8 *)pa_to_kva(page_to_pa(pg)))[PAGE_SIZE - 1] : 0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(ok, "fixture: a file, and 600 touched pages to map it over");
    TEST_EXPECT_EQ(at, va, "it is mapped there");
    TEST_ASSERT(pauses == 2 + 4 && gaps == 3, "what was there went in pieces, and the copy's leaves come so, counted first");
    TEST_EXPECT_EQ((u32)last, 0x5Au, "the file's bytes are there");
    TEST_EXPECT_EQ(after, before, "and are all that is paid for");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// The copy has its page tables from the call on, one of a page and one of three pieces: a
// loader's first store into a library's data asks for nothing. Short of one it is not made.
struct ll_copied { struct Proc *p; u64 length; };
static s64 ll_copied_call(void *arg) {
    const struct ll_copied *m = arg;
    return ll_map_file_fixed(m->p, EXEC_USER_BURROW_BASE, m->length);
}
static void ll_copied_undo(void *arg, u64 va) {
    const struct ll_copied *m = arg;
    (void)sys_burrow_detach_for_proc(m->p, va, m->length);
}
// While what was there goes, a sibling unmaps what has come.
static void ll_unmaps_the_new(u64 at) {
    if (at || g_ll_did) return;
    g_ll_did  = true;
    g_ll_made = sys_burrow_detach_for_proc(g_ll_p, g_ll_lo, g_ll_hi - g_ll_lo);
}
// A sibling makes one page of the copy read-only, as soon as it is there or between two pieces
// of what its leaves cost, and may take the last room with that.
static struct Burrow *g_ll_was;
static bool g_ll_early, g_ll_short, g_ll_many;
static u32  g_ll_maps, g_ll_most;                    // the most that went between two gaps since the cut
static void ll_cuts_the_new(u64 at) {
    const struct Vma *v = vma_lookup(g_ll_p, g_ll_lo);
    const u32 maps = g_ll_p->as->vma_count;
    if (g_ll_did && g_ll_maps > maps + g_ll_most) g_ll_most = g_ll_maps - maps;
    g_ll_maps = maps;
    if (g_ll_did || !v || v->burrow == g_ll_was || (at == 0) != g_ll_early) return;
    g_ll_did  = true;
    g_ll_made = burrow_protect(g_ll_p, g_ll_lo + 300 * PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ, false);
    for (u32 i = 0; g_ll_many && i < 600 && g_ll_made == 0; i += 2)
        g_ll_made = burrow_protect(g_ll_p, g_ll_lo + i * PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ, false);
    g_ll_gaps = 0;                       // ll_count_pause goes on from here
    g_ll_maps = g_ll_p->as->vma_count;
    if (g_ll_short) g_ll_p->as->page_budget = g_ll_p->as->page_count;
}
static const char *ll_copy_cut(struct Proc *p, u32 how) {
    struct AddrSpace *as = p->as;
    const u32 paid = as->page_count, budget = as->page_budget;
    const u64 length = 600 * PAGE_SIZE;
    const s64 va = sys_burrow_attach_lazy_for_proc(p, length);
    if (va <= 0 || !ll_touch(p, (u64)va, 600, PAGE_SIZE)) return "fixture: 600 touched pages";
    g_ll_was    = vma_lookup(p, (u64)va)->burrow;
    g_ll_early  = how == 0;
    g_ll_short  = how >= 2;
    g_ll_many   = how == 3;
    g_ll_most   = 0;
    g_ll_beside = ll_cuts_the_new;
    const s64 at = ll_counted(ll_map_file_fixed, p, (u64)va, length);
    as->page_budget = budget;
    if (!g_ll_did || g_ll_made != 0) return "(premise) a sibling cuts the copy";
    if (g_ll_short) return at != -(s64)T_E_NOMEM ? "short of its tables it is refused"
                         : as->vmas || as->page_count != paid ? "and goes in all of its pieces"
                         : g_ll_many && (g_ll_most != SCHED_LOOP_STRIDE || g_ll_gaps > 20) ? "256 of them a hold" : NULL;
    if (at != va) return "it is mapped";
    for (u32 i = 0; i < 600; i++)
        if (mmu_user_pte_admits(as, (u64)va + i * PAGE_SIZE, true, false) != (i != 300))
            return "each page that may be written to has its leaf";
    return sys_burrow_detach_for_proc(p, (u64)va, length) || as->page_count != paid ? "and all goes" : NULL;
}
void test_long_loops_file_copy_has_its_leaves(void) {
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    struct Proc *p = ll_borrower();
    TEST_ASSERT(p != NULL, "a user's Proc");
    p->territory = territory_alloc();
    struct Spoor *f = spoor_alloc(&g_ll_dev);
    const char *of[2] = { "(premise) a file", "(premise) a file" };
    g_ll_size = LL_DATA + 600 * (s64)PAGE_SIZE;
    g_ll_fd   = p->territory && f ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, f) : -1;
    for (u32 i = 0; i < 2 && g_ll_fd >= 0; i++) {
        struct ll_copied m = { p, i ? 600 * PAGE_SIZE : PAGE_SIZE };
        of[i] = test_comes_with_its_leaves(p, ll_copied_call, ll_copied_undo, &m, m.length, true);
    }
    const u32 paid = p->as->page_count;
    const s64 va = sys_burrow_attach_lazy_for_proc(p, 600 * PAGE_SIZE);
    const bool ok = g_ll_fd >= 0 && va > 0 && ll_touch(p, (u64)va, 600, PAGE_SIZE);
    g_ll_beside = ll_unmaps_the_new;
    const s64 at = ok ? ll_counted(ll_map_file_fixed, p, (u64)va, 600 * PAGE_SIZE) : -1;
    const bool did = g_ll_did && g_ll_made == 0, none = !p->as->vmas && p->as->page_count == paid;
    const char *cut[4];
    for (u32 i = 0; i < 4; i++) cut[i] = ok && none ? ll_copy_cut(p, i) : NULL;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(!of[0], of[0]);
    TEST_ASSERT(!of[1], of[1]);
    TEST_ASSERT(ok && did, "fixture: a sibling unmaps the copy as soon as it is there");
    TEST_ASSERT(at == va && none, "the call answers as if that had come after it, and nothing is paid for");
    for (u32 i = 0; i < 4; i++) TEST_ASSERT(!cut[i], cut[i]);
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// A device's window has all of its leaves from the call on, so an unmap takes them out in
// pieces, as those of any memory, wherever its driver has placed it. The window itself goes
// whole: its claim is free on return.
void test_long_loops_windows_leaves_go_in_pieces(void) {
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    const u64 length = 600 * PAGE_SIZE;
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    struct KObj_MMIO *regs = kobj_mmio_create(0xF00070000ull, length, NULL);
    struct KObj_DMA *weave = kobj_dma_create_weave(length, NULL);
    struct Burrow *of[2] = { regs ? burrow_create_mmio(regs) : NULL, weave ? burrow_create_dma(weave) : NULL };
    bool made[4] = { false }, clean[4] = { false };
    u32 pauses[4] = { 0 }, gaps[4] = { 0 };
    for (u32 i = 0; i < 4; i++) {
        struct Burrow *b = of[i % 2];
        const u64 va = i < 2 ? EXEC_USER_BURROW_BASE : 0x40000000ull;   // below what the kernel hands out
        if (!b) continue;
        spin_lock(&p->as->lock);
        made[i] = burrow_map(p, b, va, length, VMA_PROT_RW) == 0;
        if (made[i]) made[i] = burrow_fill(p, b, va, length) == 0;
        else         spin_unlock(&p->as->lock);
        made[i] = made[i] && mmu_user_pte_admits(p->as, va + length - PAGE_SIZE, true, false) &&
                  ll_counted_detach(p, va, length) == 0;
        pauses[i] = g_ll_pauses, gaps[i] = g_ll_gaps;
        clean[i]  = g_ll_clean && !p->as->vmas && !mmu_user_pte_admits(p->as, va, true, false) &&
                    !mmu_user_pte_admits(p->as, va + length - PAGE_SIZE, true, false);
    }
    for (u32 i = 0; i < 2; i++) if (of[i]) burrow_unref(of[i]);
    if (regs)  kobj_mmio_unref(regs);
    if (weave) kobj_dma_unref(weave);
    ll_space_free(p);
    for (u32 i = 0; i < 4; i++) {
        TEST_ASSERT(made[i], "fixture: 600 pages of a device, mapped with their leaves and unmapped");
        TEST_EXPECT_EQ(pauses[i], 2u, "two pieces of them go ahead");
        TEST_ASSERT(gaps[i] == 0 && clean[i], "and the window with the rest in one hold");
    }
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// The thread is found to be dying when the file has been copied and the leaves of what was
// there go: the copy is given back, and what was there stays.
static void ll_die_beside(struct AddrSpace *as, u64 at) {
    (void)as; (void)at;
    g_ll_armed = LL_DIE;
    ll_fire();
}
static void ll_dying_file_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    struct Spoor *f = spoor_alloc(&g_ll_dev);
    g_ll_size  = LL_DATA + 600 * (s64)PAGE_SIZE;
    g_ll_armed = LL_NOTHING;
    g_ll_fd    = f ? handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, f) : -1;
    s64 va = sys_burrow_attach_lazy_for_proc(self, 600 * PAGE_SIZE);
    g_ll[0] = g_ll_fd >= 0 && va > 0 && ll_touch(self, (u64)va, 600, PAGE_SIZE);
    if (g_ll[0]) {
        struct Burrow *was = vma_lookup(self, (u64)va)->burrow;
        const u32 paid = ll_data(self);
        burrow_piece_pause_hook_for_test(ll_die_beside);
        g_ll[1] = ll_map_file_fixed(self, (u64)va, 600 * PAGE_SIZE) == -(s64)T_E_IO;
        burrow_piece_pause_hook_for_test(NULL);
        ll_live_on(self);
        struct Vma *v = vma_lookup(self, (u64)va);
        g_ll[2] = v && v->burrow == was && ll_data(self) == paid;
        g_ll[3] = ll_map_file_fixed(self, (u64)va, 600 * PAGE_SIZE) == va;
    }
    exits("ok");
}
void test_long_loops_dying_file_map(void) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    u64 live = burrow_total_created() - burrow_total_destroyed();
    int pid = rfork(RFPROC, ll_dying_file_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    TEST_ASSERT(got == pid && st == 0 && g_ll[0], "fixture: a file, and 600 touched pages to map it over");
    TEST_ASSERT(g_ll[1], "a thread that is to die does not map it");
    TEST_ASSERT(g_ll[2], "what was there is there, and all that is paid for");
    TEST_ASSERT(g_ll[3], "control: one that is not to die does");
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

// The wipe of what comes back: a large block, a session's cache of files with its pages, and an
// image that leaves the cache. The pages of these two are taken off under a lock and freed behind
// it, in steps; and what counts as spare between two of them is there for whoever asks.
static u32  g_ll_spare;
static bool g_ll_had;
static void ll_asks_for_the_spare(void) {
    const u32 full = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(full);
    g_ll_spare = capacity_pool_spare();
    g_ll_had   = capacity_charge(g_ll_spare, false);
    if (g_ll_had) capacity_uncharge(g_ll_spare);
    capacity_pool_unpark_for_test(full);
}
static struct larder *fx_ll_cache(void) {
    static void *slot;
    return test_fixture(&slot, 2 * sizeof(struct larder));
}
static bool ll_cached(struct larder *l, u32 pages) {
    static const u8 byte[1] = { 7 };
    larder_init(l);
    larder_use_pool(l);
    for (u32 i = 0; i < pages; i++) larder_page_install(l, larder_gen_snapshot(l), 9, i, 1, byte, 1);
    return l->page_bufs == pages;
}
static void ll_wiped_block_child(void *arg) {
    (void)arg;
    struct page *few = alloc_pages(6, 0), *many = alloc_pages(10, 0);
    g_ll[0] = few && many && test_beside_start();
    free_pages_in_turns(few, 6);
    g_ll[1] = !test_beside_ran();
    free_pages_in_turns(many, 10);
    g_ll[2] = test_beside_ran();
    exits("ok");
}
static void ll_wiped_cache_child(void *arg) {
    (void)arg;
    const bool few = ll_cached(&fx_ll_cache()[0], 64), many = ll_cached(&fx_ll_cache()[1], 600);
    test_beside_does(ll_asks_for_the_spare);
    g_ll[0] = few && many && test_beside_start();
    phys_wipes_watch_for_test(true);
    larder_destroy(&fx_ll_cache()[0]);
    g_ll[1] = !test_beside_ran();
    larder_destroy(&fx_ll_cache()[1]);
    phys_wipes_watch_for_test(false);
    g_ll[2] = test_beside_ran();
    exits("ok");
}
static bool ll_idle_image(u32 pages) {
    struct Spoor *c = spoor_alloc(&g_ll_image_dev);
    if (!c) return false;
    c->devno = 1000u + pages; c->qid.path = 0xE7000000u; c->qid.type = QTFILE;
    struct Burrow *b = image_lookup_or_create(c, 0, pages * PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    if (!b) { spoor_clunk(c); return false; }
    for (u32 i = 0; i < pages; i++) burrow_file_install_page_for_test(b, i);
    burrow_unref(b);
    return true;
}
static void ll_wiped_image_child(void *arg) {
    (void)arg;
    const bool few = ll_idle_image(64), many = ll_idle_image(600);
    test_beside_does(ll_asks_for_the_spare);
    g_ll[0] = few && many && test_beside_start();
    phys_wipes_watch_for_test(true);
    (void)image_cache_reclaim_dev('L', 1064);
    g_ll[1] = !test_beside_ran();
    (void)image_cache_reclaim_dev('L', 1600);
    phys_wipes_watch_for_test(false);
    g_ll[2] = test_beside_ran();
    exits("ok");
}
static const char *ll_wiped(void (*child)(void *)) {
    for (u32 i = 0; i < 6; i++) g_ll[i] = false;
    int pid = rfork(RFPROC, child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    bool beside = test_beside_end();
    if (!(pid > 0 && got == pid && st == 0 && beside && g_ll[0])) return "fixture: a few pages and many, and a thread beside";
    if (!g_ll[1]) return "control: 64 pages are wiped in one go";
    return g_ll[2] ? NULL : "many let the thread beside run";
}

// An eager attach that is refused when its memory is there already: that is wiped behind the
// space's lock, whichever refusal it was.
static struct Thread *g_ll_tester;
static const char *volatile g_ll_refused;
enum { REFUSED_DYING, REFUSED_NO_GAP, REFUSED_NO_MAPPING, NOT_REFUSED, REFUSALS };
static const char *ll_refused(struct Proc *self, u32 how) {
    struct Proc *p = proc_alloc();
    if (!p) return "fixture: a space";
    p->principal_id = 1000;                                     // the system's own has no limit
    const u64 window = EXEC_USER_BURROW_TOP - EXEC_USER_BURROW_BASE;
    // A mapping of the same kind in every case: the last record of a cache would take its slab's
    // page along, and that is a page wiped under the space's lock. (A lazy one has another cache.)
    const bool mapped = sys_burrow_attach_for_proc(p, PAGE_SIZE) > 0 &&
        (how != REFUSED_NO_GAP || sys_burrow_attach_lazy_for_proc(p, window - PAGE_SIZE) > 0);
    const u32 paid = p->as->page_count, maps = p->as->vma_count;
    if (how == REFUSED_DYING) {                                 // somebody's fork copies the space, and
        p->as->copying = g_ll_tester;                           // whoever is to die waits for no copy
        __atomic_store_n(&self->group_exit_msg, "killed", __ATOMIC_RELEASE);
    }
    if (how == REFUSED_NO_MAPPING) p->as->vma_count = PROC_VMA_MAX;
    phys_wipes_watch_for_test(true);
    phys_wipes_least_of_for_test(&p->as->page_count);
    const s64 rc = sys_burrow_attach_for_proc(p, 64 * PAGE_SIZE);
    phys_wipes_watch_for_test(false);
    if (how == REFUSED_NO_MAPPING) p->as->vma_count = maps;
    p->as->copying = NULL;
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
    const u32 wiped = phys_wipes_pages_for_test(), locks = phys_wipes_locks_for_test();
    const bool back = p->as->page_count == paid;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    if (!mapped) return "fixture: a page, and where it is to be, a mapping of all that is left";
    if (how == NOT_REFUSED) return rc > 0 && wiped == 0 ? NULL : "control: with room it is made, and nothing is wiped";
    if (rc >= 0) return "fixture: an attach that is refused";
    if (wiped < 64u) return "its memory is wiped";
    if (wiped > 64u) return "fixture: and nothing else is";
    if (!back) return "the budget has its pages back";
    if (phys_wipes_least_for_test() < paid + 64u) return "the space pays until they are wiped";
    return locks == 0 ? NULL : "under a lock";
}
static void ll_refused_child(void *arg) {
    (void)arg;
    const char *err = NULL;
    for (u32 how = 0; how < REFUSALS && !err; how++) err = ll_refused(current_thread()->proc, how);
    g_ll_refused = err;
    exits("ok");
}
void test_long_loops_a_refused_attach_is_wiped_unlocked(void) {
    g_ll_tester  = current_thread();
    g_ll_refused = "the child has not run";
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    int pid = rfork(RFPROC, ll_refused_child, NULL), st = -1;
    int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    TEST_ASSERT(pid > 0 && got == pid && st == 0, "fixture: a child");
    TEST_ASSERT(g_ll_refused == NULL, g_ll_refused);
    TEST_EXPECT_EQ(burrow_total_created() - burrow_total_destroyed(), live, "nothing is left");
}

void test_long_loops_a_block_is_wiped(void) {
    const char *err = ll_wiped(ll_wiped_block_child);
    TEST_ASSERT(err == NULL, err);
}
// Of 64 pages and 600 a first step each has gone when the thread beside asks; it has the others.
static const char *ll_wiped_in_steps(void (*child)(void *)) {
    g_ll_spare = 0;
    g_ll_had   = false;
    const char *err = ll_wiped(child);
    if (err) return err;
    if (g_ll_spare < 600u - SCHED_LOOP_STRIDE) return "control: most are still spare when the thread beside runs";
    if (!g_ll_had) return "what counts as spare is there for whoever asks";
    if (phys_wipes_spare_for_test() < 64u + 100u) return "control: the pages that went were spare";
    return phys_wipes_loose_for_test() == 0 ? NULL : "each goes in a step, and under no lock";
}
void test_long_loops_a_cache_is_wiped(void) {
    const char *err = ll_wiped_in_steps(ll_wiped_cache_child);
    TEST_ASSERT(err == NULL, err);
}
void test_long_loops_an_image_is_wiped(void) {
    const char *err = ll_wiped_in_steps(ll_wiped_image_child);
    TEST_ASSERT(err == NULL, err);
}

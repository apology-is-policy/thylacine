// A system call is not preempted (ARCH 8.12), so one whose length its program chooses
// gives the CPU away as it goes (sched_loop_pause), and ends with a thread that is to
// die. Each case below makes something of 64 pages in one go and of 600 with a pause,
// and undoes what it made. A thread pinned to the caller's CPU runs in between only if
// the call yielded; a call that held a spin lock at that point would stop the kernel.

#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/elf.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/image.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

struct ll_case {
    bool (*make)(struct Proc *self, size_t pages);   // true: made, and undone
    bool in_read;       // what is armed happens inside the call's first read of the file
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
    if (!c->in_read) ll_fire();
    bool made = c->make(self, pages);
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
    return made;
}

static void ll_child(void *arg) {
    const struct ll_case *c = (const struct ll_case *)arg;
    struct Proc *self = current_thread()->proc;
    current_thread()->in_syscall = 1u;               // no tick takes the CPU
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
static struct Dev g_ll_dev = { .dc = '?', .name = "long file", .read = ll_dev_read };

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
    return sys_jit_destroy_for_proc(self, w) == 0 && rc == 0;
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

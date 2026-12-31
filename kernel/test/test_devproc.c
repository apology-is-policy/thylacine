// /proc Dev tests (P4-C).
//
// Per ROADMAP §6.1 + §6.2. Tests cover:
//
//   devproc.bestiary_smoke           — devproc registered; lookup by dc/name
//   devproc.attach_returns_dir       — attach yields QTDIR root
//   devproc.walk_root_to_kproc_dir   — walk("0") from root → /proc/0/ QTDIR
//   devproc.walk_unknown_pid_misses  — walk("99999") returns nqid=0
//   devproc.walk_to_status_file      — walk path /proc/0/status reaches QTFILE
//   devproc.walk_dotdot_to_root      — walk("..") from any node → root
//   devproc.read_status_format       — read /proc/0/status; verify text
//   devproc.read_cmdline_kproc       — read /proc/0/cmdline; "kproc"
//   devproc.read_ns_format           — read /proc/0/ns; "binds: 0"
//   devproc.read_ctl_returns_zero    — ctl reads return 0
//   devproc.write_ctl_consumes       — ctl writes return n; non-ctl writes -1
//   devproc.read_dir_returns_neg1    — reading a directory qid returns -1
//                                       (readdir lands later)
//   devproc.read_partial_offset      — offset-aware read returns the right
//                                       slice; off >= len returns 0 (EOF)

#include "test.h"

#include "../../arch/arm64/mmu.h"        // 8a-1b-gamma-1: mmu_install_user_pte + mmu_cross_proc_* + pa_to_kva
#include "../../arch/arm64/gic.h"        // gic_dist_pa: a physical address that is a device on every machine
#include "../../arch/arm64/exception.h"  // 8a-1b-gamma-2: struct exception_context (the regs test's synthetic trapframe)
#include "../../arch/arm64/halls.h"
#include "../../arch/arm64/halls_symtab.h"
#include "../../arch/arm64/kaslr.h"
#include "../../arch/arm64/uart.h"
#include "../../mm/phys.h"               // alloc_pages / free_pages
#include "../../mm/slub.h"               // kmalloc -- the ns windows test's buffers

#include <thylacine/addrspace.h>       // vote 120: addrspace_clone -- the fork the share join records
#include <thylacine/burrow.h>          // V-4b-2: burrow_create_anon/map -- /proc/<pid>/maps
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/env.h>             // V-4b-6: env_create/write -- /proc/<pid>/environ
#include <thylacine/errno.h>
#include <thylacine/exec.h>            // V-4b-2: EXEC_USER_STACK_BASE -- the maps role tag
#include <thylacine/memaccount.h>      // MM-1: /proc/<pid>/account
#include <thylacine/page.h>
#include <thylacine/notes.h>
#include <thylacine/path.h>            // V-4a-0: /proc/<pid>/exe
#include <thylacine/proc.h>
#include <thylacine/sched.h>       // prowl-1/3a: sched() + sched_cpu_idle_ns
#include <thylacine/smp.h>         // prowl-3a: smp_cpu_count() -- last_cpu bound
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/territory.h>     // V-4b-1: a fresh Territory for the cwd target
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/devctl.h>
#include <thylacine/devproc.h>

// =============================================================================
// Helpers.
// =============================================================================

// Quick string contains. Returns true if needle is a substring of haystack.
static bool contains(const char *haystack, size_t hlen, const char *needle) {
    size_t nlen = 0;
    while (needle[nlen]) nlen++;
    if (nlen == 0) return true;
    if (nlen > hlen) return false;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t j = 0;
        while (j < nlen && haystack[i + j] == needle[j]) j++;
        if (j == nlen) return true;
    }
    return false;
}

// V-4b-2: byte offset of the first occurrence of `needle`, or -1. Distinct from
// contains() because an ordering check needs the POSITION, not the presence --
// scanning with contains() matches at every index and yields 0 for everything.
static long index_of(const char *haystack, size_t hlen, const char *needle) {
    size_t nlen = 0;
    while (needle[nlen]) nlen++;
    if (nlen == 0 || nlen > hlen) return -1;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t j = 0;
        while (j < nlen && haystack[i + j] == needle[j]) j++;
        if (j == nlen) return (long)i;
    }
    return -1;
}

// prowl-1: exact NUL-terminated string equality (proc_set_name basename check).
static bool streq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == *b;
}

// prowl-1: read kproc's cumulative cpu_ns under g_proc_table_lock (proc_for_each
// holds it -- proc_cpu_ns's precondition). Stashes it via the void* arg.
static int cpu_ns_cb(struct Proc *p, void *arg) {
    if (p == kproc()) *(u64 *)arg = proc_cpu_ns(p);
    return 0;
}

// Walk one component from c using devproc->walk; return the new Spoor or
// NULL on miss / failure. Frees the Walkqid for the caller. On miss
// (nqid == 0), spoor_unref's the result Spoor.
static struct Spoor *walk_one(struct Spoor *c, const char *name) {
    const char *names[1] = { name };
    struct Walkqid *wq = devproc.walk(c, NULL, names, 1);
    if (!wq) return NULL;
    if (wq->nqid != 1) {
        // miss
        spoor_unref(wq->spoor);
        walkqid_free(wq);
        return NULL;
    }
    struct Spoor *result = wq->spoor;
    walkqid_free(wq);
    return result;
}

// Open via attach + walk + open. Caller spoor_clunk's the result.
static struct Spoor *open_status_for_pid(int pid) {
    struct Spoor *root = devproc.attach("");
    if (!root) return NULL;

    char pidstr[12];
    int n = 0;
    int v = pid;
    if (v == 0) pidstr[n++] = '0';
    else {
        char tmp[12]; int tn = 0;
        while (v > 0) { tmp[tn++] = (char)('0' + (v % 10)); v /= 10; }
        for (int i = tn - 1; i >= 0; i--) pidstr[n++] = tmp[i];
    }
    pidstr[n] = '\0';

    struct Spoor *piddir = walk_one(root, pidstr);
    spoor_unref(root);
    if (!piddir) return NULL;
    struct Spoor *status = walk_one(piddir, "status");
    spoor_unref(piddir);
    if (!status) return NULL;
    if (!devproc.open(status, 0)) {
        spoor_unref(status);
        return NULL;
    }
    return status;
}

// Open /proc/<pid>/ctl for write (OWRITE = 1). Caller spoor_clunk's the
// result. Used by the A-4b kill tests.
static struct Spoor *open_ctl_for_pid(int pid) {
    struct Spoor *root = devproc.attach("");
    if (!root) return NULL;

    char pidstr[12];
    int n = 0;
    int v = pid;
    if (v == 0) pidstr[n++] = '0';
    else {
        char tmp[12]; int tn = 0;
        while (v > 0) { tmp[tn++] = (char)('0' + (v % 10)); v /= 10; }
        for (int i = tn - 1; i >= 0; i--) pidstr[n++] = tmp[i];
    }
    pidstr[n] = '\0';

    struct Spoor *piddir = walk_one(root, pidstr);
    spoor_unref(root);
    if (!piddir) return NULL;
    struct Spoor *ctl = walk_one(piddir, "ctl");
    spoor_unref(piddir);
    if (!ctl) return NULL;
    if (!devproc.open(ctl, 1)) {        // OWRITE
        spoor_unref(ctl);
        return NULL;
    }
    return ctl;
}

// 8a-1b-gamma: open /proc/<pid>/mem for read+write (ORDWR = 2). Caller
// spoor_clunk's the result.
static struct Spoor *open_mem_for_pid(int pid) {
    struct Spoor *root = devproc.attach("");
    if (!root) return NULL;
    char pidstr[12]; int n = 0; int v = pid;
    if (v == 0) pidstr[n++] = '0';
    else { char tmp[12]; int tn = 0;
           while (v > 0) { tmp[tn++] = (char)('0' + (v % 10)); v /= 10; }
           for (int i = tn - 1; i >= 0; i--) pidstr[n++] = tmp[i]; }
    pidstr[n] = '\0';
    struct Spoor *piddir = walk_one(root, pidstr);
    spoor_unref(root);
    if (!piddir) return NULL;
    struct Spoor *mem = walk_one(piddir, "mem");
    spoor_unref(piddir);
    if (!mem) return NULL;
    if (!devproc.open(mem, 2)) {        // ORDWR
        spoor_unref(mem);
        return NULL;
    }
    return mem;
}

// 8a-1b-gamma-2: open /proc/<pid>/<name> with `omode`. Caller spoor_clunk's it.
static struct Spoor *open_pidfile_for(int pid, const char *name, int omode) {
    struct Spoor *root = devproc.attach("");
    if (!root) return NULL;
    char pidstr[12]; int n = 0; int v = pid;
    if (v == 0) pidstr[n++] = '0';
    else { char tmp[12]; int tn = 0;
           while (v > 0) { tmp[tn++] = (char)('0' + (v % 10)); v /= 10; }
           for (int i = tn - 1; i >= 0; i--) pidstr[n++] = tmp[i]; }
    pidstr[n] = '\0';
    struct Spoor *piddir = walk_one(root, pidstr);
    spoor_unref(root);
    if (!piddir) return NULL;
    struct Spoor *f = walk_one(piddir, name);
    spoor_unref(piddir);
    if (!f) return NULL;
    if (!devproc.open(f, omode)) { spoor_unref(f); return NULL; }
    return f;
}

// =============================================================================
// Tests.
// =============================================================================

void test_devproc_bestiary_smoke(void) {
    TEST_EXPECT_EQ(dev_lookup_by_dc('p'),       &devproc, "lookup 'p' = devproc");
    TEST_EXPECT_EQ(dev_lookup_by_name("proc"),  &devproc, "lookup 'proc' = devproc");
    TEST_EXPECT_EQ(devproc.dc, 'p',                       "devproc.dc = 'p'");
}

void test_devproc_attach_returns_dir(void) {
    struct Spoor *c = devproc.attach("");
    TEST_ASSERT(c != NULL, "devproc.attach succeeds");
    TEST_EXPECT_EQ(c->qid.path, (u64)0, "root qid.path = 0");
    TEST_EXPECT_EQ(c->qid.type, QTDIR, "root qid.type = QTDIR");
    TEST_EXPECT_EQ(c->dev, &devproc, "back-pointer correct");

    spoor_unref(c);
}

void test_devproc_walk_root_to_kproc_dir(void) {
    struct Spoor *root = devproc.attach("");
    TEST_ASSERT(root != NULL, "attach OK");

    struct Spoor *piddir = walk_one(root, "0");
    spoor_unref(root);
    TEST_ASSERT(piddir != NULL, "walk('0') from root yields the kproc piddir");
    TEST_EXPECT_EQ(piddir->qid.type, QTDIR, "kproc piddir is QTDIR");
    TEST_ASSERT(piddir->qid.path != 0, "piddir qid.path != root path (0)");

    spoor_unref(piddir);
}

void test_devproc_walk_unknown_pid_misses(void) {
    struct Spoor *root = devproc.attach("");
    TEST_ASSERT(root != NULL, "attach OK");

    const char *names[1] = { "99999" };
    struct Walkqid *wq = devproc.walk(root, NULL, names, 1);
    TEST_ASSERT(wq != NULL, "walk allocates Walkqid even on miss");
    TEST_EXPECT_EQ(wq->nqid, 0, "walk('99999') misses (nqid=0)");

    spoor_unref(wq->spoor);
    walkqid_free(wq);
    spoor_unref(root);
}

void test_devproc_walk_to_status_file(void) {
    struct Spoor *root = devproc.attach("");
    TEST_ASSERT(root != NULL, "attach OK");

    // Two-step walk in one call: ["0", "status"] should produce nqid=2.
    const char *names[2] = { "0", "status" };
    struct Walkqid *wq = devproc.walk(root, NULL, names, 2);
    TEST_ASSERT(wq != NULL, "walk allocated");
    TEST_EXPECT_EQ(wq->nqid, 2, "two-step walk succeeds");
    TEST_EXPECT_EQ(wq->spoor->qid.type, QTFILE, "status is QTFILE");

    spoor_unref(wq->spoor);
    walkqid_free(wq);
    spoor_unref(root);
}

void test_devproc_walk_dotdot_to_root(void) {
    struct Spoor *root = devproc.attach("");
    struct Spoor *piddir = walk_one(root, "0");
    TEST_ASSERT(piddir != NULL, "walk to /proc/0/ OK");

    struct Spoor *up = walk_one(piddir, "..");
    TEST_ASSERT(up != NULL, "walk('..') from /proc/0/ succeeds");
    TEST_EXPECT_EQ(up->qid.path, (u64)0, "'..' from /proc/0/ → root path 0");
    TEST_EXPECT_EQ(up->qid.type, QTDIR, "still QTDIR");

    spoor_unref(up);
    spoor_unref(piddir);
    spoor_unref(root);
}

// An open starts the cursor at 0 (dev_simple_open, Plan 9 devopen). The walk
// clones copy their source's offset, and a readdir of /proc leaves its cookie
// there, so an openat from that directory used to read status from the
// cookie's byte on. The carried offset is checked first: the premise, so a
// clone that started at 0 anyway cannot pass the test for the open.
void test_devproc_open_rewinds(void) {
    static char buf[512];
    struct Spoor *root = devproc.attach("");
    TEST_ASSERT(root != NULL, "attach /proc");
    root->offset = 81;               // a readdir of the root leaves its cookie here
    struct Spoor *piddir = walk_one(root, "0");
    spoor_unref(root);
    struct Spoor *status = piddir ? walk_one(piddir, "status") : NULL;
    if (piddir) spoor_unref(piddir);
    s64 carried = status ? status->offset : -1;
    bool opened = status != NULL && devproc.open(status, 0) != NULL;
    s64 at = status ? status->offset : -1;
    long got = opened ? devproc.read(status, buf, (long)sizeof buf, at) : -1;
    if (opened) spoor_clunk(status);
    else if (status) spoor_unref(status);

    TEST_EXPECT_EQ(carried, (s64)81, "the walk clones carry the directory's offset");
    TEST_ASSERT(opened, "open /proc/0/status");
    TEST_EXPECT_EQ(at, (s64)0, "the open starts the cursor at 0");
    TEST_ASSERT(got > 5 && buf[0] == 'n' && buf[1] == 'a' && buf[2] == 'm' && buf[3] == 'e' && buf[4] == ':',
                "a read at the cursor starts with the status's first line");
}

void test_devproc_read_status_format(void) {
    struct Spoor *c = open_status_for_pid(0);
    TEST_ASSERT(c != NULL, "open /proc/0/status OK");

    char buf[512];
    long got = devproc.read(c, buf, 512, 0);
    TEST_ASSERT(got > 0, "read returns positive byte count");

    TEST_ASSERT(contains(buf, (size_t)got, "pid:"),     "status contains 'pid:'");
    TEST_ASSERT(contains(buf, (size_t)got, "0"),        "status contains kproc pid '0'");
    TEST_ASSERT(contains(buf, (size_t)got, "state:"),   "status contains 'state:'");
    TEST_ASSERT(contains(buf, (size_t)got, "ALIVE"),    "kproc state is ALIVE");
    TEST_ASSERT(contains(buf, (size_t)got, "threads:"), "status contains 'threads:'");
    // prowl-1: Plan 9 parity -- name + cpu time + parent + owner.
    TEST_ASSERT(contains(buf, (size_t)got, "name:"),    "status contains 'name:'");
    TEST_ASSERT(contains(buf, (size_t)got, "kproc"),    "kproc status carries its name");
    TEST_ASSERT(contains(buf, (size_t)got, "cpu_ns:"),  "status contains 'cpu_ns:'");
    TEST_ASSERT(contains(buf, (size_t)got, "ppid:"),    "status contains 'ppid:'");
    TEST_ASSERT(contains(buf, (size_t)got, "principal:"), "status contains 'principal:'");

    spoor_clunk(c);

    // The state word is /ctl/procs's own: a job-stopped Proc reads STOPPED here
    // too, and ALIVE again once continued (the pair is one variable apart, so
    // a status that never said STOPPED and one that always did both fail).
    struct Proc *js = proc_alloc();
    TEST_ASSERT(js != NULL, "proc_alloc for the job-stop leg");
    js->state = PROC_STATE_ALIVE;
    proc_test_link(js);
    struct Spoor *sc = open_status_for_pid(js->pid);
    bool took = false, stopped_shown = false, alive_shown = false;
    if (sc) {
        irq_state_t s = proc_table_lock_acquire();
        took = proc_job_stop_proc(js);
        proc_table_lock_release(s);
        long g1 = devproc.read(sc, buf, 512, 0);
        stopped_shown = g1 > 0 && contains(buf, (size_t)g1, "state:   STOPPED\n");
        s = proc_table_lock_acquire();
        proc_job_cont_proc(js);
        proc_table_lock_release(s);
        long g2 = devproc.read(sc, buf, 512, 0);
        alive_shown = g2 > 0 && contains(buf, (size_t)g2, "state:   ALIVE\n");
        spoor_clunk(sc);
    }
    proc_test_unlink(js);
    js->state = PROC_STATE_ZOMBIE;
    proc_free(js);
    TEST_ASSERT(sc != NULL, "open the linked Proc's status");
    TEST_ASSERT(took, "the linked Proc takes the job stop");
    TEST_ASSERT(stopped_shown, "status shows a job-stopped Proc STOPPED");
    TEST_ASSERT(alive_shown, "status shows it ALIVE once continued");
}

// prowl-1 (PROWL-DESIGN.md section 3): the telemetry substrate --
//   (a) proc_set_name extracts the basename correctly, and
//   (b) the ctx-switch run_ns accounting is LIVE: kproc's cpu_ns accrues
//       after forced yields and never decreases.
void test_proc_cpu_ns_accounting(void) {
    // (a) proc_set_name basename extraction -- pure, on a stack Proc (only
    // p->name is touched, so no other field need be valid).
    struct Proc tp;
    tp.name[0] = '\0';
    proc_set_name(&tp, "/bin/corvus", 11);
    TEST_ASSERT(streq(tp.name, "corvus"), "basename '/bin/corvus' -> 'corvus'");
    proc_set_name(&tp, "joey", 4);
    TEST_ASSERT(streq(tp.name, "joey"), "no-slash name kept whole");
    proc_set_name(&tp, "/a/b/c/thing", 12);
    TEST_ASSERT(streq(tp.name, "thing"), "deep-path basename -> 'thing'");
    proc_set_name(&tp, "keep", 4);
    proc_set_name(&tp, "/dir/", 5);           // trailing slash -> empty basename
    TEST_ASSERT(streq(tp.name, "keep"), "trailing-slash keeps the prior name");
    // Truncation: a > PROC_NAME_MAX-1 name stays NUL-terminated within bounds.
    proc_set_name(&tp, "/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 41);
    TEST_ASSERT(tp.name[PROC_NAME_MAX - 1u] == '\0', "long name stays NUL-terminated");
    // The name is printed raw into line- and column-shaped text: a byte that
    // would forge a line, a column or a terminal command is stored as '?'.
    proc_set_name(&tp, "/bin/a b", 8);
    TEST_ASSERT(streq(tp.name, "a?b"), "a space in the basename is stored as '?'");
    proc_set_name(&tp, "x\nstate:   ZOMBIE", 17);
    TEST_ASSERT(streq(tp.name, "x?state:???ZOMBIE"), "a newline cannot start a forged line");
    proc_set_name(&tp, "e\033[2Jt\177\200\377\t.", 11);
    TEST_ASSERT(streq(tp.name, "e?[2Jt????."), "ESC, DEL, high bytes and a tab are stored as '?'");
    proc_set_name(&tp, "!~", 2);
    TEST_ASSERT(streq(tp.name, "!~"), "the first and last printable graphics are kept");

    // (b) run_ns accounting. sched() yields kthread to its CPU's idle and back;
    // each yield switches kthread OUT so its run_ns accrues (proc_cpu_ns sums
    // over kproc's threads). A measurable busy slice between yields guarantees a
    // nonzero delta even at a coarse CNTVCT resolution.
    for (int i = 0; i < 8; i++) {
        for (volatile int j = 0; j < 1000000; j++) { /* burn a measurable slice */ }
        sched();
    }
    u64 cpu_ns = 0;
    proc_for_each(cpu_ns_cb, &cpu_ns);        // proc_cpu_ns(kproc) under the lock
    TEST_ASSERT(cpu_ns > 0, "kproc cpu_ns accrued after forced yields");

    // Monotonic: another round of run never decreases the cumulative counter.
    for (int i = 0; i < 8; i++) {
        for (volatile int j = 0; j < 1000000; j++) { }
        sched();
    }
    u64 cpu_ns2 = 0;
    proc_for_each(cpu_ns_cb, &cpu_ns2);
    TEST_ASSERT(cpu_ns2 >= cpu_ns, "cpu_ns is monotonic across polls");
}

// A thread is charged while it runs, not only when it is switched out: one
// that is never switched (a loop inside a syscall body, which the tick will not
// preempt) would otherwise read as idle for as long as it ran. The window is
// counted in ticks of CPU 0, which the runner is pinned to, not in time, and the
// bounds are relations between values read in one masked section, so a window the
// host stretched cannot break one.
struct cpu_run_reading { u64 run_ns, stamp, nsched, now; s64 slice, key; };
static struct cpu_run_reading cpu_run_read(struct Thread *t) {
    struct cpu_run_reading r;
    irq_state_t s = spin_lock_irqsave(NULL);   // no tick between these reads
    r.run_ns = __atomic_load_n(&t->run_ns, __ATOMIC_RELAXED);
    r.stamp  = t->switched_in_at;
    r.nsched = t->nsched;
    r.slice  = t->slice_remaining;
    r.key    = t->vd_t;
    r.now    = timer_now_ns();
    spin_unlock_irqrestore(NULL, s);
    return r;
}

// What came of a window. Whatever breaks one ends in a switch and a new slice, so the
// times tell the causes apart; `hole` is the longest this thread went without a look at
// the clock. Nothing of its own band takes the CPU from it before its slice is spent, and
// three ticks are half a slice: a window of the usual 3 ms was broken by a thread of a
// higher band. In a longer one the slice was spent: by a host that had the CPU stopped if
// the hole is long, by interrupts if it is short.
struct cpu_run_window { u64 took_ns, hole_ns; u32 ticks, switches; bool new_slice; };
static void cpu_run_say(u32 n, const struct cpu_run_window *w) {
    uart_puts("\n    window ");        uart_putdec(n);
    uart_puts(": ");                   uart_putdec(w->ticks);
    uart_puts(" ticks in ");           uart_putdec(w->took_ns / 1000u);
    uart_puts(" us, longest hole ");   uart_putdec(w->hole_ns / 1000u);
    uart_puts(" us, switches ");       uart_putdec(w->switches);
    uart_puts(w->new_slice ? ", a new slice" : ", the same slice");
}

void test_proc_cpu_ns_running_thread(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL, "current thread present");
    _Static_assert(THREAD_SLICE_NS > 3 * SCHED_TICK_NS, "three ticks fit inside one slice");
    struct cpu_run_reading a = { 0 }, b = { 0 };
    struct cpu_run_window seen[8];
    bool judged = false;
    // A wake that displaces this thread mid-window would charge it at the
    // switch and prove nothing, so only a window with no switch in it counts, nor
    // a new slice. How many it takes is not this test's matter: a host that stops the
    // CPU every few ms breaks any number in a row, so there is a limit, which leaves
    // such stops out, and no count. What was broken is said, or something of ours that
    // takes the CPU all the time would pass unseen.
    struct test_limit limit = test_limit(1000ull * 1000ull * 1000ull);
    u32 windows = 0;
    while (!judged && test_limit_left(&limit)) {
        sched();                              // a fresh slice and a fresh stamp
        a = cpu_run_read(t);
        u64 cap = a.now + 500ull * 1000ull * 1000ull;
        u64 first = timer_get_ticks(), look = a.now, hole = 0;
        while (timer_get_ticks() - first < 3 && look < cap) {   // keep the CPU
            const u64 now = timer_now_ns();
            if (now - look > hole) hole = now - look;
            look = now;
        }
        b = cpu_run_read(t);
        struct cpu_run_window *w = &seen[windows++ % 8u];
        w->took_ns   = b.now - a.now;
        w->hole_ns   = hole;
        w->ticks     = (u32)(timer_get_ticks() - first);
        w->switches  = (u32)(b.nsched - a.nsched);
        w->new_slice = b.key != a.key;
        judged = w->ticks >= 3 && w->switches == 0 && !w->new_slice;
    }
    const u32 broken = windows - (judged ? 1u : 0u);
    if (broken >= 2u) {
        uart_puts("BROKEN-WINDOWS(");
        uart_putdec(broken);
        uart_puts(")");
        for (u32 i = broken > 7u ? broken - 7u : 0u; i < broken; i++) cpu_run_say(i, &seen[i % 8u]);
        uart_puts("\n    ");
    }
    TEST_ASSERT(judged, "a window of three ticks went by without a switch");
    u64 gained = b.run_ns - a.run_ns;
    TEST_ASSERT(gained > 0, "a thread that kept its CPU across three ticks was charged");
    TEST_ASSERT(gained == b.stamp - a.stamp,
        "what it was charged is exactly how far the stamp moved (nothing twice, nothing lost)");
    TEST_ASSERT(a.slice - b.slice == (s64)gained, "and as much came off its slice");
    TEST_ASSERT(b.stamp <= b.now, "and the stamp is not ahead of the clock");
    // Ticks are a period apart, so the third fold is two periods past the first.
    TEST_ASSERT(gained >= 1000ull * 1000ull, "three ticks charged it at least 1 ms");
}

// A thread freed by its joiner leaves its time in its Proc's total, as a reaped
// one does. The worker's time is read once it has published its exit. Pinned, it
// has switched out of this CPU by then, which charged all of it; on a peer, which
// has no tick in the test phase, that only charge could come after the read.
static volatile bool g_cnf_exited;
static void cnf_worker(void) {
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 < 3ull * 1000ull * 1000ull) { /* run */ }
    test_kthread_park_terminal(&g_cnf_exited);
}

static u64 cnf_reaped(struct Proc *p) {
    irq_state_t s = proc_threads_lock(p);
    u64 v = p->reaped_run_ns;
    proc_threads_unlock(p, s);
    return v;
}

void test_proc_cpu_ns_survives_thread_free(void) {
    struct Proc *kp = kproc();
    __atomic_store_n(&g_cnf_exited, false, __ATOMIC_RELEASE);
    struct Thread *w = test_kthread_create(cnf_worker);
    TEST_ASSERT(w != NULL, "worker created");
    w->cpu_pinned = true;   // run here, charged here: no peer's idle steals it
    ready(w);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_cnf_exited, __ATOMIC_ACQUIRE) && test_limit_left(&dl)) sched();
    TEST_ASSERT(__atomic_load_n(&g_cnf_exited, __ATOMIC_ACQUIRE), "the worker ran to its exit");
    u64 ran = __atomic_load_n(&w->run_ns, __ATOMIC_RELAXED);
    TEST_ASSERT(ran > 0, "the worker was charged for its 3 ms");
    u64 before = cnf_reaped(kp);
    TEST_KTHREAD_JOIN(w, &g_cnf_exited);
    u64 after = cnf_reaped(kp);
    TEST_ASSERT(after - before >= ran, "a freed thread's time stays in its Proc's total");
}

// prowl-3a: the per-thread scheduler counters (nsched/nsleeps/nmigrations/
// last_cpu) + the per-CPU idle_ns accessor -- the /proc/<pid>/sched + /ctl/cpu
// substrate. Drives the SAME forced-yield vehicle as the run_ns test above: a
// yield switches the running thread OUT then a peer/idle switches it back IN, so
// nsched grows; the burned slice guarantees a real switch rather than a no-op.
void test_sched_prowl_counters(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL, "current thread present");

    // nsched grows across forced yields (the switch chokepoint bumps it on
    // switch-IN, exactly where run_ns accrues on switch-OUT above).
    u64 n0 = __atomic_load_n(&t->nsched, __ATOMIC_RELAXED);
    for (int i = 0; i < 8; i++) {
        for (volatile int j = 0; j < 500000; j++) { /* burn a measurable slice */ }
        sched();
    }
    u64 n1 = __atomic_load_n(&t->nsched, __ATOMIC_RELAXED);
    TEST_ASSERT(n1 > n0, "nsched grows across forced yields");

    // last_cpu is a valid online CPU index once the thread has been dispatched.
    u16 lc = __atomic_load_n(&t->last_cpu, __ATOMIC_RELAXED);
    TEST_ASSERT((unsigned)lc < smp_cpu_count(), "last_cpu is a valid CPU index");

    // The other counters are monotonic across polls (the diff-across-polls
    // contract the userspace reader depends on -- no wrap, no decrease).
    u64 s0 = __atomic_load_n(&t->nsleeps, __ATOMIC_RELAXED);
    u64 m0 = __atomic_load_n(&t->nmigrations, __ATOMIC_RELAXED);
    for (int i = 0; i < 4; i++) {
        for (volatile int j = 0; j < 200000; j++) { }
        sched();
    }
    TEST_ASSERT(__atomic_load_n(&t->nsleeps, __ATOMIC_RELAXED) >= s0,
                "nsleeps is monotonic across polls");
    TEST_ASSERT(__atomic_load_n(&t->nmigrations, __ATOMIC_RELAXED) >= m0,
                "nmigrations is monotonic across polls");

    // Per-CPU idle_ns: CPU 0 (online) reads a coherent cumulative value without
    // faulting; an out-of-range CPU reads a clean 0 (the accessor's bounds
    // guard), never garbage.
    (void)sched_cpu_idle_ns(0);
    TEST_EXPECT_EQ(sched_cpu_idle_ns(9999u), (u64)0,
                   "out-of-range CPU idle_ns reads 0");
}

void test_devproc_read_cmdline_kproc(void) {
    struct Spoor *root = devproc.attach("");
    struct Spoor *piddir = walk_one(root, "0");
    struct Spoor *cmdline = walk_one(piddir, "cmdline");
    spoor_unref(piddir);
    spoor_unref(root);
    TEST_ASSERT(cmdline != NULL, "walk to /proc/0/cmdline OK");
    TEST_ASSERT(devproc.open(cmdline, 0) != NULL, "open cmdline");

    char buf[64];
    long got = devproc.read(cmdline, buf, 64, 0);
    TEST_ASSERT(got > 0, "cmdline read positive");
    TEST_ASSERT(contains(buf, (size_t)got, "kproc"), "kproc cmdline contains 'kproc'");

    spoor_clunk(cmdline);
}

void test_devproc_read_ns_format(void) {
    struct Spoor *root = devproc.attach("");
    struct Spoor *piddir = walk_one(root, "0");
    struct Spoor *ns = walk_one(piddir, "ns");
    spoor_unref(piddir);
    spoor_unref(root);
    TEST_ASSERT(ns != NULL, "walk to /proc/0/ns OK");
    TEST_ASSERT(devproc.open(ns, 0) != NULL, "open ns");

    char buf[64];
    long got = devproc.read(ns, buf, 64, 0);
    TEST_ASSERT(got > 0, "ns read positive");
    TEST_ASSERT(contains(buf, (size_t)got, "binds:"), "ns contains 'binds:'");

    spoor_clunk(ns);
}

// /proc/<pid>/ns past devproc's 2 KiB read buffer (ARCH 9.1: the mount table is
// as long as PGRP_MOUNT_CAP allows, and its listing with it). kproc's Territory
// takes 48 mounts whose names make the listing past 2 KiB; reads of 4 KiB, each
// starting where the last ended, return at most the buffer, each ends on a line,
// and together they are exactly the listing territory_format_ns renders whole,
// binds last. The mounts come off before anything is asserted.
void test_devproc_ns_reads_past_the_buffer(void) {
    enum { NMNT = 48, CAP = 8192, CHUNK = 4096 };
    struct Territory *k = kpgrp();
    int base = territory_nmounts(k);
    // Cleared by a loop: an initializer this size is a memset call, which the
    // freestanding kernel does not have.
    struct Spoor *pts[NMNT];
    for (int i = 0; i < NMNT; i++) pts[i] = NULL;
    struct Spoor *src = spoor_alloc(&devnone);
    int mounted = 0;
    for (int i = 0; i < NMNT && src; i++) {
        struct Spoor *mp = spoor_alloc(&devnone);
        if (!mp) break;
        pts[i] = mp;
        mp->qid.path = 0xD5000000u + (u64)i;
        mp->qid.type = QTDIR;
        char name[48] = "devproc-ns-window-past-the-buffer-";
        int nl = 0;
        while (name[nl]) nl++;
        name[nl++] = (char)('0' + i / 10);
        name[nl++] = (char)('0' + i % 10);
        struct Path *root = path_make_root();
        mp->path = root ? path_addelem(root, name, (u64)nl) : NULL;
        path_unref(root);
        if (mp->path && mount(k, src, mp, 0) == 0) mounted++;
    }

    struct Spoor *proot  = devproc.attach("");
    struct Spoor *piddir = walk_one(proot, "0");
    struct Spoor *ns     = walk_one(piddir, "ns");
    spoor_unref(piddir);
    spoor_unref(proot);
    bool opened = ns && devproc.open(ns, 0) != NULL;
    char *got   = kmalloc(CAP, 0);
    char *want  = kmalloc(CAP, 0);
    char *chunk = kmalloc(CHUNK, 0);
    u64 off = 0;
    int reads = 0;
    bool bounded = true, on_lines = true;
    if (opened && got && chunk) {
        long r;
        while (off + CHUNK <= CAP && (r = devproc.read(ns, chunk, CHUNK, (s64)off)) > 0) {
            if (r > 2048) bounded = false;
            if (chunk[r - 1] != '\n') on_lines = false;
            for (long i = 0; i < r; i++) got[off + (u64)i] = chunk[i];
            off += (u64)r;
            reads++;
        }
    }
    u64 wn = want ? territory_format_ns(k, 0, want, CAP) : 0;
    bool same = got && want && off == wn && off > 2048;
    for (u64 i = 0; same && i < off; i++) same = got[i] == want[i];
    // The last line names the bind count.
    u64 ls = off;
    while (ls > 0 && got && (ls == off || got[ls - 1] != '\n')) ls--;
    bool binds_last = got && off - ls > 7 && contains(got + ls, (size_t)(off - ls), "binds: ");

    if (ns) spoor_clunk(ns);
    int unmounted = 0;
    for (int i = 0; i < NMNT; i++) {
        if (pts[i] && unmount(k, pts[i]) == 0) unmounted++;
        if (pts[i]) spoor_unref(pts[i]);
    }
    if (src) spoor_unref(src);
    int after = territory_nmounts(k);
    kfree(got);
    kfree(want);
    kfree(chunk);

    TEST_ASSERT(opened, "open /proc/0/ns");
    TEST_EXPECT_EQ(mounted, NMNT, "kproc's Territory took the 48 mounts");
    TEST_ASSERT(bounded, "each read returns at most devproc's 2 KiB buffer");
    TEST_ASSERT(on_lines, "each read ends at a line end");
    TEST_ASSERT(reads >= 2, "the listing took more than one read");
    TEST_ASSERT(same, "the reads, end to end, are the whole listing, past 2 KiB");
    TEST_ASSERT(binds_last, "the binds line comes last");
    TEST_EXPECT_EQ(unmounted, mounted, "every test mount came off");
    TEST_EXPECT_EQ(after, base, "kproc's Territory is back to its own mounts");
}

// The ns read renders outside g_proc_table_lock, so what admitted it is asked
// again under the lock after the render. Each leg acts in the window between
// the two looks, on a target holding a fresh Territory ("binds: 0"): a seal
// there refuses the read, an exit there reads as the exiting Proc's empty file,
// and a target unlinked there reads as gone. The control installs a hook that
// does nothing, so it walks the same path. The reader holds a WEAK ref, and
// every leg checks it dropped it: a target that still holds its Territory is
// back to its one strong ref and one weak count. In the exit leg the target
// also mounts one source: the exit releases that entry at death while the
// reader's ref keeps only the struct, and the reader's drop frees the struct
// and releases nothing.
static struct Proc  *g_nsw_target;
static struct Spoor *g_nsw_src;
static int g_nsw_ref_held, g_nsw_weak_held, g_nsw_src_held, g_nsw_src_left, g_nsw_weak_left;
static u64 g_nsw_freed_at_exit;

static void nsw_nothing(void) {}
static void nsw_seal(void)   { proc_seal(g_nsw_target, PROC_FLAG_NODUMP); }
static void nsw_unlink(void) { proc_test_unlink(g_nsw_target); }
static void nsw_exit(void) {
    struct Territory *t = g_nsw_target->territory;
    if (!t || !g_nsw_src) return;
    g_nsw_ref_held  = t->ref;
    g_nsw_weak_held = t->weak;
    g_nsw_src_held  = g_nsw_src->ref;
    u64 destroyed0  = territory_total_destroyed();
    proc_release_territory_at_exit_for_test(g_nsw_target);
    g_nsw_freed_at_exit = territory_total_destroyed() - destroyed0;
    g_nsw_src_left  = g_nsw_src->ref;
    // Read only while the reader's weak ref is known to hold the struct.
    g_nsw_weak_left = g_nsw_weak_held == 2 ? t->weak : -1;
}

void test_devproc_ns_admission_after_render(void) {
    static void (*const window[])(void) = { nsw_nothing, nsw_seal, nsw_exit, nsw_unlink };
    enum { LEGS = (int)(sizeof(window) / sizeof(window[0])) };
    long got[LEGS];
    bool built[LEGS];
    int  ref_after[LEGS], weak_after[LEGS];
    u64  freed_by_read[LEGS];
    char buf[64];
    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    g_nsw_ref_held = g_nsw_weak_held = g_nsw_src_held = g_nsw_src_left = g_nsw_weak_left = -1;
    g_nsw_freed_at_exit = (u64)-1;
    bool mounted = false;
    int  src_after_read = -1;
    for (int i = 0; i < LEGS; i++) {
        got[i]   = -2;
        built[i] = false;
        ref_after[i] = weak_after[i] = -1;
        freed_by_read[i] = 0;
        struct Proc *tgt = proc_alloc();
        if (!tgt) continue;
        tgt->principal_id = th->proc->principal_id;
        tgt->state        = PROC_STATE_ALIVE;
        tgt->caps         = 0;
        tgt->territory    = territory_alloc();
        built[i] = tgt->territory != NULL;
        struct Spoor *mp = NULL;
        g_nsw_src = NULL;
        if (built[i] && window[i] == nsw_exit) {
            g_nsw_src = spoor_alloc(&devnone);
            mp        = spoor_alloc(&devnone);
            if (mp) {
                mp->qid.path = 0xD5100000u;
                mp->qid.type = QTDIR;
                struct Path *root = path_make_root();
                mp->path = root ? path_addelem(root, "devproc-ns-window-exit", 22) : NULL;
                path_unref(root);
            }
            mounted = g_nsw_src && mp && mp->path && mount(tgt->territory, g_nsw_src, mp, 0) == 0;
        }
        proc_test_link(tgt);
        struct Spoor *f = built[i] ? open_pidfile_for(tgt->pid, "ns", 0) : NULL;
        g_nsw_target = tgt;
        u64 destroyed0 = territory_total_destroyed();
        devproc_ns_test_set_window_hook(window[i]);
        got[i] = f ? devproc.read(f, buf, (long)sizeof(buf), 0) : -3;
        devproc_ns_test_set_window_hook(NULL);
        freed_by_read[i] = territory_total_destroyed() - destroyed0;
        if (tgt->territory) {
            ref_after[i]  = tgt->territory->ref;
            weak_after[i] = tgt->territory->weak;
        }
        if (g_nsw_src) src_after_read = g_nsw_src->ref;
        if (f) spoor_clunk(f);
        if (window[i] != nsw_unlink) proc_test_unlink(tgt);
        tgt->state = PROC_STATE_ZOMBIE;
        proc_free(tgt);
        if (mp) spoor_unref(mp);
        if (g_nsw_src) spoor_unref(g_nsw_src);
        g_nsw_src = NULL;
    }

    for (int i = 0; i < LEGS; i++) TEST_ASSERT(built[i], "alloc each leg's target and its Territory");
    TEST_ASSERT(mounted, "the exit leg's target mounted its source");
    TEST_EXPECT_EQ(got[0], 9L, "control: past an idle window the read is the listing, binds: 0");
    TEST_EXPECT_EQ(got[1], (long)-T_E_ACCES, "a seal landing during the render refuses the read");
    TEST_EXPECT_EQ(got[2], 0L, "an exit during the render reads as the exiting Proc's empty file");
    TEST_EXPECT_EQ(g_nsw_ref_held, 1, "the reader took no strong ref: its Proc's own is the only one");
    TEST_EXPECT_EQ(g_nsw_weak_held, 2, "the reader's weak ref and the strong refs' own count");
    TEST_EXPECT_EQ(g_nsw_src_held, 2, "before the exit the target's entry held its source");
    TEST_EXPECT_EQ(g_nsw_src_left, 1, "the exit released the namespace at death, past the reader's ref");
    TEST_EXPECT_EQ(g_nsw_freed_at_exit, (u64)0, "the reader's weak ref kept the struct past the exit");
    TEST_EXPECT_EQ(g_nsw_weak_left, 1, "past the exit, the reader's weak ref alone held the struct");
    TEST_EXPECT_EQ(src_after_read, 1, "the reader's drop released nothing");
    TEST_EXPECT_EQ(freed_by_read[2], (u64)1, "exit: the reader's drop freed the struct");
    TEST_EXPECT_EQ(got[3], -1L, "a Proc gone during the render reads as gone");
    TEST_EXPECT_EQ(ref_after[0], 1, "control: one strong ref, the target's own");
    TEST_EXPECT_EQ(weak_after[0], 1, "control: the reader dropped its weak ref");
    TEST_EXPECT_EQ(ref_after[1], 1, "seal: one strong ref, the target's own");
    TEST_EXPECT_EQ(weak_after[1], 1, "seal: the refused reader dropped its weak ref");
    TEST_EXPECT_EQ(ref_after[3], 1, "unlink: one strong ref, the target's own");
    TEST_EXPECT_EQ(weak_after[3], 1, "unlink: the reader that found it gone dropped its weak ref");
}

void test_devproc_read_ctl_returns_zero(void) {
    struct Spoor *root = devproc.attach("");
    struct Spoor *piddir = walk_one(root, "0");
    struct Spoor *ctl = walk_one(piddir, "ctl");
    spoor_unref(piddir);
    spoor_unref(root);
    TEST_ASSERT(ctl != NULL, "walk to /proc/0/ctl OK");
    TEST_ASSERT(devproc.open(ctl, 0) != NULL, "open ctl");

    char buf[16];
    long got = devproc.read(ctl, buf, 16, 0);
    TEST_EXPECT_EQ(got, (long)0, "ctl read returns 0 (write-only at v1.0)");

    spoor_clunk(ctl);
}

// A-4b: ctl rejects non-kill verbs, protects kproc, and rejects writes to
// non-ctl files. (The pre-A-4b stub returned n for any ctl write; that is
// gone -- a ctl write now performs the kill verb or fails.)
void test_devproc_write_ctl_rejects(void) {
    // "kill" to /proc/0/ctl (kproc, the kernel proc) is REFUSED -- kproc is
    // unkillable, before any authority check.
    struct Spoor *kctl = open_ctl_for_pid(0);
    TEST_ASSERT(kctl != NULL, "open /proc/0/ctl");
    const char kill_cmd[] = "kill";
    TEST_EXPECT_EQ(devproc.write(kctl, kill_cmd, (long)sizeof(kill_cmd) - 1, 0),
                   (long)-T_E_ACCES, "kill of kproc (pid 0) is refused (EACCES)");
    // An unrecognized verb on the same ctl is also -1 (NOT consumed-as-n).
    const char junk[] = "frobnicate";
    TEST_EXPECT_EQ(devproc.write(kctl, junk, (long)sizeof(junk) - 1, 0),
                   (long)-1, "unknown ctl verb returns -1");
    spoor_clunk(kctl);

    // Writes to non-ctl files (e.g., status) are rejected.
    struct Spoor *status = open_status_for_pid(0);
    TEST_ASSERT(status != NULL, "open status");
    TEST_EXPECT_EQ(devproc.write(status, kill_cmd, (long)sizeof(kill_cmd) - 1, 0),
                   (long)-1, "writes to status return -1");
    spoor_clunk(status);
}

void test_devproc_read_dir_returns_neg1(void) {
    struct Spoor *root = devproc.attach("");
    TEST_ASSERT(devproc.open(root, 0) != NULL, "open root");

    char buf[16];
    long got = devproc.read(root, buf, 16, 0);
    TEST_EXPECT_EQ(got, (long)-1,
                   "directory read returns -1 (readdir not yet implemented)");

    spoor_clunk(root);
}

void test_devproc_read_partial_offset(void) {
    struct Spoor *c = open_status_for_pid(0);
    TEST_ASSERT(c != NULL, "open status");

    char full[256];
    long full_n = devproc.read(c, full, 256, 0);
    TEST_ASSERT(full_n > 0, "full read positive");

    // Read offset 5, max 10 bytes.
    char partial[16];
    long got = devproc.read(c, partial, 10, 5);
    TEST_ASSERT(got > 0, "partial read positive");
    TEST_ASSERT(got <= 10, "partial read bounded by n");

    // Verify partial[0..got] == full[5..5+got].
    for (long i = 0; i < got; i++) {
        TEST_ASSERT(partial[i] == full[5 + i],
                    "partial slice matches the corresponding window of full");
    }

    // Off past EOF returns 0.
    long eof = devproc.read(c, partial, 16, full_n + 100);
    TEST_EXPECT_EQ(eof, (long)0, "off > total returns 0 (EOF)");

    spoor_clunk(c);
}

// =============================================================================
// A-4b: cross-process kill via /proc/<pid>/ctl (IDENTITY-DESIGN.md §9.8, I-26).
// =============================================================================

// The two-axis kill-authority predicate: owner (same principal_id on the 0600
// ctl) OR CAP_HOSTOWNER OR CAP_KILL -- checked DIRECTLY. CAP_DAC_OVERRIDE is
// deliberately NOT a kill axis (the A-4 split keeps fs-admin orthogonal to
// process-kill; mirrors Linux DAC_OVERRIDE vs CAP_KILL).
void test_devproc_kill_authorized_predicate(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");

    target->principal_id = 0xA11CEu;
    target->primary_gid  = 0x6u;

    // 1. Different principal, no caps -> denied.
    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    TEST_ASSERT(!devproc_kill_authorized(caller, target),
                "non-owner with no caps cannot kill");

    // 2. Same principal (owner) -> allowed.
    caller->principal_id = 0xA11CEu;
    TEST_ASSERT(devproc_kill_authorized(caller, target),
                "the owner (same principal) can kill");

    // 3. Different principal + CAP_KILL -> allowed (cross-identity override).
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_KILL;
    TEST_ASSERT(devproc_kill_authorized(caller, target),
                "CAP_KILL authorizes a cross-identity kill");

    // 4. Different principal + CAP_HOSTOWNER -> allowed (unified admin).
    caller->caps = CAP_HOSTOWNER;
    TEST_ASSERT(devproc_kill_authorized(caller, target),
                "CAP_HOSTOWNER authorizes a kill");

    // 5. Different principal + CAP_DAC_OVERRIDE -> DENIED. fs-rwx admin is not
    //    a kill axis (least-privilege; the A-4 split's whole point).
    caller->caps = CAP_DAC_OVERRIDE;
    TEST_ASSERT(!devproc_kill_authorized(caller, target),
                "CAP_DAC_OVERRIDE is NOT a kill axis");

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);
}

// IDENTITY-DESIGN's reserved ids (Plan 9's nonone): two Procs running as none are
// nothing to each other on any owner axis, each still owns itself, and a capability
// still admits. Every refusal is paired with a control one variable away -- the
// shared principal a real one instead of none -- so a fixture that admitted nobody
// could not satisfy the refusals.
void test_devproc_none_owns_nothing(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");
    caller->state = PROC_STATE_ALIVE;
    target->state = PROC_STATE_ALIVE;
    caller->caps  = 0;
    target->caps  = 0;

    caller->principal_id = 0xA11CEu;
    target->principal_id = 0xA11CEu;
    bool k_real = devproc_kill_authorized(caller, target);
    bool d_real = devproc_debug_authorized(caller, target);
    bool o_real = devproc_owner_or_hostowner(caller, target);
    bool w_real = devproc_none_walled(caller, target);

    caller->principal_id = PRINCIPAL_NONE;
    target->principal_id = PRINCIPAL_NONE;
    bool k_none = devproc_kill_authorized(caller, target);
    bool d_none = devproc_debug_authorized(caller, target);
    bool o_none = devproc_owner_or_hostowner(caller, target);
    bool w_none = devproc_none_walled(caller, target);
    bool k_self = devproc_kill_authorized(caller, caller);
    bool d_self = devproc_debug_authorized(caller, caller);
    bool o_self = devproc_owner_or_hostowner(caller, caller);
    bool w_self = devproc_none_walled(caller, caller);
    bool w_null = devproc_none_walled(NULL, target);

    // The wall is keyed on the caller: a real reader of a none target is not walled,
    // and a none reader of a real target is.
    target->principal_id = 0xA11CEu;
    bool w_none_real = devproc_none_walled(caller, target);
    bool w_real_none = devproc_none_walled(target, caller);
    target->principal_id = PRINCIPAL_NONE;

    // Each capability axis still admits a none caller, as nonone() exempts eve; only
    // CAP_HOSTOWNER buys through the read wall.
    caller->caps = CAP_KILL;
    bool k_cap = devproc_kill_authorized(caller, target);
    bool w_kill = devproc_none_walled(caller, target);
    caller->caps = CAP_DEBUG;
    bool d_cap = devproc_debug_authorized(caller, target);
    bool w_debug = devproc_none_walled(caller, target);
    caller->caps = CAP_HOSTOWNER;
    bool o_cap = devproc_owner_or_hostowner(caller, target);
    bool w_host = devproc_none_walled(caller, target);
    caller->caps = 0;

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);

    TEST_ASSERT(k_real && d_real && o_real, "control: one real principal is one owner on every axis");
    TEST_ASSERT(!w_real, "control: a real reader is not walled");
    TEST_ASSERT(!k_none, "a none Proc cannot kill another none Proc (I-26)");
    TEST_ASSERT(!d_none, "a none Proc cannot debug another none Proc (I-39)");
    TEST_ASSERT(!o_none, "a none Proc does not own another none Proc's reads");
    TEST_ASSERT(w_none, "a none reader is walled from another none Proc");
    TEST_ASSERT(k_self, "a none Proc may kill itself");
    TEST_ASSERT(d_self && o_self, "a none Proc owns itself for debug and the reads");
    TEST_ASSERT(!w_self, "a none reader is never walled from itself");
    TEST_ASSERT(!w_null, "a NULL caller (a kernel read) is not walled");
    TEST_ASSERT(w_none_real, "a none reader is walled from a real principal's Proc");
    TEST_ASSERT(!w_real_none, "a real reader of a none Proc is not walled");
    TEST_ASSERT(k_cap, "CAP_KILL still admits a none caller's kill");
    TEST_ASSERT(d_cap, "CAP_DEBUG still admits a none caller's debug");
    TEST_ASSERT(o_cap, "CAP_HOSTOWNER still admits a none caller's reads");
    TEST_ASSERT(!w_host, "CAP_HOSTOWNER buys through the read wall");
    TEST_ASSERT(w_kill && w_debug, "CAP_KILL and CAP_DEBUG do not buy through the read wall");
}

// The wall on the real read paths: devproc_read_cb and /ctl/procs's rows, whose
// wiring of the reader a predicate test cannot prove. A child reads kproc's files
// and /ctl/procs three ways, one variable apart each: as none, as a real principal,
// and as none holding CAP_HOSTOWNER. It exits and is reaped before any assertion.
#define NONE_WALL_FILES 7
static const char *const g_none_wall_files[NONE_WALL_FILES] = {
    "status", "cmdline", "ns", "exe", "cwd", "maps", "ctl",
};
static const char *const g_none_wall_refused[NONE_WALL_FILES] = {
    "a none reader is refused kproc's status",
    "a none reader is refused kproc's cmdline",
    "a none reader is refused kproc's ns",
    "a none reader is refused kproc's exe",
    "a none reader is refused kproc's cwd",
    "a none reader is refused kproc's maps",
    "a none reader is refused kproc's ctl",
};
struct none_wall_view {
    long other[NONE_WALL_FILES];   // kproc's file: -T_E_ACCES refused, >= 0 bytes read
    long own_status;
    int  rows;                     // /ctl/procs data rows
    int  own_rows;                 // ... of which the reader's own
};
static struct none_wall_view g_none_wall[3];   // [0] none, [1] real, [2] none + CAP_HOSTOWNER
#define NONE_WALL_BUF 4096u
static char *fx_none_wall_buf(void) {
    static void *slot;
    return test_fixture(&slot, NONE_WALL_BUF);
}
static int  g_none_wall_self;

static long none_wall_read(int pid, const char *name) {
    struct Spoor *f = open_pidfile_for(pid, name, 0);
    if (!f) return -2;                       // a failed open is not a refused read
    char buf[256];
    long got = devproc.read(f, buf, (long)sizeof buf, 0);
    spoor_clunk(f);
    return got;
}

static void none_wall_view_take(struct none_wall_view *v, struct Proc *self) {
    for (int i = 0; i < NONE_WALL_FILES; i++)
        v->other[i] = none_wall_read(0, g_none_wall_files[i]);
    v->own_status = none_wall_read(self->pid, "status");
    size_t len = devctl_format_procs_for_test(self, fx_none_wall_buf(), NONE_WALL_BUF);
    v->rows = 0;
    v->own_rows = 0;
    size_t i = 0;
    while (i < len && fx_none_wall_buf()[i] != '\n') i++;   // the header
    for (i++; i < len; ) {
        int pid = 0;
        bool digits = false;
        while (i < len && fx_none_wall_buf()[i] >= '0' && fx_none_wall_buf()[i] <= '9') {
            pid = pid * 10 + (fx_none_wall_buf()[i] - '0');
            digits = true;
            i++;
        }
        if (digits) {
            v->rows++;
            if (pid == self->pid) v->own_rows++;
        }
        while (i < len && fx_none_wall_buf()[i] != '\n') i++;
        i++;
    }
}

static void none_wall_thunk(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    g_none_wall_self = self->pid;
    u64 caps = __atomic_load_n(&self->caps, __ATOMIC_ACQUIRE) & ~CAP_HOSTOWNER;
    __atomic_store_n(&self->caps, caps, __ATOMIC_RELEASE);
    __atomic_store_n(&self->principal_id, PRINCIPAL_NONE, __ATOMIC_RELEASE);
    none_wall_view_take(&g_none_wall[0], self);
    __atomic_store_n(&self->principal_id, 0xC0FFEEu, __ATOMIC_RELEASE);
    none_wall_view_take(&g_none_wall[1], self);
    __atomic_store_n(&self->principal_id, PRINCIPAL_NONE, __ATOMIC_RELEASE);
    __atomic_store_n(&self->caps, caps | CAP_HOSTOWNER, __ATOMIC_RELEASE);
    none_wall_view_take(&g_none_wall[2], self);
    exits("ok");
}

void test_devproc_none_walled(void) {
    for (int k = 0; k < 3; k++) g_none_wall[k] = (struct none_wall_view){ 0 };
    g_none_wall_self = 0;
    int pid = rfork(RFPROC, none_wall_thunk, NULL);
    int st = -1;
    int reaped = (pid > 0) ? wait_pid_for(pid, 0, &st) : -1;
    TEST_ASSERT(pid > 0, "rfork the reader child");
    TEST_ASSERT(reaped == pid, "reap the reader child");
    TEST_EXPECT_EQ(g_none_wall_self, pid, "the child read as itself");

    const struct none_wall_view *n = &g_none_wall[0], *r = &g_none_wall[1], *h = &g_none_wall[2];
    for (int i = 0; i < NONE_WALL_FILES; i++) {
        TEST_EXPECT_EQ(n->other[i], (long)-T_E_ACCES, g_none_wall_refused[i]);
        TEST_ASSERT(r->other[i] >= 0, "control: a real reader reads kproc's file");
        TEST_ASSERT(h->other[i] >= 0, "a none reader holding CAP_HOSTOWNER reads kproc's file");
    }
    TEST_ASSERT(n->other[0] == -T_E_ACCES && r->other[0] > 0,
                "kproc's status: refused to none, a whole render to a real reader");
    TEST_ASSERT(n->own_status > 0, "a none reader reads its own status");
    TEST_EXPECT_EQ(n->rows, 1, "a none reader's /ctl/procs has one row");
    TEST_EXPECT_EQ(n->own_rows, 1, "... and it is the reader's own");
    TEST_ASSERT(r->rows > 1 && r->own_rows == 1, "control: a real reader sees the tree");
    TEST_ASSERT(h->rows > 1, "a none reader holding CAP_HOSTOWNER sees the tree");
}

// prowl-3b: the OQ-4 deep-internals gate for /proc/<pid>/sched -- owner OR
// CAP_HOSTOWNER, and STRICTLY NARROWER than the kill/debug gates (CAP_KILL,
// CAP_DEBUG, CAP_DAC_OVERRIDE are deliberately NOT axes for scheduler telemetry).
void test_devproc_sched_gate_predicate(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");
    target->principal_id = 0xA11CEu;

    // 1. Different principal, no caps -> denied.
    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    TEST_ASSERT(!devproc_sched_authorized(caller, target),
                "non-owner with no caps cannot read the sched view");

    // 2. Same principal (owner) -> allowed.
    caller->principal_id = 0xA11CEu;
    TEST_ASSERT(devproc_sched_authorized(caller, target),
                "the owner (same principal) can read its own sched view");

    // 3. Different principal + CAP_HOSTOWNER -> allowed (the operator).
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_HOSTOWNER;
    TEST_ASSERT(devproc_sched_authorized(caller, target),
                "CAP_HOSTOWNER authorizes the sched view");

    // 4-6. NARROWER than kill/debug: CAP_KILL / CAP_DEBUG / CAP_DAC_OVERRIDE are
    //      NOT sched-view axes (reading telemetry is neither kill nor debug nor
    //      fs-admin -- keep the capability split orthogonal, I-22).
    caller->caps = CAP_KILL;
    TEST_ASSERT(!devproc_sched_authorized(caller, target),
                "CAP_KILL is NOT a sched-view axis");
    caller->caps = CAP_DEBUG;
    TEST_ASSERT(!devproc_sched_authorized(caller, target),
                "CAP_DEBUG is NOT a sched-view axis");
    caller->caps = CAP_DAC_OVERRIDE;
    TEST_ASSERT(!devproc_sched_authorized(caller, target),
                "CAP_DAC_OVERRIDE is NOT a sched-view axis");

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);
}

// prowl-3b (prowl-5 F4): the OQ-4 DENY WIRING revert-probe. The predicate test
// above covers the authority logic standalone; the format test below covers only
// the allow leg (kproc-self). This drives the WIRED gate (devproc_sched_read_gated,
// exactly what devproc_read_cb calls) with a synthetic caller, so dropping the
// gate check makes the deny leg fail -- the coverage the real in-unit path
// (kproc/CAP_ALL, always authorized) can never provide.
void test_devproc_sched_read_gated(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");
    target->principal_id = 0xA11CEu;

    char buf[2048];
    bool denied;

    // Non-owner, no caps -> DENIED, zero bytes formatted (no partial leak).
    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    denied = false;
    size_t n = devproc_sched_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(denied && n == 0, "non-owner sched read denied, no bytes formatted");

    // Owner -> allowed; the block formats (at least the name/pid/threads header).
    caller->principal_id = 0xA11CEu;
    denied = true;
    n = devproc_sched_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(!denied && n > 0, "owner sched read allowed, block formatted");

    // CAP_HOSTOWNER (non-owner) -> allowed.
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_HOSTOWNER;
    denied = true;
    n = devproc_sched_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(!denied && n > 0, "CAP_HOSTOWNER sched read allowed");

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);
}

// prowl-3b: read /proc/0/sched (kproc reads its OWN sched view -> owner-gated
// allow) and verify the per-thread block rendered -- the column header + the
// proc name. The deny path is the predicate test above (the test runner runs as
// kproc, so it cannot exercise a cross-principal denial here).
void test_devproc_read_sched_format(void) {
    struct Spoor *root   = devproc.attach("");
    struct Spoor *piddir = walk_one(root, "0");
    struct Spoor *sched  = walk_one(piddir, "sched");
    spoor_unref(piddir);
    spoor_unref(root);
    TEST_ASSERT(sched != NULL, "walk to /proc/0/sched OK");
    TEST_ASSERT(devproc.open(sched, 0) != NULL, "open sched");

    char buf[2048];   // == DEVPROC_READ_BUF (devproc.c-private); a full sched read fits
    long got = devproc.read(sched, buf, (long)sizeof(buf), 0);
    TEST_ASSERT(got > 0, "sched read positive (owner-gated allow for kproc-self)");
    TEST_ASSERT(contains(buf, (size_t)got, "name:"), "sched has the proc name");
    TEST_ASSERT(contains(buf, (size_t)got, "tid band cpu"),
                "sched has the per-thread column header");

    spoor_clunk(sched);
}

// stat_native reports the target Proc as the per-pid object's owner, with the
// Plan 9 /proc mode convention (ctl 0600, info files 0444) and the POSIX
// file-type bits (V-4b-5); the dev apex stats as the directory it is (V-4b-4);
// and a zero-padded pid does not name a Proc (V-4b-5).
void test_devproc_stat_native_ctl_owner(void) {
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "proc_alloc target");
    tgt->principal_id = 0x51A7u;
    tgt->primary_gid  = 0x9u;
    tgt->state        = PROC_STATE_ALIVE;
    proc_test_link(tgt);                  // so proc_find_by_pid resolves it

    struct Spoor *root = devproc.attach("");
    TEST_ASSERT(root != NULL, "attach");
    char pidstr[12]; int pn = 0; int v = tgt->pid;
    if (v == 0) pidstr[pn++] = '0';
    else { char tb[12]; int tn = 0; while (v > 0) { tb[tn++] = (char)('0' + v % 10); v /= 10; }
           for (int i = tn - 1; i >= 0; i--) pidstr[pn++] = tb[i]; }
    pidstr[pn] = '\0';
    struct Spoor *piddir = walk_one(root, pidstr);
    spoor_unref(root);
    TEST_ASSERT(piddir != NULL, "walk to piddir");

    struct Spoor *ctl = walk_one(piddir, "ctl");
    TEST_ASSERT(ctl != NULL, "walk to ctl");
    struct t_stat st;
    TEST_EXPECT_EQ(devproc.stat_native(ctl, &st), 0, "stat_native(ctl) ok");
    TEST_EXPECT_EQ(st.uid, tgt->principal_id, "ctl uid = target principal");
    TEST_EXPECT_EQ(st.gid, tgt->primary_gid,  "ctl gid = target primary_gid");
    TEST_EXPECT_EQ(st.mode, (u32)(T_S_IFREG | 0600u),
                   "ctl mode = S_IFREG|0600 (owner-private)");
    TEST_EXPECT_EQ(st.qid_type, QTFILE,       "ctl is QTFILE");
    spoor_unref(ctl);

    struct Spoor *status = walk_one(piddir, "status");
    TEST_ASSERT(status != NULL, "walk to status");
    TEST_EXPECT_EQ(devproc.stat_native(status, &st), 0, "stat_native(status) ok");
    TEST_EXPECT_EQ(st.mode, (u32)(T_S_IFREG | 0444u),
                   "status mode = S_IFREG|0444 (world-readable)");
    {
        struct Spoor *acct = walk_one(piddir, "account");
        TEST_ASSERT(acct != NULL, "walk account");
        struct t_stat acct_st;
        TEST_EXPECT_EQ(devproc.stat_native(acct, &acct_st), 0, "stat account");
        TEST_EXPECT_EQ(acct_st.mode, (u32)(T_S_IFREG | 0400u),
                       "account mode = S_IFREG|0400 (the gate is at the read site)");
        spoor_unref(acct);
    }
    spoor_unref(status);

    // The FILE-TYPE bits (V-4b-5). S_ISDIR/S_ISREG read S_IFMT alone, so a bare
    // 0555 left a pid dir classified as no-type -- and every POSIX walker that
    // decides whether to descend (find, nftw, a shell glob, Go's IsDir) read it
    // as not-a-directory and stopped. qid_type already said QTDIR for native
    // callers; this is the same fact in the shape a ported one reads.
    TEST_EXPECT_EQ(devproc.stat_native(piddir, &st), 0, "stat_native(piddir) ok");
    TEST_EXPECT_EQ(st.mode & (u32)T_S_IFMT, (u32)T_S_IFDIR,
                   "pid dir S_IFMT = S_IFDIR (S_ISDIR is true)");
    TEST_EXPECT_EQ(st.mode & ~(u32)T_S_IFMT, (u32)0555u, "pid dir perms = 0555");
    TEST_EXPECT_EQ(st.qid_type, QTDIR,        "pid dir is QTDIR");
    spoor_unref(piddir);

    // The apex has no per-Proc owner, but it IS a directory and must STAT as
    // one (V-4b-4). It used to answer -1, which spoor_stat_native surfaces as
    // EIO -- so stat("/proc") failed, and realpath() on any path under /proc
    // with it (musl's resolver walks each prefix). SYSTEM-owned + 0555, the
    // devdev DEV_KIND_ROOT / devramfs synth-dir posture.
    struct Spoor *root2 = devproc.attach("");
    TEST_EXPECT_EQ(devproc.stat_native(root2, &st), 0,
                   "stat_native(dev apex) ok (it is a real directory)");
    TEST_EXPECT_EQ(st.qid_type, QTDIR,          "apex is QTDIR");
    TEST_EXPECT_EQ(st.mode, (u32)(T_S_IFDIR | 0555u),
                   "apex mode = S_IFDIR|0555 (world-searchable)");
    TEST_EXPECT_EQ(st.uid, (u32)PRINCIPAL_SYSTEM, "apex uid = SYSTEM");
    TEST_EXPECT_EQ(st.gid, (u32)GID_SYSTEM,       "apex gid = SYSTEM");
    spoor_unref(root2);

    // Leading zeros do NOT name a Proc (V-4b-5), Linux's own rule
    // (fs/proc/base.c::name_to_int). Without it one Proc answers to unboundedly
    // many names, so the pid -> name map stops being injective and native /proc
    // disagrees with the diorama (whose parse_pid already rejects them) about
    // whether a path exists. "0" itself stays legal -- kproc is pid 0.
    struct Spoor *root3 = devproc.attach("");
    TEST_ASSERT(root3 != NULL, "attach for the leading-zero probe");
    char padded[16];
    padded[0] = '0';
    for (int i = 0; i <= pn; i++) padded[1 + i] = pidstr[i];   // "0" + pid + NUL
    struct Spoor *bogus = walk_one(root3, padded);
    TEST_EXPECT_EQ(bogus, NULL, "walk to a zero-padded pid is a miss");
    if (bogus) spoor_unref(bogus);
    // ... and the un-padded spelling still resolves, so the reject is narrow.
    struct Spoor *plain = walk_one(root3, pidstr);
    TEST_ASSERT(plain != NULL, "the un-padded pid still walks");
    spoor_unref(plain);
    spoor_unref(root3);

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);
}

// The kill dispatch: an authorized write terminates the target Proc's
// thread-group (group_exit_msg set); a denied / non-ALIVE write does not.
// Synthetic targets have no running thread, so the group_exit_msg flag is the
// observable (the death step is the audited #809/#811 EL0-die-check path).
void test_devproc_write_ctl_kill_dispatch(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "test thread has a proc");
    struct Proc *caller = t->proc;
    TEST_ASSERT(!(caller->caps & (CAP_HOSTOWNER | CAP_KILL)),
                "test caller lacks CAP_HOSTOWNER/CAP_KILL (denied case is meaningful)");

    const char kill_cmd[]    = "kill";
    const char killgrp_cmd[] = "killgrp";
    const long kn  = (long)sizeof(kill_cmd) - 1;     // 4
    const long kgn = (long)sizeof(killgrp_cmd) - 1;  // 7

    // (a) OWNER-authorized kill: target owned by the caller's principal.
    struct Proc *owned = proc_alloc();
    TEST_ASSERT(owned != NULL, "alloc owned target");
    owned->principal_id = caller->principal_id;
    owned->state        = PROC_STATE_ALIVE;
    proc_test_link(owned);
    struct Spoor *octl = open_ctl_for_pid(owned->pid);
    TEST_ASSERT(octl != NULL, "open owned-target ctl");
    TEST_EXPECT_EQ(devproc.write(octl, kill_cmd, kn, 0), kn, "owner kill returns n");
    TEST_ASSERT(owned->group_exit_msg != NULL,
                "owned target group_exit_msg set (terminated)");
    spoor_clunk(octl);
    proc_test_unlink(owned);
    owned->state = PROC_STATE_ZOMBIE;
    proc_free(owned);

    // (b) DENIED: target owned by a different principal; caller holds no cap.
    struct Proc *other = proc_alloc();
    TEST_ASSERT(other != NULL, "alloc non-owned target");
    // A distinct, non-sentinel principal: guaranteed != caller by construction,
    // and never PRINCIPAL_INVALID(0) / SYSTEM(0xFFFFFFFE) / NONE(0xFFFFFFFF).
    // (A-4b audit F3: caller->principal_id + 1u could land on the PRINCIPAL_NONE
    // sentinel when the harness caller is PRINCIPAL_SYSTEM.)
    other->principal_id = (caller->principal_id == 0x0B0B0B0Bu) ? 0x0C0C0C0Cu
                                                                : 0x0B0B0B0Bu;
    other->state        = PROC_STATE_ALIVE;
    proc_test_link(other);
    struct Spoor *nctl = open_ctl_for_pid(other->pid);
    TEST_ASSERT(nctl != NULL, "open non-owned-target ctl");
    TEST_EXPECT_EQ(devproc.write(nctl, kill_cmd, kn, 0), (long)-T_E_ACCES,
                   "non-owner with no cap is denied (EACCES)");
    TEST_EXPECT_EQ(other->group_exit_msg, (const char *)NULL,
                   "denied target NOT terminated (group_exit_msg NULL)");
    spoor_clunk(nctl);
    proc_test_unlink(other);
    other->state = PROC_STATE_ZOMBIE;
    proc_free(other);

    // (c) killgrp on an owned target also terminates (uniform dispatch).
    struct Proc *grp = proc_alloc();
    TEST_ASSERT(grp != NULL, "alloc killgrp target");
    grp->principal_id = caller->principal_id;
    grp->state        = PROC_STATE_ALIVE;
    proc_test_link(grp);
    struct Spoor *gctl = open_ctl_for_pid(grp->pid);
    TEST_ASSERT(gctl != NULL, "open killgrp-target ctl");
    TEST_EXPECT_EQ(devproc.write(gctl, killgrp_cmd, kgn, 0), kgn, "owner killgrp returns n");
    TEST_ASSERT(grp->group_exit_msg != NULL, "killgrp terminates the target");
    spoor_clunk(gctl);
    proc_test_unlink(grp);
    grp->state = PROC_STATE_ZOMBIE;
    proc_free(grp);

    // (d) a non-ALIVE target is refused even for the owner.
    struct Proc *dead = proc_alloc();
    TEST_ASSERT(dead != NULL, "alloc zombie target");
    dead->principal_id = caller->principal_id;
    dead->state        = PROC_STATE_ZOMBIE;
    proc_test_link(dead);
    struct Spoor *dctl = open_ctl_for_pid(dead->pid);
    TEST_ASSERT(dctl != NULL, "open zombie-target ctl");
    TEST_EXPECT_EQ(devproc.write(dctl, kill_cmd, kn, 0), (long)-1,
                   "kill of a non-ALIVE target is refused (-1)");
    // The same zombie under another principal: authority is asked before
    // liveness, so a refused caller reads EACCES whether the target is ALIVE or
    // not -- no liveness bit. The owner's -1 above is the control.
    dead->principal_id = (caller->principal_id == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
    TEST_EXPECT_EQ(devproc.write(dctl, kill_cmd, kn, 0), (long)-T_E_ACCES,
                   "a non-owner's kill of a ZOMBIE is refused (EACCES), as of an ALIVE target");
    TEST_EXPECT_EQ(dead->group_exit_msg, (const char *)NULL,
                   "non-ALIVE target not terminated");
    spoor_clunk(dctl);
    proc_test_unlink(dead);
    proc_free(dead);
}

// prowl-4: the job-control suspend/resume verb dispatch end-to-end (parse -> the
// I-26 gate -> the job_stop_req flip). Proves (a) the owner path flips
// job_stop_req WITHOUT terminating (strictly weaker than kill), idempotently;
// (b) the SAME I-26 gate as kill denies a non-owner-no-cap caller (the deny is
// non-vacuous -- the harness caller holds neither CAP_HOSTOWNER nor CAP_KILL);
// (c) a non-ALIVE target is refused even for the owner. The suspend is
// NON-TERMINAL, so unlike the kill test it asserts the target survives.
void test_devproc_ctl_suspend_resume_dispatch(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "test thread has a proc");
    struct Proc *caller = t->proc;
    TEST_ASSERT(!(caller->caps & (CAP_HOSTOWNER | CAP_KILL)),
                "test caller lacks CAP_HOSTOWNER/CAP_KILL (denied case is meaningful)");

    const char suspend_cmd[] = "suspend";
    const char resume_cmd[]  = "resume";
    const long sn = (long)sizeof(suspend_cmd) - 1;   // 7
    const long rn = (long)sizeof(resume_cmd) - 1;    // 6

    // (a) OWNER-authorized suspend + resume: the job_stop_req flip, non-terminal.
    struct Proc *owned = proc_alloc();
    TEST_ASSERT(owned != NULL, "alloc owned target");
    owned->principal_id = caller->principal_id;
    owned->state        = PROC_STATE_ALIVE;
    proc_test_link(owned);
    struct Spoor *octl = open_ctl_for_pid(owned->pid);
    TEST_ASSERT(octl != NULL, "open owned-target ctl");

    TEST_EXPECT_EQ(devproc.write(octl, suspend_cmd, sn, 0), sn, "owner suspend returns n");
    TEST_EXPECT_EQ((int)owned->job_stop_req, 1, "suspend set job_stop_req");
    TEST_ASSERT(owned->stop_report, "suspend latched the WAIT_UNTRACED report");
    TEST_EXPECT_EQ(owned->group_exit_msg, (const char *)NULL,
                   "suspend does NOT terminate -- strictly weaker than kill");

    // Idempotent: a second suspend does not re-latch the report (the primitive's
    // already-stopped guard). Consume the latch first to observe the no-re-arm.
    owned->stop_report = 0;
    TEST_EXPECT_EQ(devproc.write(octl, suspend_cmd, sn, 0), sn, "second suspend returns n");
    TEST_ASSERT(!owned->stop_report, "idempotent suspend did NOT re-latch");

    TEST_EXPECT_EQ(devproc.write(octl, resume_cmd, rn, 0), rn, "owner resume returns n");
    TEST_EXPECT_EQ((int)owned->job_stop_req, 0, "resume cleared job_stop_req");
    TEST_ASSERT(owned->cont_report_pending, "resume latched the WAIT_CONTINUED report");

    spoor_clunk(octl);
    proc_test_unlink(owned);
    owned->state = PROC_STATE_ZOMBIE;
    proc_free(owned);

    // (b) DENIED: a non-owned target, caller holds no cap -- the SAME I-26 gate
    // as kill. The target must NOT be stopped.
    struct Proc *other = proc_alloc();
    TEST_ASSERT(other != NULL, "alloc non-owned target");
    other->principal_id = (caller->principal_id == 0x0B0B0B0Bu) ? 0x0C0C0C0Cu
                                                                : 0x0B0B0B0Bu;
    other->state        = PROC_STATE_ALIVE;
    proc_test_link(other);
    struct Spoor *nctl = open_ctl_for_pid(other->pid);
    TEST_ASSERT(nctl != NULL, "open non-owned-target ctl");
    TEST_EXPECT_EQ(devproc.write(nctl, suspend_cmd, sn, 0), (long)-T_E_ACCES,
                   "non-owner suspend denied (EACCES) -- the I-26 gate");
    TEST_EXPECT_EQ((int)other->job_stop_req, 0, "denied target NOT stopped");
    spoor_clunk(nctl);
    proc_test_unlink(other);
    other->state = PROC_STATE_ZOMBIE;
    proc_free(other);

    // (c) a non-ALIVE target is refused even for the owner (mirrors kill (d)).
    struct Proc *dead2 = proc_alloc();
    TEST_ASSERT(dead2 != NULL, "alloc zombie target");
    dead2->principal_id = caller->principal_id;
    dead2->state        = PROC_STATE_ZOMBIE;
    proc_test_link(dead2);
    struct Spoor *dctl2 = open_ctl_for_pid(dead2->pid);
    TEST_ASSERT(dctl2 != NULL, "open zombie-target ctl");
    TEST_EXPECT_EQ(devproc.write(dctl2, suspend_cmd, sn, 0), (long)-1,
                   "suspend of a non-ALIVE target refused even for the owner");
    // Authority before liveness, as kill (d): the owner's -1 above is the control.
    dead2->principal_id = (caller->principal_id == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
    TEST_EXPECT_EQ(devproc.write(dctl2, suspend_cmd, sn, 0), (long)-T_E_ACCES,
                   "a non-owner's suspend of a ZOMBIE is refused (EACCES), as of an ALIVE target");
    TEST_EXPECT_EQ((int)dead2->job_stop_req, 0, "non-ALIVE target NOT stopped");
    spoor_clunk(dctl2);
    proc_test_unlink(dead2);
    proc_free(dead2);
}

// 8a-1b: the I-39 debug-authority predicate (owner OR CAP_DEBUG; kproc +
// NOTRACE refused; CAP_HOSTOWNER/CAP_DAC_OVERRIDE are NOT debug axes at v1.0).
void test_devproc_debug_authorized_predicate(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");

    target->principal_id = 0xA11CEu;
    target->primary_gid  = 0x6u;
    target->state        = PROC_STATE_ALIVE;

    // 1. Different principal, no caps -> denied.
    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "non-owner with no caps cannot debug");

    // 2. Same principal (owner) -> allowed.
    caller->principal_id = 0xA11CEu;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "the owner (same principal) can debug");

    // 3. Different principal + CAP_DEBUG -> allowed (cross-identity debug).
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_DEBUG;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "CAP_DEBUG authorizes a cross-identity debug");

    // 4. Different principal + CAP_HOSTOWNER -> allowed (the host owner / Plan 9
    //    "eve" is a debug axis, user-voted 2026-07-15; the I-26 kill-gate analog).
    caller->caps = CAP_HOSTOWNER;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "CAP_HOSTOWNER authorizes a debug (host owner / eve)");

    // 5. Different principal + CAP_DAC_OVERRIDE -> DENIED (fs-admin != debug).
    caller->caps = CAP_DAC_OVERRIDE;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "CAP_DAC_OVERRIDE is NOT a debug axis");

    // 6. kproc (pid 0) is NEVER debuggable, even for a CAP_DEBUG holder (refused
    //    before the authority axes).
    caller->caps = CAP_DEBUG;
    TEST_ASSERT(!devproc_debug_authorized(caller, kproc()),
                "kproc is undebuggable");

    // 7. A PROC_FLAG_NOTRACE target is refused, even for the owner AND a
    //    CAP_DEBUG holder (the no-trace seam, DEBUG-FS section 8).
    proc_seal(target, PROC_FLAG_NOTRACE);
    caller->principal_id = target->principal_id;    // owner
    caller->caps         = 0;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "NOTRACE refuses the owner");
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_DEBUG;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "NOTRACE refuses a CAP_DEBUG holder");

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);
}

// The capability-cover rule (DEBUG-FS-DESIGN 3.1, scripture 389c06b9): the owner
// axis admits only while the caller's caps COVER the target's. RED before the
// fix -- a same-principal caller with NO caps was admitted to a target holding
// CAP_KILL, which is how an unelevated shell reached its own imperium-elevated
// sub-shell (and any propagating-scope member), borrowing a trusted-path
// elevation (I-25/I-27) it never went through the trusted path to get.
//
// Every leg restores nothing on the CALLER here: both Procs are synthetic, so
// their caps are set freely. The cap-axis legs deliberately use a caller whose
// caps do NOT cover, proving the cap axis still overrides the cover refusal.
void test_devproc_debug_cap_cover_predicate(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");

    target->principal_id = 0xA11CEu;
    target->state        = PROC_STATE_ALIVE;
    caller->principal_id = 0xA11CEu;              // the OWNER axis, every leg below

    // 1. Equal authority -> admitted (the common case: a peer of the same power).
    target->caps = 0;
    caller->caps = 0;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "cover: equal caps (both empty) admits");

    // 2. The caller's caps are a STRICT SUPERSET -> admitted. This is the
    //    shell-debugs-its-child case, and I-2 guarantees it: fork-grantable caps
    //    only shrink, so a spawner always covers its children.
    target->caps = CAP_KILL;
    caller->caps = CAP_KILL | CAP_CHOWN;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "cover: a superset caller admits (the spawner case, I-2)");

    // 3. Exact cover -> admitted.
    caller->caps = CAP_KILL;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "cover: an exactly-covering caller admits");

    // 4. THE REGRESSION: one cap the caller lacks -> REFUSED on the owner axis.
    caller->caps = 0;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "cover: a same-principal caller lacking the target's CAP_KILL is refused");

    // 5. A DISJOINT cap set is not cover either (the caller is powerful, but not
    //    in the way the target is) -- a subset test, never a "has any caps" test.
    caller->caps = CAP_CHOWN;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "cover: disjoint caps are not cover");

    // 6. The cap axis still overrides a cover refusal, both bits, with the
    //    caller's own set still NOT covering the target.
    caller->caps = CAP_DEBUG;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "cover: CAP_DEBUG admits an uncovered owner-axis target");
    caller->caps = CAP_HOSTOWNER;
    TEST_ASSERT(devproc_debug_authorized(caller, target),
                "cover: CAP_HOSTOWNER admits an uncovered owner-axis target");

    // 7. CAP_DAC_OVERRIDE is still not a debug axis, and being merely "elevated"
    //    is not cover -- the fs-admin bit cannot buy a debug it does not cover.
    caller->caps = CAP_DAC_OVERRIDE;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "cover: CAP_DAC_OVERRIDE neither covers nor is a debug axis");

    // 8. The NOTRACE seam still wins over a FULLY-COVERING owner (the seal keeps
    //    its job for equal-authority peers -- it is not made redundant).
    proc_seal(target, PROC_FLAG_NOTRACE);
    caller->caps = CAP_KILL;
    TEST_ASSERT(!devproc_debug_authorized(caller, target),
                "cover: NOTRACE still refuses a covering owner");

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);
}

// The same rule END TO END, through devproc's own `attach` verb rather than the
// predicate -- a SEPARATE test because TEST_ASSERT returns on the first failure,
// so a predicate regression must not be able to hide the real attach path's.
// The attach verb consults only ALIVE, this gate and Einuse, so the gate is the
// only thing that can refuse here.
void test_devproc_debug_cap_cover_attach(void) {
    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    struct Proc *caller = th->proc;

    struct Proc *elev = proc_alloc();
    TEST_ASSERT(elev != NULL, "alloc the elevated target");
    elev->principal_id = caller->principal_id;     // same principal (I-22)
    elev->state        = PROC_STATE_ALIVE;
    elev->caps         = CAP_KILL;                 // a cap the bare caller lacks
    proc_test_link(elev);

    const char attach_cmd[] = "attach";
    const char detach_cmd[] = "detach";
    const long an = (long)sizeof(attach_cmd) - 1;
    const long dn = (long)sizeof(detach_cmd) - 1;

    // The caller is the LIVE runner Proc (kproc), so its caps are saved and
    // restored BEFORE any assertion -- TEST_ASSERT returns, and leaking a
    // narrowed cap set into the rest of the suite would be a fixture that
    // generates its own bugs.
    caps_t saved = __atomic_load_n(&caller->caps, __ATOMIC_ACQUIRE);
    // The premise the refusal leg rests on, asserted rather than assumed (before
    // any mutation, so this return is clean): CAP_KILL is elevation-only and so
    // excluded from CAP_ALL, which is the runner's set. The refusal leg therefore
    // needs NO caller mutation at all -- an untouched caller already fails cover
    // against this target, which is strictly better discrimination, because
    // nothing the fixture did can be blamed for the refusal.
    TEST_ASSERT((saved & CAP_KILL) == 0,
                "premise: the runner lacks the target's CAP_KILL (else the refusal is vacuous)");

    struct Spoor *ctl = open_ctl_for_pid(elev->pid);
    long bare_ret  = ctl ? devproc.write(ctl, attach_cmd, an, 0) : -2;
    void *bare_own = ctl ? (void *)elev->debug_owner : (void *)-1;
    if (ctl && bare_ret == an) (void)devproc.write(ctl, detach_cmd, dn, 0);

    // The control, one variable away: the SAME caller and target, caps now
    // covering. Without it, a broken fixture (an unopenable ctl, a dead target)
    // would satisfy the refusal above on its own. WIDENS the shared runner set by
    // the one elevation-only bit rather than replacing it, so the window cannot
    // strip CAP_HW_CREATE / CAP_TCB_DIAL / CAP_CSPRNG_READ from a kproc-context
    // path running beside it.
    __atomic_store_n(&caller->caps, saved | (caps_t)CAP_KILL, __ATOMIC_RELEASE);
    long cover_ret  = ctl ? devproc.write(ctl, attach_cmd, an, 0) : -2;
    void *cover_own = ctl ? (void *)elev->debug_owner : (void *)-1;
    if (ctl && cover_ret == an) (void)devproc.write(ctl, detach_cmd, dn, 0);

    __atomic_store_n(&caller->caps, saved, __ATOMIC_RELEASE);
    if (ctl) spoor_clunk(ctl);
    proc_test_unlink(elev);
    elev->state = PROC_STATE_ZOMBIE;
    proc_free(elev);

    TEST_ASSERT(ctl != NULL, "open the elevated target's ctl");
    TEST_EXPECT_EQ(cover_ret, an, "control: a covering owner's attach succeeds");
    TEST_EXPECT_EQ(cover_own, (void *)ctl, "control: the covering attach claimed the slot");
    TEST_EXPECT_EQ(bare_ret, (long)-T_E_ACCES, "an uncovered same-principal attach is refused (EACCES)");
    TEST_EXPECT_EQ(bare_own, (void *)NULL, "the refused attach claimed no slot");
}

// `p`, not yet published or held still by the test, is charged to `a` instead.
static void put_under(struct Proc *p, struct MemoryAccount *a) {
    struct MemoryAccount *was = p->account;
    account_ref(a);
    p->account = a;
    account_unref(was);
}

// The account rule (DEBUG-FS-DESIGN 3.5): the owner axis ends at the caller's own account and
// what is below it. The tree is root > up > { a > a2, b > b2 }.
void test_devproc_debug_stays_under_the_account(void) {
    enum { ROOT, UP, A, A2, B, B2, NODES };
    static const char *const names[NODES] = { "root", "up", "a", "a2", "b", "b2" };
    static const u8 above[NODES] = { ROOT, ROOT, UP, A, UP, B };
    // reach[c] is every account that a caller charged to c may debug in.
    static const u8 reach[NODES] = {
        [ROOT] = 0x3f, [UP] = 0x3e, [A] = 1u << A | 1u << A2, [A2] = 1u << A2,
        [B] = 1u << B | 1u << B2, [B2] = 1u << B2,
    };
    struct MemoryAccount *n[NODES] = { account_root() };
    struct Proc *caller = proc_alloc(), *target = proc_alloc();
    bool made = caller && target;
    for (unsigned i = UP; made && i < NODES; i++) made = (n[i] = account_child(n[above[i]])) != NULL;

    const char *error = made ? NULL : "two Procs and five accounts";
    unsigned admitted = 0;
    if (made) {
        caller->principal_id = target->principal_id = 0xA11CEu;
        target->state = PROC_STATE_ALIVE;
        for (unsigned c = 0; c < NODES; c++) {
            put_under(caller, n[c]);
            if (!devproc_debug_authorized(caller, caller) && !error) error = names[c];
            for (unsigned t = 0; t < NODES; t++) {
                put_under(target, n[t]);
                caller->caps = 0;
                bool owner = devproc_debug_authorized(caller, target);
                caller->caps = CAP_KILL;            // more than the target has is no way round it
                bool stronger = devproc_debug_authorized(caller, target);
                caller->caps = CAP_DEBUG;
                bool any = devproc_debug_authorized(caller, target);
                caller->caps = CAP_HOSTOWNER;
                bool host = devproc_debug_authorized(caller, target);
                bool want = (reach[c] >> t) & 1u;
                admitted += owner;
                if ((owner != want || stronger != want || !any || !host) && !error) error = names[c];
            }
        }
        // Both rules bind the owner axis: an account that would do buys no capability.
        put_under(caller, n[UP]);
        put_under(target, n[A]);
        caller->caps = 0;
        target->caps = CAP_KILL;
        if (devproc_debug_authorized(caller, target) && !error) error = "an uncovered target below the caller";
        // Nobody asks for a limit: one that is set changes no answer.
        target->caps = 0;
        put_under(caller, n[B]);
        u64 lim[ACCOUNT_CLASSES];
        for (unsigned i = 0; i < ACCOUNT_CLASSES; i++) lim[i] = ACCOUNT_LIMIT_NONE;
        lim[CLASS_ALLOC] = 64ull << PAGE_SHIFT;
        bool set = account_set_limits(n[B], lim) == 0;
        if ((!set || devproc_debug_authorized(caller, target)) && !error) error = "beside a limited caller";
        put_under(target, n[B2]);
        if (!devproc_debug_authorized(caller, target) && !error) error = "below a limited caller";
    }
    if (target) { target->state = PROC_STATE_ZOMBIE; proc_free(target); }
    if (caller) { caller->state = PROC_STATE_ZOMBIE; proc_free(caller); }
    for (unsigned i = NODES; i-- > UP;)
        if (n[i]) account_unref(n[i]);
    TEST_ASSERT(error == NULL, error);
    TEST_EXPECT_EQ(admitted, 6u + 5u + 2u + 1u + 2u + 1u, "each account's own subtree and no more");
}

// The same through the `attach` verb, by a Proc charged to an account of its own.
struct debug_account_attach {
    int  outside, inside;               // the targets' pids
    long into_outside, into_inside;     // what attaching to each answered
};
static struct debug_account_attach g_debug_account_attach;
static void debug_account_attacher(void *arg) {
    (void)arg;
    struct debug_account_attach *d = &g_debug_account_attach;
    static const char attach_cmd[] = "attach";
    for (int i = 0; i < 2; i++) {
        struct Spoor *ctl = open_ctl_for_pid(i ? d->inside : d->outside);
        long got = ctl ? devproc.write(ctl, attach_cmd, (long)sizeof(attach_cmd) - 1, 0) : -2;
        if (ctl) spoor_clunk(ctl);      // a slot that was claimed goes with it
        if (i) d->into_inside = got;
        else   d->into_outside = got;
    }
    exits("ok");
}
void test_devproc_debug_account_attach(void) {
    struct Proc *self = current_thread()->proc;
    struct MemoryAccount *a = account_child(self->account);
    struct Proc *outside = proc_alloc(), *inside = proc_alloc();
    bool made = a && outside && inside;
    int pid = -1, reaped = -2, status = -1;
    void *owner = (void *)-1;
    if (made) {
        put_under(inside, a);
        outside->principal_id = inside->principal_id = self->principal_id;
        outside->state = inside->state = PROC_STATE_ALIVE;
        proc_test_link(outside);
        proc_test_link(inside);
        g_debug_account_attach = (struct debug_account_attach){ outside->pid, inside->pid, 0, 0 };
        const struct proc_birth birth = { .account = a };
        pid = rfork_spawn_under(RFPROC, debug_account_attacher, NULL, CAP_NONE, &birth);
        if (pid > 0) reaped = wait_pid(&status);
        owner = (void *)outside->debug_owner;
        proc_test_unlink(outside);
        proc_test_unlink(inside);
    }
    if (outside) { outside->state = PROC_STATE_ZOMBIE; proc_free(outside); }
    if (inside)  { inside->state  = PROC_STATE_ZOMBIE; proc_free(inside); }
    if (a) account_unref(a);
    TEST_ASSERT(made, "an account and two targets");
    TEST_ASSERT(pid > 0 && reaped == pid && status == 0, "a program under the account");
    TEST_EXPECT_EQ(g_debug_account_attach.into_inside, 6l, "control: it attaches to one charged there");
    TEST_EXPECT_EQ(g_debug_account_attach.into_outside, (long)-T_E_ACCES, "and to nobody outside");
    TEST_EXPECT_EQ(owner, (void *)NULL, "the refused attach claimed no slot");
}

// The DUMP SEAL's predicates (DEBUG-FS-DESIGN 3.2, operator-delegated 2026-09-24).
// PROC_FLAG_NODUMP means "cannot be EXTRACTED FROM" and PROC_FLAG_NOTRACE "cannot be
// DRIVEN" -- Linux's split, where dumpability and not the ptrace flag governs
// /proc/<pid> content. RED before the fix: nothing read NODUMP, so a SEALED Proc's
// environment was readable by any same-principal peer -- the exact actor
// SPAWN_PERM_SEAL exists to shut out.
//
// Every verdict is CAPTURED, the Procs are freed, and only then is anything
// asserted: TEST_ASSERT returns, and a fixture released on the last line is released
// only by a passing test. Leg ORDER still matters -- both CONTROLS are taken while the
// target is unsealed, so no refusal below can be satisfied by a caller that passes on
// no axis -- and the seal is set ONCE, through proc_seal (the production writer),
// because it is one-way and a test that cleared it would assert against a state the
// kernel cannot reach.
void test_devproc_dump_seal_predicate(void) {
    struct Proc *caller       = proc_alloc();
    struct Proc *target       = proc_alloc();
    struct Proc *notrace_only = proc_alloc();
    bool allocated = caller && target && notrace_only;
    bool premise = false, ctl_owner = false, ctl_host = false, mirror_premise = false;
    bool mirror = false, sealed_host = true, sealed_peer = true, self = false;
    bool debug_premise = false, debug_axis = false;
    if (allocated) {
        target->principal_id = 0x5EA1Eu;
        target->state        = PROC_STATE_ALIVE;
        target->caps         = 0;
        caller->principal_id = 0x5EA1Eu;              // the OWNER axis
        caller->caps         = 0;
        premise = (target->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0;

        // 1. CONTROL, owner axis: an unsealed same-principal target discloses.
        ctl_owner = devproc_extract_authorized(caller, target);
        // 2. CONTROL, cap axis: CAP_HOSTOWNER discloses an unsealed cross-principal
        //    target. Taken while unsealed, for the reason in the header.
        caller->principal_id = 0xD1FFu;
        caller->caps         = CAP_HOSTOWNER;
        ctl_host = devproc_extract_authorized(caller, target);

        // 3. THE MIRROR LEG (round-1 P3-7), on its OWN Proc: NOTRACE alone must NOT
        //    refuse extraction. Without it a predicate written `& (NODUMP | NOTRACE)`
        //    passes every other leg while denying every Proc that called only
        //    SYS_SET_TRACEABLE(0) -- a symmetric check cannot catch a symmetric fault.
        //    Its own Proc because the bits are one-way: NOTRACE set on the shared
        //    target once silently invalidated leg 7's premise.
        notrace_only->principal_id = caller->principal_id;
        notrace_only->state        = PROC_STATE_ALIVE;
        notrace_only->caps         = 0;
        proc_seal(notrace_only, PROC_FLAG_NOTRACE);
        mirror_premise = (notrace_only->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE))
                         == PROC_FLAG_NOTRACE;
        mirror = devproc_extract_authorized(caller, notrace_only);

        // 4. ABSOLUTE: CAP_HOSTOWNER does not buy through the seal. One variable
        //    away from leg 2.
        proc_seal(target, PROC_FLAG_NODUMP);
        sealed_host = devproc_extract_authorized(caller, target);
        // 5. THE REGRESSION: the same-principal PEER is refused. One variable away
        //    from leg 1.
        caller->principal_id = 0x5EA1Eu;
        caller->caps         = 0;
        sealed_peer = devproc_extract_authorized(caller, target);
        // 6. SELF is exempt: a Proc reads itself by its own pid (devproc has no
        //    `self` entry), and sealing it against itself protects nobody.
        self = devproc_extract_authorized(target, target);
        // 7. NODUMP is not a CONTROL refusal. The premise is captured, not assumed:
        //    this leg was once vacuous when an earlier leg left NOTRACE on `target`.
        debug_premise = (target->proc_flags & PROC_FLAG_NOTRACE) == 0;
        debug_axis    = devproc_debug_authorized(target, target);
    }
    if (caller)       { caller->state = PROC_STATE_ZOMBIE;       proc_free(caller); }
    if (target)       { target->state = PROC_STATE_ZOMBIE;       proc_free(target); }
    if (notrace_only) { notrace_only->state = PROC_STATE_ZOMBIE; proc_free(notrace_only); }

    TEST_ASSERT(allocated, "proc_alloc caller + target + the NOTRACE-only target");
    TEST_ASSERT(premise, "premise: the target starts with NEITHER seal bit");
    TEST_ASSERT(ctl_owner, "control: an unsealed same-principal target discloses");
    TEST_ASSERT(ctl_host, "control: CAP_HOSTOWNER discloses an unsealed cross-principal target");
    TEST_ASSERT(mirror_premise, "premise: the mirror target has NOTRACE and NOT NODUMP");
    TEST_ASSERT(mirror, "NOTRACE alone does NOT refuse extraction: it is the CONTROL bit");
    TEST_ASSERT(!sealed_host, "the dump seal refuses CAP_HOSTOWNER");
    TEST_ASSERT(!sealed_peer, "the dump seal refuses a same-principal peer's extraction");
    TEST_ASSERT(self, "a sealed Proc still extracts from ITSELF");
    TEST_ASSERT(debug_premise, "premise: the target carries NODUMP and NOT NOTRACE");
    TEST_ASSERT(debug_axis, "NODUMP does not refuse the NOTRACE-gated debug axis");
}

// The seal END TO END through every /proc/<pid> file the plain read path serves.
// This pins the SET at the call sites, which no predicate test can: round 2 showed
// that re-pointing environ back at the unsealed predicate, or imperium at the sealed
// one, left every predicate-level test green. Each file is read once unsealed (the
// control: an allowed read is >= 0, possibly 0 bytes on a synthetic Proc) and once
// after proc_seal (the one variable); an image file must then refuse (-1) and a
// ledger or control file must still answer. A second, CROSS-principal target pins
// environ's own owner gate the same way -- the in-kernel runner holds no
// CAP_HOSTOWNER (asserted below), so that deny leg is reachable end to end.
// mem / regs / fpregs are the debug tests' (they need a stopped target).
void test_devproc_dump_seal_disclosure(void) {
    static const struct {
        const char *name;
        bool        image;
        const char *control_msg;
        const char *sealed_msg;
    } files[] = {
        { "status",   false, "control: status reads while unsealed",
          "status is the kernel's record -- it still reads when sealed" },
        { "cmdline",  true,  "control: cmdline reads while unsealed",
          "the dump seal refuses cmdline" },
        { "ctl",      false, "control: ctl reads while unsealed",
          "ctl is a control file -- it still reads when sealed" },
        { "ns",       true,  "control: ns reads while unsealed",
          "the dump seal refuses ns (round-2 P1)" },
        { "exe",      true,  "control: exe reads while unsealed",
          "the dump seal refuses exe" },
        { "cwd",      true,  "control: cwd reads while unsealed",
          "the dump seal refuses cwd" },
        { "maps",     true,  "control: maps reads while unsealed",
          "the dump seal refuses maps" },
        { "sched",    false, "control: sched reads while unsealed",
          "sched is telemetry -- it still reads when sealed" },
        { "imperium", false, "control: imperium reads while unsealed",
          "imperium is the kernel's attestation -- it still reads when sealed (I-25)" },
        { "account",  false, "control: account reads while unsealed",
          "account is telemetry -- it still reads when sealed" },
        { "environ",  true,  "control: environ reads while unsealed",
          "the dump seal refuses environ" },
    };
    enum { NFILES = (int)(sizeof(files) / sizeof(files[0])) };

    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    struct Proc *target = proc_alloc();
    struct Proc *other  = proc_alloc();
    bool allocated = target && other;
    struct Spoor *f[NFILES];
    long before[NFILES], after[NFILES];
    bool premise = false;
    long other_environ = -2, other_maps = -2, other_account = -2;
    char buf[512];
    for (int i = 0; i < NFILES; i++) { f[i] = NULL; before[i] = -2; after[i] = -2; }

    if (allocated) {
        target->principal_id = th->proc->principal_id;   // the reader's own principal
        target->state        = PROC_STATE_ALIVE;
        target->caps         = 0;
        proc_test_link(target);
        premise = (target->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0;
        for (int i = 0; i < NFILES; i++) {
            f[i] = open_pidfile_for(target->pid, files[i].name, 0);   // OREAD
            before[i] = f[i] ? devproc.read(f[i], buf, (long)sizeof(buf), 0) : -2;
        }
        proc_seal(target, PROC_FLAG_NODUMP);
        for (int i = 0; i < NFILES; i++)
            after[i] = f[i] ? devproc.read(f[i], buf, (long)sizeof(buf), 0) : -2;
        for (int i = 0; i < NFILES; i++) if (f[i]) spoor_clunk(f[i]);
        proc_test_unlink(target);

        // environ's OWN gate, end to end: an UNSEALED target of another principal.
        // maps is its one-variable control -- ambient, so it must still read.
        other->principal_id = (th->proc->principal_id == 0x0D0D0D0Du) ? 0x0E0E0E0Eu
                                                                       : 0x0D0D0D0Du;
        other->state        = PROC_STATE_ALIVE;
        other->caps         = 0;
        proc_test_link(other);
        struct Spoor *oe = open_pidfile_for(other->pid, "environ", 0);
        struct Spoor *om = open_pidfile_for(other->pid, "maps", 0);
        struct Spoor *oa = open_pidfile_for(other->pid, "account", 0);
        other_environ = oe ? devproc.read(oe, buf, (long)sizeof(buf), 0) : -2;
        other_maps    = om ? devproc.read(om, buf, (long)sizeof(buf), 0) : -2;
        other_account = oa ? devproc.read(oa, buf, (long)sizeof(buf), 0) : -2;
        if (oe) spoor_clunk(oe);
        if (om) spoor_clunk(om);
        if (oa) spoor_clunk(oa);
        proc_test_unlink(other);
    }
    if (target) { target->state = PROC_STATE_ZOMBIE; proc_free(target); }
    if (other)  { other->state  = PROC_STATE_ZOMBIE; proc_free(other); }

    TEST_ASSERT(allocated, "alloc the sealed target + the cross-principal target");
    TEST_ASSERT(premise, "premise: the target starts with neither seal bit");
    TEST_ASSERT(!(__atomic_load_n(&th->proc->caps, __ATOMIC_ACQUIRE) & CAP_HOSTOWNER),
                "premise: the runner holds no CAP_HOSTOWNER, so the cross-principal leg means something");
    for (int i = 0; i < NFILES; i++) {
        TEST_ASSERT(before[i] >= 0, files[i].control_msg);
        if (files[i].image) TEST_ASSERT(after[i] == -T_E_ACCES, files[i].sealed_msg);
        else                TEST_ASSERT(after[i] >= 0, files[i].sealed_msg);
    }
    TEST_ASSERT(other_maps >= 0, "control: an unsealed cross-principal maps read is ambient");
    TEST_EXPECT_EQ(other_account, (long)-T_E_ACCES,
                   "another principal's account is refused through the read dispatch");
    TEST_EXPECT_EQ(other_environ, (long)-T_E_ACCES,
                   "environ refuses a cross-principal reader that holds no CAP_HOSTOWNER (EACCES)");
}

// The seal's SCOPE at the predicate level: the extraction gate is sealed and the
// attestation gate is not. The same split is pinned at the CALL SITES by
// test_devproc_dump_seal_disclosure; this test exists so a predicate regression is
// reported as one. `imperium` and `sched` are the kernel's record ABOUT a Proc;
// sealing them would let any Proc in a live propagating legate scope permanently
// suppress the kernel's record of its own elevation, because SYS_SET_DUMPABLE(0) is
// an ungated one-way self-call. The first cut of the seal did exactly that.
void test_devproc_dump_seal_scope(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    struct Proc *host   = proc_alloc();
    bool allocated = caller && target && host;
    bool premise = false, agree = false, attest = false, extract = true;
    bool host_attest = false, host_extract = true;
    bool host_imp_denied = true, host_sched_denied = true;
    size_t host_imp = 0, host_sched = 0;
    if (allocated) {
        target->principal_id = 0x5EA1Eu;
        target->state        = PROC_STATE_ALIVE;
        target->caps         = 0;
        caller->principal_id = 0x5EA1Eu;
        caller->caps         = 0;
        premise = (target->proc_flags & PROC_FLAG_NODUMP) == 0;
        // Both gates agree while unsealed -- so the divergence below is the seal's
        // doing and not a difference the two predicates always had.
        agree = devproc_owner_or_hostowner(caller, target) &&
                devproc_extract_authorized(caller, target);
        proc_seal(target, PROC_FLAG_NODUMP);
        attest  = devproc_owner_or_hostowner(caller, target);
        extract = devproc_extract_authorized(caller, target);
        // CAP_HOSTOWNER of ANOTHER principal: the seal is absolute against it for
        // extraction, and the ledger still answers it -- the operator's view of an
        // audited Proc (I-25) must not hang on being its owner. Through the gated
        // readers the dispatch calls, not only their predicate.
        host->principal_id = (target->principal_id == 0x0B0B0B0Bu) ? 0x0C0C0C0Cu
                                                                   : 0x0B0B0B0Bu;
        host->caps         = CAP_HOSTOWNER;
        host_attest  = devproc_owner_or_hostowner(host, target);
        host_extract = devproc_extract_authorized(host, target);
        char hbuf[512];
        host_imp   = devproc_imperium_read_gated(host, target, hbuf, sizeof(hbuf),
                                                 &host_imp_denied);
        host_sched = devproc_sched_read_gated(host, target, hbuf, sizeof(hbuf),
                                              &host_sched_denied);
    }
    if (caller) { caller->state = PROC_STATE_ZOMBIE; proc_free(caller); }
    if (target) { target->state = PROC_STATE_ZOMBIE; proc_free(target); }
    if (host)   { host->state   = PROC_STATE_ZOMBIE; proc_free(host); }

    TEST_ASSERT(allocated, "proc_alloc caller + target");
    TEST_ASSERT(premise, "premise: the target starts unsealed");
    TEST_ASSERT(agree, "control: unsealed, the authority gate and the extraction gate agree");
    TEST_ASSERT(attest, "the ATTESTATION gate (imperium/sched) is NOT sealed -- an audited "
                        "Proc cannot switch off the kernel's record of its own elevation");
    TEST_ASSERT(!extract, "the EXTRACTION gate (environ) IS sealed");
    TEST_ASSERT(host_attest, "a cross-principal CAP_HOSTOWNER passes the attestation "
                             "gate on a sealed Proc");
    TEST_ASSERT(!host_extract, "the seal is absolute for extraction -- CAP_HOSTOWNER included");
    TEST_ASSERT(!host_imp_denied && host_imp > 0,
                "imperium still formats for a cross-principal CAP_HOSTOWNER when sealed (I-25)");
    TEST_ASSERT(!host_sched_denied && host_sched > 0,
                "sched still formats for a cross-principal CAP_HOSTOWNER when sealed");
}

// 8a-1b: the attach/detach/close slot lifecycle (the model's Attach / DetachReq
// / DbgDie -> ReleaseSlot). Proves: attach claims (Einuse on a 2nd attach),
// detach frees, and the ctl-fd CLOSE frees the slot with no explicit detach
// (the handle-lifetime-tied stop ownership -- the NoStrand foundation).
void test_devproc_debug_attach_detach_lifecycle(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "test thread has a proc");
    struct Proc *caller = t->proc;
    TEST_ASSERT(!(caller->caps & CAP_DEBUG),
                "test caller lacks CAP_DEBUG (the denied case is meaningful)");

    const char attach_cmd[] = "attach";
    const char detach_cmd[] = "detach";
    const long an = (long)sizeof(attach_cmd) - 1;   // 6
    const long dn = (long)sizeof(detach_cmd) - 1;   // 6

    // (a) OWNER attach claims the slot; a 2nd attach is Einuse; detach frees.
    struct Proc *owned = proc_alloc();
    TEST_ASSERT(owned != NULL, "alloc owned target");
    owned->principal_id = caller->principal_id;
    owned->state        = PROC_STATE_ALIVE;
    proc_test_link(owned);

    struct Spoor *ctl1 = open_ctl_for_pid(owned->pid);
    TEST_ASSERT(ctl1 != NULL, "open owned-target ctl #1");
    TEST_EXPECT_EQ(devproc.write(ctl1, attach_cmd, an, 0), an, "owner attach returns n");
    TEST_EXPECT_EQ((void *)owned->debug_owner, (void *)ctl1,
                   "attach claims the slot (debug_owner == ctl #1)");
    TEST_ASSERT((ctl1->flag & CDEBUGOWNER) != 0, "attach marks the ctl Spoor CDEBUGOWNER");

    struct Spoor *ctl2 = open_ctl_for_pid(owned->pid);
    TEST_ASSERT(ctl2 != NULL, "open owned-target ctl #2");
    TEST_EXPECT_EQ(devproc.write(ctl2, attach_cmd, an, 0), (long)-1, "2nd attach is Einuse (-1)");
    TEST_EXPECT_EQ((void *)owned->debug_owner, (void *)ctl1, "slot still owned by ctl #1");
    spoor_clunk(ctl2);   // ctl2 never owned the slot -> no release
    TEST_EXPECT_EQ((void *)owned->debug_owner, (void *)ctl1,
                   "clunking a non-owner ctl leaves the slot");

    TEST_EXPECT_EQ(devproc.write(ctl1, detach_cmd, dn, 0), dn, "owner detach returns n");
    TEST_EXPECT_EQ((void *)owned->debug_owner, (void *)NULL, "detach frees the slot");
    spoor_clunk(ctl1);

    // (b) the handle-lifetime-tied release: attach, then CLOSE the ctl fd
    //     (debugger death / fd close) frees the slot with no explicit detach.
    struct Spoor *ctl3 = open_ctl_for_pid(owned->pid);
    TEST_ASSERT(ctl3 != NULL, "re-open owned-target ctl");
    TEST_EXPECT_EQ(devproc.write(ctl3, attach_cmd, an, 0), an, "re-attach returns n");
    TEST_EXPECT_EQ((void *)owned->debug_owner, (void *)ctl3, "re-attach claims the slot");
    spoor_clunk(ctl3);   // close the fd -> devproc_close releases the slot
    TEST_EXPECT_EQ((void *)owned->debug_owner, (void *)NULL,
                   "ctl-fd close releases the slot (handle-lifetime-tied, NoStrand)");

    proc_test_unlink(owned);
    owned->state = PROC_STATE_ZOMBIE;
    proc_free(owned);

    // (c) DENIED: a target owned by a different principal, caller no CAP_DEBUG.
    struct Proc *other = proc_alloc();
    TEST_ASSERT(other != NULL, "alloc non-owned target");
    other->principal_id = (caller->principal_id == 0x0B0B0B0Bu) ? 0x0C0C0C0Cu
                                                                : 0x0B0B0B0Bu;
    other->state        = PROC_STATE_ALIVE;
    proc_test_link(other);
    struct Spoor *nctl = open_ctl_for_pid(other->pid);
    TEST_ASSERT(nctl != NULL, "open non-owned-target ctl");
    TEST_EXPECT_EQ(devproc.write(nctl, attach_cmd, an, 0), (long)-T_E_ACCES,
                   "non-owner without CAP_DEBUG is denied (EACCES)");
    TEST_EXPECT_EQ((void *)other->debug_owner, (void *)NULL, "denied target NOT attached");
    // Authority before liveness, as kill: the same target as a ZOMBIE answers the
    // refused caller EACCES again, and its owner -1.
    other->state = PROC_STATE_ZOMBIE;
    TEST_EXPECT_EQ(devproc.write(nctl, attach_cmd, an, 0), (long)-T_E_ACCES,
                   "a non-owner's attach of a ZOMBIE is refused (EACCES), as of an ALIVE target");
    other->principal_id = caller->principal_id;
    TEST_EXPECT_EQ(devproc.write(nctl, attach_cmd, an, 0), (long)-1,
                   "the owner's attach of a ZOMBIE is refused (-1)");
    TEST_EXPECT_EQ((void *)other->debug_owner, (void *)NULL, "a ZOMBIE is NOT attached");
    spoor_clunk(nctl);
    proc_test_unlink(other);
    other->state = PROC_STATE_ZOMBIE;
    proc_free(other);

    // (d) kproc (pid 0) attach is refused end-to-end (undebuggable kernel).
    struct Spoor *kctl = open_ctl_for_pid(0);
    TEST_ASSERT(kctl != NULL, "open /proc/0/ctl (kproc)");
    TEST_EXPECT_EQ(devproc.write(kctl, attach_cmd, an, 0), (long)-T_E_ACCES,
                   "attach to kproc is refused (EACCES)");
    TEST_EXPECT_EQ((void *)kproc()->debug_owner, (void *)NULL, "kproc slot untouched");
    spoor_clunk(kctl);
}

// 5d EXITKILL (I-39 die-with-launcher; DEBUG-FS §5d; specs/debug_stop.tla
// EventuallyLaunchedDies / the exitkill_ignored cfg): the ctl-fd-close release
// TERMINATES a debugger-LAUNCHED (exitkill-marked) target instead of resuming it,
// so a launched debuggee dies with its debugger (the Plan 9 NoStrand-resume would
// orphan it to init to run forever -- the HVF-idle leak). Two legs on synthetic
// (thread-less) targets: (a) a marked target is TERMINATED on close
// (group_exit_msg set by proc_group_terminate); (b) an UNMARKED (attached, not
// launched) target is RESUMED on close (group_exit_msg stays NULL). Revert-probe:
// drop the release-cb exitkill branch (always proc_debug_resume) and leg (a) fails.
void test_devproc_debug_exitkill_terminates_on_close(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "test thread has a proc (the debugger/caller)");
    struct Proc *caller = t->proc;

    const char attach_cmd[]   = "attach";
    const char exitkill_cmd[] = "exitkill";
    const long an = (long)sizeof(attach_cmd) - 1;    // 6
    const long xn = (long)sizeof(exitkill_cmd) - 1;  // 8

    // (a) a LAUNCHED (exitkill-marked) target is TERMINATED when the debugger's
    //     ctl fd closes (debugger death) -- die-with-launcher.
    struct Proc *launched = proc_alloc();
    TEST_ASSERT(launched != NULL, "alloc launched target");
    launched->principal_id = caller->principal_id;   // owner axis -> attach passes
    launched->state        = PROC_STATE_ALIVE;
    proc_test_link(launched);

    struct Spoor *ctl = open_ctl_for_pid(launched->pid);
    TEST_ASSERT(ctl != NULL, "open launched-target ctl");
    TEST_EXPECT_EQ(devproc.write(ctl, attach_cmd, an, 0), an, "attach returns n");
    TEST_EXPECT_EQ((void *)launched->debug_owner, (void *)ctl, "attach claims the slot");
    TEST_ASSERT(launched->debug_exitkill == false, "a fresh attach leaves exitkill unset");

    TEST_EXPECT_EQ(devproc.write(ctl, exitkill_cmd, xn, 0), xn, "exitkill verb returns n");
    TEST_ASSERT(launched->debug_exitkill == true, "exitkill marks the target");
    TEST_EXPECT_EQ(launched->group_exit_msg, (const char *)NULL,
                   "the exitkill mark ALONE does not terminate (only the death-release does)");

    spoor_clunk(ctl);   // close the fd -> devproc_close -> release-cb: exitkill+ALIVE -> proc_group_terminate
    TEST_EXPECT_EQ((void *)launched->debug_owner, (void *)NULL, "close freed the slot");
    TEST_ASSERT(launched->group_exit_msg != NULL,
                "EXITKILL: a marked target is TERMINATED on debugger death (die-with-launcher)");
    TEST_ASSERT(launched->debug_exitkill == false, "the mark is cleared with the slot");

    proc_test_unlink(launched);
    launched->state = PROC_STATE_ZOMBIE;
    proc_free(launched);

    // (b) CONTROL: an ATTACHED (unmarked) target is RESUMED on close, NOT
    //     terminated -- the NoStrand-resume the EXITKILL refinement preserves.
    struct Proc *attached = proc_alloc();
    TEST_ASSERT(attached != NULL, "alloc attached target");
    attached->principal_id = caller->principal_id;
    attached->state        = PROC_STATE_ALIVE;
    proc_test_link(attached);

    struct Spoor *ctl2 = open_ctl_for_pid(attached->pid);
    TEST_ASSERT(ctl2 != NULL, "open attached-target ctl");
    TEST_EXPECT_EQ(devproc.write(ctl2, attach_cmd, an, 0), an, "attach returns n");
    TEST_ASSERT(attached->debug_exitkill == false, "unmarked (no exitkill verb sent)");

    spoor_clunk(ctl2);  // close -> release-cb: NOT exitkill -> proc_debug_resume (NoStrand)
    TEST_EXPECT_EQ((void *)attached->debug_owner, (void *)NULL, "close freed the slot");
    TEST_EXPECT_EQ(attached->group_exit_msg, (const char *)NULL,
                   "an UNMARKED target is RESUMED on close, NOT terminated (NoStrand preserved)");

    proc_test_unlink(attached);
    attached->state = PROC_STATE_ZOMBIE;
    proc_free(attached);
}

// DEBUG-FS-DESIGN 5f, the birth hold's ctl surface, on synthetic (thread-less)
// targets carrying a hold: the owner's stop CONVERTS it (the stop set, the hold
// cleared), start and an explicit detach RELEASE it, and the implicit release
// -- the ctl fd closing without detach -- KEEPS it, because the hold belongs to
// the spawner, not to the attach slot. A stop from a ctl that never attached is
// refused and leaves the hold alone, and the scan stop and waitstop poll does
// not count a held target as stopped until a stop converts it. The real park
// under these verbs is birth_hold.held_spawn_parks and the debug-probe held
// phase.
static struct Proc *birth_hold_target(struct Proc *caller, u32 hold) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = caller->principal_id;   // owner axis -> attach passes
    p->state        = PROC_STATE_ALIVE;
    __atomic_store_n(&p->debug_birth_hold, hold, __ATOMIC_RELEASE);
    proc_test_link(p);
    return p;
}

static void birth_hold_target_free(struct Proc *p) {
    proc_test_unlink(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// Every leg records, releases its ctls and frees its target, and only then
// asserts: a failing assert returns, and a target left attached and stopped in
// the proc table stalls whichever later test walks it.
#define BHC_UNSEEN 0xDEADu

static u32 bhc_hold(struct Proc *p) {
    return __atomic_load_n(&p->debug_birth_hold, __ATOMIC_ACQUIRE);
}

void test_devproc_debug_birth_hold_ctl(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "test thread has a proc (the debugger/caller)");
    struct Proc *caller = t->proc;

    const char attach_cmd[] = "attach";
    const char stop_cmd[]   = "stop";
    const char start_cmd[]  = "start";
    const char detach_cmd[] = "detach";
    const long an  = (long)sizeof(attach_cmd) - 1;
    const long sn  = (long)sizeof(stop_cmd) - 1;
    const long stn = (long)sizeof(start_cmd) - 1;
    const long dn  = (long)sizeof(detach_cmd) - 1;

    // (a) stop converts; a stranger's stop does not.
    struct Proc *tgt = birth_hold_target(caller, BIRTH_HOLD_PARKED);
    TEST_ASSERT(tgt != NULL, "alloc a held target");
    struct Spoor *ctl = open_ctl_for_pid(tgt->pid);
    struct Spoor *stranger = ctl ? open_ctl_for_pid(tgt->pid) : NULL;
    long a_attach = 0, a_refused = 0, a_stop = 0, a_start = 0, a_detach = 0;
    u32 a_hold_attached = BHC_UNSEEN, a_hold_refused = BHC_UNSEEN;
    u32 a_hold_stopped = BHC_UNSEEN;
    int a_stop_refused = -1, a_stop_set = -1, a_stop_started = -1;
    if (ctl && stranger) {
        a_attach        = devproc.write(ctl, attach_cmd, an, 0);
        a_hold_attached = bhc_hold(tgt);
        a_refused       = devproc.write(stranger, stop_cmd, sn, 0);
        a_hold_refused  = bhc_hold(tgt);
        a_stop_refused  = (int)tgt->debug_stop_req;
        a_stop          = devproc.write(ctl, stop_cmd, sn, 0);
        a_stop_set      = (int)tgt->debug_stop_req;
        a_hold_stopped  = bhc_hold(tgt);
        a_start         = devproc.write(ctl, start_cmd, stn, 0);
        a_stop_started  = (int)tgt->debug_stop_req;
        a_detach        = devproc.write(ctl, detach_cmd, dn, 0);
    }
    if (stranger) spoor_clunk(stranger);
    if (ctl) spoor_clunk(ctl);
    birth_hold_target_free(tgt);
    TEST_ASSERT(ctl != NULL && stranger != NULL, "open the held target's ctl twice");
    TEST_EXPECT_EQ(a_attach, an, "attach returns n");
    TEST_EXPECT_EQ(a_hold_attached, BIRTH_HOLD_PARKED, "attaching alone leaves the hold");
    TEST_EXPECT_EQ(a_refused, (long)-1,
                   "a stop from a ctl that is not the slot owner is refused");
    TEST_EXPECT_EQ(a_hold_refused, BIRTH_HOLD_PARKED, "the refused stop left the hold");
    TEST_EXPECT_EQ(a_stop_refused, 0, "the refused stop set no stop");
    TEST_EXPECT_EQ(a_stop, sn,
                   "the owner's stop returns n (thread-less: vacuously stopped)");
    TEST_EXPECT_EQ(a_stop_set, 1, "the conversion set the stop");
    TEST_EXPECT_EQ(a_hold_stopped, BIRTH_HOLD_NONE, "the conversion cleared the hold");
    TEST_EXPECT_EQ(a_start, stn, "start returns n");
    TEST_EXPECT_EQ(a_stop_started, 0, "start resumed the converted target");
    TEST_EXPECT_EQ(a_detach, dn, "detach returns n");

    // (b) start releases a hold no stop converted.
    tgt = birth_hold_target(caller, BIRTH_HOLD_UNBORN);
    TEST_ASSERT(tgt != NULL, "alloc a held target (start)");
    ctl = open_ctl_for_pid(tgt->pid);
    long b_attach = 0, b_start = 0, b_detach = 0;
    u32 b_hold = BHC_UNSEEN;
    int b_stop = -1;
    if (ctl) {
        b_attach = devproc.write(ctl, attach_cmd, an, 0);
        b_start  = devproc.write(ctl, start_cmd, stn, 0);
        b_hold   = bhc_hold(tgt);
        b_stop   = (int)tgt->debug_stop_req;
        b_detach = devproc.write(ctl, detach_cmd, dn, 0);
        spoor_clunk(ctl);
    }
    birth_hold_target_free(tgt);
    TEST_ASSERT(ctl != NULL, "open the target's ctl (start)");
    TEST_EXPECT_EQ(b_attach, an, "attach returns n");
    TEST_EXPECT_EQ(b_start, stn, "start returns n");
    TEST_EXPECT_EQ(b_hold, BIRTH_HOLD_NONE, "start released the hold");
    TEST_EXPECT_EQ(b_stop, 0, "start left no stop behind");
    TEST_EXPECT_EQ(b_detach, dn, "detach returns n");

    // (c) an explicit detach releases.
    tgt = birth_hold_target(caller, BIRTH_HOLD_PARKED);
    TEST_ASSERT(tgt != NULL, "alloc a held target (detach)");
    ctl = open_ctl_for_pid(tgt->pid);
    long c_attach = 0, c_detach = 0;
    bool c_slot_free = false;
    u32 c_hold = BHC_UNSEEN;
    if (ctl) {
        c_attach    = devproc.write(ctl, attach_cmd, an, 0);
        c_detach    = devproc.write(ctl, detach_cmd, dn, 0);
        c_slot_free = tgt->debug_owner == NULL;
        c_hold      = bhc_hold(tgt);
        spoor_clunk(ctl);
    }
    birth_hold_target_free(tgt);
    TEST_ASSERT(ctl != NULL, "open the target's ctl (detach)");
    TEST_EXPECT_EQ(c_attach, an, "attach returns n");
    TEST_EXPECT_EQ(c_detach, dn, "detach returns n");
    TEST_ASSERT(c_slot_free, "detach freed the slot");
    TEST_EXPECT_EQ(c_hold, BIRTH_HOLD_NONE, "an explicit detach released the hold");

    // (d) the implicit release keeps the hold.
    tgt = birth_hold_target(caller, BIRTH_HOLD_PARKED);
    TEST_ASSERT(tgt != NULL, "alloc a held target (close)");
    ctl = open_ctl_for_pid(tgt->pid);
    long d_attach = 0;
    bool d_slot_free = false, d_alive_msg = false;
    u32 d_hold = BHC_UNSEEN;
    if (ctl) {
        d_attach = devproc.write(ctl, attach_cmd, an, 0);
        spoor_clunk(ctl);   // no detach: devproc_debug_release_cb's resume path
        d_slot_free = tgt->debug_owner == NULL;
        d_hold      = bhc_hold(tgt);
        d_alive_msg = tgt->group_exit_msg == NULL;
    }
    birth_hold_target_free(tgt);
    TEST_ASSERT(ctl != NULL, "open the target's ctl (close)");
    TEST_EXPECT_EQ(d_attach, an, "attach returns n");
    TEST_ASSERT(d_slot_free, "the close freed the slot");
    TEST_EXPECT_EQ(d_hold, BIRTH_HOLD_PARKED,
                   "closing the ctl fd without detach keeps the hold (the spawner's)");
    TEST_ASSERT(d_alive_msg, "an unmarked target is not terminated by the close");

    // (e) waitstop waits for a DEBUG stop, not for parked threads: a held target
    //     that no stop has converted is not stopped, and the owner's stop makes
    //     it so. Read through one pass of the scan waitstop polls, since the verb
    //     itself would wait here for a stop that never comes. The target has no
    //     threads, so the scan's parked test passes vacuously and only the stop
    //     flag can refuse it; held_spawn_parks (a) shows a real parked child with
    //     no stop pending.
    tgt = birth_hold_target(caller, BIRTH_HOLD_PARKED);
    TEST_ASSERT(tgt != NULL, "alloc a held target (waitstop)");
    ctl = open_ctl_for_pid(tgt->pid);
    long e_attach = 0, e_stop = 0, e_detach = 0;
    int e_held = -9, e_stopped = -9;
    if (ctl) {
        e_attach  = devproc.write(ctl, attach_cmd, an, 0);
        e_held    = devproc_debug_stop_state_for_test(tgt->pid, ctl);
        e_stop    = devproc.write(ctl, stop_cmd, sn, 0);
        e_stopped = devproc_debug_stop_state_for_test(tgt->pid, ctl);
        e_detach  = devproc.write(ctl, detach_cmd, dn, 0);
        spoor_clunk(ctl);
    }
    birth_hold_target_free(tgt);
    TEST_ASSERT(ctl != NULL, "open the target's ctl (waitstop)");
    TEST_EXPECT_EQ(e_attach, an, "attach returns n");
    TEST_EXPECT_EQ(e_held, 0,
                   "a held target no stop has converted is not debug-stopped: "
                   "its parked test passes, so only the stop flag refuses it");
    TEST_EXPECT_EQ(e_stop, sn, "the owner's stop returns n");
    TEST_EXPECT_EQ(e_stopped, 1, "the converted target is debug-stopped");
    TEST_EXPECT_EQ(e_detach, dn, "detach returns n");
}

// 8a-1b-beta: the run-control state machine (specs/debug_stop.tla, the model's
// RequestStop / StartResume / Confirm / ReleaseSlot). Drives it end-to-end via
// ctl writes on a SYNTHETIC (thread-less) target: with no threads to park, the
// stop-wait scan is VACUOUSLY "fully stopped" (no non-EXITING thread to wait
// for), so `stop` sets the flag + returns without blocking -- exercising the
// deliver + the slot-owner gate + the scan + the release-resume without needing
// a real EL0 thread parked at the tail (that park/resume is the SMP gate + the
// in-guest probe's job at 8a-1c). Proves the DeathWinsOverStop tail order + the
// register-then-observe park are the MODEL's job (debug_stop.tla, TLC-green);
// this pins the ctl surface + the flag mechanism + the NoStrand release.
void test_devproc_debug_stop_start_resume(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "test thread has a proc");
    struct Proc *caller = t->proc;

    const char attach_cmd[]   = "attach";
    const char stop_cmd[]     = "stop";
    const char start_cmd[]    = "start";
    const char waitstop_cmd[] = "waitstop";
    const char detach_cmd[]   = "detach";
    const long an  = (long)sizeof(attach_cmd) - 1;    // 6
    const long sn  = (long)sizeof(stop_cmd) - 1;      // 4
    const long stn = (long)sizeof(start_cmd) - 1;     // 5
    const long wn  = (long)sizeof(waitstop_cmd) - 1;  // 8
    const long dn  = (long)sizeof(detach_cmd) - 1;    // 6

    // (0) The bare deliver/resume flag mechanism (no ctl): proc_debug_stop_deliver
    //     sets the flag; proc_debug_resume clears it; resume is idempotent.
    struct Proc *flagt = proc_alloc();
    TEST_ASSERT(flagt != NULL, "alloc flag target");
    flagt->state = PROC_STATE_ALIVE;
    TEST_EXPECT_EQ((int)flagt->debug_stop_req, 0, "fresh Proc: no stop pending (KP_ZERO)");
    proc_debug_stop_deliver(flagt);
    TEST_EXPECT_EQ((int)flagt->debug_stop_req, 1, "deliver sets debug_stop_req");
    proc_debug_resume(flagt);
    TEST_EXPECT_EQ((int)flagt->debug_stop_req, 0, "resume clears debug_stop_req");
    proc_debug_resume(flagt);
    TEST_EXPECT_EQ((int)flagt->debug_stop_req, 0, "resume is idempotent (stays 0)");

    // (0') SA-1 -- proc_debug_fault_stop (the EC-path / hardware-fire deliver)
    //      gates the stop on debug_owner under g_proc_table_lock. A fire that
    //      raced a detach (owner already cleared) MUST be a no-op: it may not set
    //      debug_stop_req (else the target parks with no debugger left to resume it
    //      -> the strand; specs/debug_stop.tla StopImpliesOwned). With a live owner
    //      it delivers exactly like the ctl `stop` verb. `debug_owner` is only
    //      compared to NULL here, so any non-NULL identity token stands in for a
    //      live ctl fd (never dereferenced). Non-vacuous: an ungated fault-stop
    //      returns 1 + sets the flag on the no-owner leg.
    struct Spoor *owner_sentinel = (struct Spoor *)flagt;   // non-NULL; never deref'd
    flagt->debug_owner = NULL;                              // detached: a fire in the race window
    TEST_EXPECT_EQ((int)proc_debug_fault_stop(flagt), 0,
                   "fault-stop with no owner does not deliver (SA-1)");
    TEST_EXPECT_EQ((int)flagt->debug_stop_req, 0,
                   "fault-stop with no owner set no flag (SA-1: no strand)");
    flagt->debug_owner = owner_sentinel;                   // attached: a live debugger owns the slot
    TEST_EXPECT_EQ((int)proc_debug_fault_stop(flagt), 1,
                   "fault-stop with a live owner delivers");
    TEST_EXPECT_EQ((int)flagt->debug_stop_req, 1,
                   "fault-stop with a live owner set debug_stop_req");
    flagt->debug_owner = NULL;                             // restore before teardown
    proc_debug_resume(flagt);                              // clear the flag we just set

    flagt->state = PROC_STATE_ZOMBIE;
    proc_free(flagt);

    // A thread-less, caller-owned target the debugger attaches to.
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc run-control target");
    tgt->principal_id = caller->principal_id;   // owner -> attach authorized
    tgt->state        = PROC_STATE_ALIVE;
    proc_test_link(tgt);

    // (a) stop/start on a NON-attached target are refused (the slot-owner gate is
    //     stricter than the attach gate -- you must attach first).
    struct Spoor *pre = open_ctl_for_pid(tgt->pid);
    TEST_ASSERT(pre != NULL, "open target ctl (pre-attach)");
    TEST_EXPECT_EQ(devproc.write(pre, stop_cmd, sn, 0), (long)-1,
                   "stop without attach is refused (not the slot owner)");
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 0, "refused stop set no flag");
    TEST_EXPECT_EQ(devproc.write(pre, start_cmd, stn, 0), (long)-1,
                   "start without attach is refused");
    spoor_clunk(pre);

    // (b) attach, then the stop -> start cycle (thread-less -> stop returns n).
    struct Spoor *ctl = open_ctl_for_pid(tgt->pid);
    TEST_ASSERT(ctl != NULL, "open target ctl");
    TEST_EXPECT_EQ(devproc.write(ctl, attach_cmd, an, 0), an, "attach returns n");
    TEST_EXPECT_EQ((void *)tgt->debug_owner, (void *)ctl, "attach claims the slot");

    TEST_EXPECT_EQ(devproc.write(ctl, stop_cmd, sn, 0), sn,
                   "owner stop returns n (thread-less target is vacuously stopped)");
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 1, "stop set debug_stop_req");

    // waitstop on an already-stopped target returns n immediately.
    TEST_EXPECT_EQ(devproc.write(ctl, waitstop_cmd, wn, 0), wn,
                   "waitstop on a stopped target returns n");
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 1, "waitstop does not change the flag");

    TEST_EXPECT_EQ(devproc.write(ctl, start_cmd, stn, 0), stn, "start returns n");
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 0, "start cleared debug_stop_req (StartResume)");

    // (c) a NON-owner ctl cannot stop/start (a 2nd fd that never attached).
    struct Spoor *stranger = open_ctl_for_pid(tgt->pid);
    TEST_ASSERT(stranger != NULL, "open a 2nd (non-owner) ctl");
    TEST_EXPECT_EQ(devproc.write(ctl, stop_cmd, sn, 0), sn, "re-stop by the owner");
    TEST_EXPECT_EQ(devproc.write(stranger, start_cmd, stn, 0), (long)-1,
                   "a non-owner start is refused (slot-owner gate)");
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 1, "the non-owner start did NOT resume");
    spoor_clunk(stranger);

    // (d) detach while STOPPED resumes (ReleaseSlot -> NoStrand): the flag clears
    //     AND the slot frees in one step.
    TEST_EXPECT_EQ(devproc.write(ctl, detach_cmd, dn, 0), dn, "detach returns n");
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 0,
                   "detach-while-stopped resumes the target (debug_stop_req cleared)");
    TEST_EXPECT_EQ((void *)tgt->debug_owner, (void *)NULL, "detach freed the slot");

    // (e) the ctl-fd CLOSE path also resumes: re-attach + stop, then close the fd
    //     (no explicit detach) -- the handle-lifetime-tied release resumes.
    TEST_EXPECT_EQ(devproc.write(ctl, attach_cmd, an, 0), an, "re-attach");
    TEST_EXPECT_EQ(devproc.write(ctl, stop_cmd, sn, 0), sn, "stop again");
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 1, "stopped again");
    spoor_clunk(ctl);   // close -> devproc_close -> release + resume
    TEST_EXPECT_EQ((int)tgt->debug_stop_req, 0,
                   "ctl-fd close resumes the target (ReleaseSlot via the close hook)");
    TEST_EXPECT_EQ((void *)tgt->debug_owner, (void *)NULL, "close freed the slot");

    // (g) A step's wait ends when its slot is released: a detach from another
    //     thread of the debugger resumes the target, whose step trap then finds
    //     no owner and delivers no stop, so waiting for the re-stop would last
    //     until the target exits. /proc/<pid>/wait (ctl NULL) is not slot-bound.
    struct Spoor *gctl = open_ctl_for_pid(tgt->pid);
    long g_attach = 0, g_stop = 0, g_detach = 0;
    int g_owned = -9, g_released = -9, g_wait = -9;
    if (gctl) {
        g_attach   = devproc.write(gctl, attach_cmd, an, 0);
        g_stop     = devproc.write(gctl, stop_cmd, sn, 0);
        g_owned    = devproc_wait_state_for_test(tgt->pid, caller, gctl);
        g_detach   = devproc.write(gctl, detach_cmd, dn, 0);
        g_released = devproc_wait_state_for_test(tgt->pid, caller, gctl);
        g_wait     = devproc_wait_state_for_test(tgt->pid, caller, NULL);
        spoor_clunk(gctl);
    }

    // (f) A dying target is gone to stop and waitstop: its stop will never take
    //     and the stopped-only surface refuses it, so the scan they poll ends
    //     the wait instead of counting threads -- a dying Proc's closer no
    //     longer parks for a stop (DEBUG-FS-DESIGN 5g), and waiting for it
    //     would last the whole exit close. Thread-less, the target passes the
    //     parked test vacuously, so only its death can end the wait early.
    struct Spoor *dctl = open_ctl_for_pid(tgt->pid);
    long f_attach = 0, f_stop = 0;
    int f_live = -9, f_dying = -9, f_step_live = -9, f_step = -9, f_wait = -9;
    if (dctl) {
        f_attach    = devproc.write(dctl, attach_cmd, an, 0);
        f_stop      = devproc.write(dctl, stop_cmd, sn, 0);
        f_live      = devproc_debug_stop_state_for_test(tgt->pid, dctl);
        f_step_live = devproc_wait_state_for_test(tgt->pid, caller, dctl);
        __atomic_store_n(&tgt->group_exit_msg, "killed", __ATOMIC_RELEASE);
        f_dying     = devproc_debug_stop_state_for_test(tgt->pid, dctl);
        f_step      = devproc_wait_state_for_test(tgt->pid, caller, dctl);
        f_wait      = devproc_wait_state_for_test(tgt->pid, caller, NULL);
        spoor_clunk(dctl);   // the close releases the slot and resumes
    }

    // Both legs are recorded: release the target before their verdicts, so a
    // failing one leaves nothing linked.
    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_ASSERT(gctl != NULL, "open target ctl (step wait)");
    TEST_EXPECT_EQ(g_attach, an, "attach returns n (step wait)");
    TEST_EXPECT_EQ(g_stop, sn, "stop returns n (step wait)");
    TEST_EXPECT_EQ(g_owned, 1, "the owned, stopped target reads stopped to the step's scan");
    TEST_EXPECT_EQ(g_detach, dn, "detach returns n (step wait)");
    TEST_EXPECT_EQ(g_released, 2, "the released slot ends the step's wait");
    TEST_EXPECT_EQ(g_wait, 0,
                   "the resumed target reads not-yet to /proc/<pid>/wait, which the slot does not bind");
    // The scan's state only ends the wait through its verdict: a released slot
    // must END it, where a live, not-yet-stopped target polls on.
    int v_released = devproc_wait_verdict_for_test(2);
    int v_gone     = devproc_wait_verdict_for_test(-1);
    int v_stopped  = devproc_wait_verdict_for_test(1);
    int v_denied   = devproc_wait_verdict_for_test(-2);
    int v_notyet   = devproc_wait_verdict_for_test(0);
    TEST_EXPECT_EQ(v_released, 3,
                   "the released slot's verdict ends the step's wait, apart from an exit");
    TEST_EXPECT_EQ(v_gone, 0, "a gone target's verdict ends the wait");
    TEST_EXPECT_EQ(v_stopped, 1, "a stopped target's verdict ends it stopped");
    TEST_EXPECT_EQ(v_denied, -T_E_ACCES, "a denied scan's verdict ends it refused (EACCES)");
    TEST_ASSERT(v_notyet != 1 && v_notyet != 0 && v_notyet != -1 && v_notyet != v_released,
                "a live target not yet stopped polls on");
    // And the step write answers each verdict: only a re-stop completes the step.
    TEST_EXPECT_EQ(devproc_step_result_for_test(v_stopped, 5L), 5L,
                   "a re-stopped target completes the step");
    TEST_EXPECT_EQ(devproc_step_result_for_test(v_gone, 5L), (long)(-T_E_SRCH),
                   "a step whose target is gone fails ESRCH");
    TEST_EXPECT_EQ(devproc_step_result_for_test(v_released, 5L), (long)(-T_E_SRCH),
                   "a step whose slot was released fails ESRCH, never success");
    TEST_EXPECT_EQ(devproc_step_result_for_test(v_denied, 5L), (long)-T_E_ACCES, "a denied step fails (EACCES)");

    TEST_ASSERT(dctl != NULL, "open target ctl (dying)");
    TEST_EXPECT_EQ(f_attach, an, "attach returns n (dying)");
    TEST_EXPECT_EQ(f_stop, sn, "stop returns n (dying)");
    TEST_EXPECT_EQ(f_live, 1, "the stopped target reads stopped while its group lives");
    TEST_EXPECT_EQ(f_dying, -1, "the dying target reads gone, which ends the wait");
    TEST_EXPECT_EQ(f_step_live, 1,
                   "the stopped target reads stopped to the step's scan while it lives");
    TEST_EXPECT_EQ(f_step, -1, "the dying target is gone to the step's wait too");
    TEST_EXPECT_EQ(f_wait, 0, "/proc/<pid>/wait still waits for a dying target's exit");

    // (F3, #95-audit; F-4) devproc_focus_thread selection: a matched, live in-list
    // focus is returned; a NULL / foreign / exiting focus falls back to main, the
    // oldest thread not exiting -- the TAIL of the head-inserted list, never the
    // head -- and NULL when every thread is exiting. The deterministic twin of the
    // /ambush-probe stage-C multi-M E2E (the kproc harness cannot reproduce a real
    // off-main fault-stop). Revert-probes: a loop that returns main regardless of
    // match fails the head-focus leg; the pre-F-4 head fallback fails the NULL,
    // foreign and exited legs. The selection reads only pointer identity,
    // ->next_in_proc and ->state, so two stack Threads with those set suffice (NOT
    // `= {0}`: a large struct Thread zero-init would emit a memset the
    // freestanding kernel does not link). ft is never linked into the proc table;
    // the lock is the selector's contract. Recorded under it, asserted after the
    // stack Threads are unlinked.
    struct Proc *ft = proc_alloc();
    TEST_ASSERT(ft != NULL, "alloc focus-select target");
    ft->state = PROC_STATE_ALIVE;
    struct Thread fhth, fmth;
    fhth.proc = ft;  fmth.proc = ft;
    fhth.state = THREAD_RUNNABLE;  fmth.state = THREAD_RUNNABLE;
    fhth.next_in_proc = &fmth;  fmth.next_in_proc = NULL;
    struct Thread *sel[8];
    irq_state_t fs = proc_threads_lock(ft);
    struct Thread *ft_saved = ft->threads;   // NULL for a fresh proc_alloc
    ft->threads = &fhth;                       // head = fhth (newest), tail = fmth (main)
    ft->debug_focus_thread = NULL;   sel[0] = devproc_focus_thread(ft);
    ft->debug_focus_thread = &fhth;  sel[1] = devproc_focus_thread(ft);
    ft->debug_focus_thread = &fmth;  sel[2] = devproc_focus_thread(ft);
    ft->debug_focus_thread = t;      sel[3] = devproc_focus_thread(ft);   // t->proc != ft
    fhth.state = THREAD_EXITING;
    ft->debug_focus_thread = NULL;   sel[4] = devproc_focus_thread(ft);
    ft->debug_focus_thread = &fhth;  sel[5] = devproc_focus_thread(ft);
    fhth.state = THREAD_RUNNABLE;  fmth.state = THREAD_EXITING;
    ft->debug_focus_thread = NULL;   sel[6] = devproc_focus_thread(ft);
    fhth.state = THREAD_EXITING;     sel[7] = devproc_focus_thread(ft);
    ft->threads = ft_saved;        // unlink the stack Threads before free
    ft->debug_focus_thread = NULL;
    proc_threads_unlock(ft, fs);
    ft->state = PROC_STATE_ZOMBIE;
    proc_free(ft);
    TEST_ASSERT(sel[0] == &fmth, "focus NULL -> main (the oldest thread), not the head");
    TEST_ASSERT(sel[1] == &fhth, "in-list focus -> that thread (not main)");
    TEST_ASSERT(sel[2] == &fmth, "focus on main -> main");
    TEST_ASSERT(sel[3] == &fmth, "foreign focus -> main (the validation is load-bearing)");
    TEST_ASSERT(sel[4] == &fmth, "newest thread exited, focus NULL -> main (F-4)");
    TEST_ASSERT(sel[5] == &fmth, "focus on an exited thread -> main, never the exited thread");
    TEST_ASSERT(sel[6] == &fhth, "main exited -> the oldest thread still live");
    TEST_ASSERT(sel[7] == NULL, "every thread exited -> NULL (each caller refuses it)");
}

// 8a-2c F1: a whole-Proc stop SUPERSEDES an in-flight single-step. proc_debug_
// stop_deliver clears every thread's debug_ss_armed + debug_stepover_va, so a step
// that a peer's bp/wp fire (or a detach/re-attach) interrupted before its own EC
// 0x32 does NOT leak a spurious SPSR.SS into the next resume (a phantom
// one-instruction stop after a `continue`). A minimal synthetic head thread
// carries the pending step; no kstack/trapframe needed (F1 touches only the two
// step flags). Non-vacuous: pre-fix the deliver left debug_ss_armed set.
// A detach, or the ctl-fd close's release, cancels a pending step as a
// whole-Proc stop does (8a-2c F1): left armed, the head's step trap would stop
// the target for whoever attached next, before it asked. A zeroed stack Thread
// carries the armed step; the target is linked so its ctl resolves.
void test_devproc_debug_release_cancels_step(void) {
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc release-cancel target");
    tgt->principal_id = tt->proc->principal_id;   // owner -> attach authorized
    tgt->state        = PROC_STATE_ALIVE;
    struct Thread th;
    for (size_t i = 0; i < sizeof(th); i++) ((u8 *)&th)[i] = 0;
    th.magic        = THREAD_MAGIC;
    th.state        = THREAD_SLEEPING;
    th.next_in_proc = NULL;
    tgt->threads    = &th;
    proc_test_link(tgt);

    const char attach_cmd[] = "attach";
    const char detach_cmd[] = "detach";
    const long an = (long)sizeof(attach_cmd) - 1;
    const long dn = (long)sizeof(detach_cmd) - 1;
    long a1 = -9, d1 = -9, a2 = -9;
    bool det_ss = true, det_va = true, rel_ss = true, rel_va = true;
    struct Spoor *c1 = open_ctl_for_pid(tgt->pid);
    if (c1) {
        a1 = devproc.write(c1, attach_cmd, an, 0);
        th.debug_ss_armed    = true;          // a step in flight...
        th.debug_stepover_va = 0xBEEF000ull;  // ...over this bp
        d1 = devproc.write(c1, detach_cmd, dn, 0);
        det_ss = th.debug_ss_armed;
        det_va = th.debug_stepover_va != 0;
        spoor_clunk(c1);
    }
    struct Spoor *c2 = open_ctl_for_pid(tgt->pid);
    if (c2) {
        a2 = devproc.write(c2, attach_cmd, an, 0);
        th.debug_ss_armed    = true;
        th.debug_stepover_va = 0xBEEF000ull;
        spoor_clunk(c2);   // no detach: the close hook's release
        rel_ss = th.debug_ss_armed;
        rel_va = th.debug_stepover_va != 0;
    }
    proc_test_unlink(tgt);
    tgt->threads = NULL;              // un-dangle before proc_free
    tgt->state   = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_ASSERT(c1 != NULL && c2 != NULL, "open the target's ctl twice");
    TEST_EXPECT_EQ(a1, an, "attach returns n");
    TEST_EXPECT_EQ(d1, dn, "detach returns n");
    TEST_ASSERT(!det_ss && !det_va, "a detach cancels the pending step");
    TEST_EXPECT_EQ(a2, an, "a re-attach returns n");
    TEST_ASSERT(!rel_ss && !rel_va, "the ctl-fd close's release cancels the pending step");
}

void test_devproc_debug_step_cancel_on_stop(void) {
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc step-cancel target");
    tgt->state = PROC_STATE_ALIVE;

    struct Thread th;
    for (size_t i = 0; i < sizeof(th); i++) ((u8 *)&th)[i] = 0;
    th.magic             = THREAD_MAGIC;
    th.state             = THREAD_SLEEPING;
    th.next_in_proc      = NULL;
    th.debug_ss_armed    = true;          // a single-step is in flight...
    th.debug_stepover_va = 0xBEEF000ull;  // ...over this bp
    tgt->threads         = &th;

    // A whole-Proc stop (the raw deliver -- the cancel walk lives in it) must
    // cancel the pending step. proc_debug_stop_deliver's g_proc_table_lock contract
    // is satisfied vacuously here (a fresh synthetic Proc, single-threaded harness,
    // no concurrent thread-list mutation -- the same direct call the section-0 leg
    // of debug_stop_start_resume uses). Capture BEFORE cleanup/assert (the kregs
    // lesson: a returning TEST_ASSERT would strand tgt with a dangling stack thread).
    proc_debug_stop_deliver(tgt);
    int ss_cleared = (th.debug_ss_armed == false);
    int va_cleared = (th.debug_stepover_va == 0);
    int req_set    = (int)tgt->debug_stop_req;

    tgt->threads = NULL;              // un-dangle before proc_free
    tgt->state   = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_EXPECT_EQ(ss_cleared, 1, "F1: a whole-Proc stop clears debug_ss_armed (step superseded)");
    TEST_EXPECT_EQ(va_cleared, 1, "F1: a whole-Proc stop clears debug_stepover_va");
    TEST_EXPECT_EQ(req_set,    1, "the deliver still set debug_stop_req");
}

// 8a-1b-gamma: /proc/<pid>/mem -- cross-Proc user memory RW (I-39; DEBUG-FS 4.5).
// Two layers: (1) the raw mmu_cross_proc_read/write resolver against a real Proc
// pgtable (RW read+write land; an RO leaf write is REFUSED [I-12 W^X / I-36 Image
// cache]; a non-resident VA -> 0, no fault-in); (2) the devproc mem-file path
// (the I-39 owner gate + the stopped-only gate + the copy) on a SYNTHETIC
// thread-less target -- debug_stop_req=1 with no threads is vacuously fully
// stopped, so the full walk_cb runs without a real EL0 thread parked at the tail
// (the in-guest E2E on a genuinely-parked target is 8a-1c).
void test_devproc_debug_mem(void) {
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");
    struct Proc *caller = tt->proc;

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc mem target (with a real pgtable_root)");
    TEST_ASSERT(tgt->as && tgt->as->pgtable_root != 0, "target has a pgtable_root");
    tgt->principal_id = caller->principal_id;   // owner -> I-39 authorized
    tgt->state        = PROC_STATE_ALIVE;

    const u64 RW_VA     = 0x20000000ull;   // 512 MiB, user-half
    const u64 RO_VA     = 0x20001000ull;   // + one page
    const u64 GAP_VA    = 0x20002000ull;   // + two pages: never mapped (a hole)
    const u64 DEV_VA    = 0x20003000ull;   // a device window behind the Device attribute
    const u64 DEVWB_VA  = 0x20004000ull;   // the same device address behind Normal-WB (a cached host-memory window)
    const u64 DEVNC_VA  = 0x20005000ull;   // ... and behind Normal-NC (a write-combining one)
    const u64 RAMDEV_VA = 0x20006000ull;   // the RW page again, behind the Device attribute
    const u64 DEV2_VA   = 0x20007000ull;   // a device window directly after that RAM page

    struct page *rw_pg = alloc_pages(0, KP_ZERO);
    struct page *ro_pg = alloc_pages(0, KP_ZERO);
    TEST_ASSERT(rw_pg && ro_pg, "alloc backing pages");
    paddr_t rw_pa = page_to_pa(rw_pg), ro_pa = page_to_pa(ro_pg);
    paddr_t dev_pa = (paddr_t)gic_dist_pa();
    bool exempt = proc_resource_exempt(tgt);
    u8 *rw_kva = (u8 *)pa_to_kva(rw_pa);
    u8 *ro_kva = (u8 *)pa_to_kva(ro_pa);
    for (int i = 0; i < 64; i++) { rw_kva[i] = (u8)(0xA0 + i); ro_kva[i] = (u8)(0x50 + i); }
    // No CPU ever loads this tree, so a leaf whose attribute does not suit what
    // is behind it has no effect beyond what the resolver reads from it.
    TEST_EXPECT_EQ(mmu_install_user_pte(tgt->as, exempt, RW_VA, rw_pa, VMA_PROT_RW,   false), 0, "map RW page");
    TEST_EXPECT_EQ(mmu_install_user_pte(tgt->as, exempt, RO_VA, ro_pa, VMA_PROT_READ, false), 0, "map RO page");
    TEST_EXPECT_EQ(mmu_install_user_pte(tgt->as, exempt, DEV_VA,  dev_pa, VMA_PROT_RW, true), 0, "map a device leaf");
    TEST_EXPECT_EQ(mmu_install_user_pte(tgt->as, exempt, DEV2_VA, dev_pa, VMA_PROT_RW, true), 0, "map a second device leaf");
    TEST_EXPECT_EQ(mmu_install_user_pte_attr(tgt->as, NULL, exempt, DEVWB_VA, dev_pa, VMA_PROT_RW, MAIR_IDX_NORMAL_WB), 0,
                   "map the device address behind Normal-WB");
    TEST_EXPECT_EQ(mmu_install_user_pte_attr(tgt->as, NULL, exempt, DEVNC_VA, dev_pa, VMA_PROT_RW, MAIR_IDX_NORMAL_NC), 0,
                   "map the device address behind Normal-NC");
    TEST_EXPECT_EQ(mmu_install_user_pte(tgt->as, exempt, RAMDEV_VA, rw_pa, VMA_PROT_RW, true), 0,
                   "map the RW page behind the Device attribute");

    // --- Layer 1: the raw cross-Proc resolver ---
    paddr_t root = tgt->as->pgtable_root;
    u8 buf[64], wbuf[64];
    long got = mmu_cross_proc_read(root, RW_VA, buf, 64);
    TEST_EXPECT_EQ(got, 64L, "cross_proc_read reads the RW page span");
    bool match = true; for (int i = 0; i < 64; i++) if (buf[i] != (u8)(0xA0 + i)) match = false;
    TEST_ASSERT(match, "cross_proc_read returns the RW page bytes");

    for (int i = 0; i < 64; i++) wbuf[i] = (u8)(0x11 + i);
    TEST_EXPECT_EQ(mmu_cross_proc_write(root, RW_VA, wbuf, 64), 64L, "cross_proc_write writes the RW page");
    match = true; for (int i = 0; i < 64; i++) if (rw_kva[i] != (u8)(0x11 + i)) match = false;
    TEST_ASSERT(match, "cross_proc_write landed the bytes in the target page");

    // RO leaf: read OK, write REFUSED (W^X / Image cache) + the page untouched.
    TEST_EXPECT_EQ(mmu_cross_proc_read(root, RO_VA, buf, 64), 64L, "cross_proc_read reads an RO page");
    TEST_EXPECT_EQ(mmu_cross_proc_write(root, RO_VA, wbuf, 64), 0L, "cross_proc_write REFUSES an RO leaf");
    TEST_ASSERT(ro_kva[0] == 0x50, "the RO page was NOT modified by the refused write");

    // A non-resident VA -> 0 (not resident; no fault-in).
    TEST_EXPECT_EQ(mmu_cross_proc_read(root,  GAP_VA, buf,  64), 0L, "read of a hole returns 0");
    TEST_EXPECT_EQ(mmu_cross_proc_write(root, GAP_VA, wbuf, 64), 0L, "write of a hole returns 0");

    // A device window is refused like a hole, both ways: it has no RAM behind
    // it, so there is nothing in the direct map to copy from or to.
    TEST_ASSERT(!phys_pa_is_ram(dev_pa) && phys_pa_is_ram(rw_pa),
                "premise: the distributor is not RAM and an allocated page is");
    TEST_EXPECT_EQ(mmu_cross_proc_read(root,  DEV_VA, buf,  64), 0L, "read of a device leaf returns 0");
    TEST_EXPECT_EQ(mmu_cross_proc_write(root, DEV_VA, wbuf, 64), 0L, "write of a device leaf returns 0");

    // What decides is the address, not the leaf's memory attribute: a device
    // address behind a Normal attribute is refused, and RAM behind the Device
    // attribute is served.
    TEST_EXPECT_EQ(mmu_cross_proc_read(root,  DEVWB_VA, buf,  64), 0L, "read of a device address behind Normal-WB returns 0");
    TEST_EXPECT_EQ(mmu_cross_proc_write(root, DEVWB_VA, wbuf, 64), 0L, "write of a device address behind Normal-WB returns 0");
    TEST_EXPECT_EQ(mmu_cross_proc_read(root,  DEVNC_VA, buf,  64), 0L, "read of a device address behind Normal-NC returns 0");
    TEST_EXPECT_EQ(mmu_cross_proc_write(root, DEVNC_VA, wbuf, 64), 0L, "write of a device address behind Normal-NC returns 0");
    for (int i = 0; i < 64; i++) buf[i] = 0;
    TEST_EXPECT_EQ(mmu_cross_proc_read(root, RAMDEV_VA, buf, 64), 64L, "read of RAM behind the Device attribute returns the bytes");
    match = true; for (int i = 0; i < 64; i++) if (buf[i] != (u8)(0x11 + i)) match = false;
    TEST_ASSERT(match, "RAM behind the Device attribute reads as the RW page");

    // A copy that runs off a page stops at the first page it may not touch.
    // Control first: across two RAM pages it does not stop.
    const u64 EDGE = PAGE_SIZE - 32;
    TEST_EXPECT_EQ(mmu_cross_proc_read(root, RW_VA + EDGE, buf, 64), 64L, "control: a read across two RAM pages is whole");
    TEST_EXPECT_EQ(mmu_cross_proc_read(root, RO_VA + EDGE, buf, 64), 32L, "a read that runs into a hole is short at the boundary");
    TEST_EXPECT_EQ(mmu_cross_proc_read(root, RAMDEV_VA + EDGE, buf, 64), 32L, "a read that runs into a device window is short at the boundary");
    TEST_EXPECT_EQ(mmu_cross_proc_write(root, RAMDEV_VA + EDGE, wbuf, 64), 32L, "a write that runs into a device window is short at the boundary");
    TEST_ASSERT(rw_kva[EDGE] == wbuf[0] && rw_kva[PAGE_SIZE - 1] == wbuf[31], "the short write landed its first 32 bytes");

    // --- Layer 2: the devproc mem-file path (I-39 + stopped-only) ---
    // The mem path needs authority and a stopped target but NOT the debug-owner
    // slot, so a caller that never attached reaches it -- which is why it carries
    // its own taint stamp rather than leaning on the attach's. Every result here
    // is SAMPLED and judged after the cleanup below: an assertion placed between
    // the link and proc_free returns on failure with a LINKED, ALIVE, spoor-open
    // Proc and two pages still held, and the next test to call wait_pid then
    // wedges the entire boot instead of reporting this one red. Measured -- that
    // is exactly what the mem-stamp sabotage leg did.
    proc_test_link(tgt);
    struct Spoor *mem = open_mem_for_pid(tgt->pid);
    bool caller_plain = !(caller->caps & (CAP_HOSTOWNER | CAP_DEBUG));
    long ns_read = -99, ns_write = -99, st_read = -99, st_write = -99, dev_write = -99;
    long hole_read = -99, dev_read = -99, devwb_read = -99, edge_read = -99, other_read = -99;
    long nd_control = -99, nd_read = -99, nd_write = -99;
    bool st_match = false, mem_untainted_before = false, mem_tainted_after = false;
    u8 st_landed = 0, nd_landed = 0;
    if (mem) {
        // NOT stopped -> refused (stopped-only; DEBUG-FS 3).
        tgt->debug_stop_req = 0;
        ns_read  = devproc.read(mem, buf, 64, (s64)RW_VA);
        ns_write = devproc.write(mem, wbuf, 64, (s64)RW_VA);

        // Stopped (thread-less -> vacuously fully-stopped) -> read/write work.
        tgt->debug_stop_req = 1;
        st_read = devproc.read(mem, buf, 64, (s64)RW_VA);
        st_match = true; for (int i = 0; i < 64; i++) if (buf[i] != (u8)(0x11 + i)) st_match = false;   // the layer-1 write

        // The refused device write comes BEFORE the taint is sampled clear: a
        // write that moved no byte stamps nothing.
        for (int i = 0; i < 64; i++) wbuf[i] = (u8)(0x77 + i);
        dev_write = devproc.write(mem, wbuf, 64, (s64)DEV_VA);
        mem_untainted_before =
            (__atomic_load_n(&tgt->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED) == 0;
        st_write  = devproc.write(mem, wbuf, 64, (s64)RW_VA);
        st_landed = rw_kva[0];
        mem_tainted_after =
            (__atomic_load_n(&tgt->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED) != 0;
        hole_read  = devproc.read(mem, buf, 64, (s64)GAP_VA);
        dev_read   = devproc.read(mem, buf, 64, (s64)DEV_VA);
        devwb_read = devproc.read(mem, buf, 64, (s64)DEVWB_VA);
        edge_read  = devproc.read(mem, buf, 64, (s64)(RAMDEV_VA + EDGE));

        // Non-owner (a target owned by a different principal; caller has no debug
        // cap) -> refused even while stopped (I-39).
        tgt->principal_id = (caller->principal_id == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
        other_read = devproc.read(mem, buf, 64, (s64)RW_VA);

        // The dump seal refuses the READ direction only (DEBUG-FS-DESIGN 3.2): reading
        // memory is extraction; writing it is control and answers to NOTRACE. LAST,
        // because the bit is one-way. Back to the owner, still stopped, with a positive
        // control one variable away from the seal.
        tgt->principal_id = caller->principal_id;
        nd_control = devproc.read(mem, buf, 64, (s64)RW_VA);
        proc_seal(tgt, PROC_FLAG_NODUMP);
        nd_read = devproc.read(mem, buf, 64, (s64)RW_VA);
        for (int i = 0; i < 64; i++) wbuf[i] = (u8)(0x33 + i);
        nd_write  = devproc.write(mem, wbuf, 64, (s64)RW_VA);
        nd_landed = rw_kva[0];
        spoor_clunk(mem);
    }

    // Cleanup: free MY backing pages (proc_pgtable_destroy leaves leaf data pages
    // to the VMA layer), then the tree via proc_free.
    proc_test_unlink(tgt);
    free_pages(rw_pg, 0);
    free_pages(ro_pg, 0);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_ASSERT(mem != NULL, "open /proc/<pid>/mem");
    TEST_EXPECT_EQ(ns_read,  (long)-1, "mem read of a NOT-stopped target is refused");
    TEST_EXPECT_EQ(ns_write, (long)-1, "mem write of a NOT-stopped target is refused");
    TEST_EXPECT_EQ(st_read, 64L, "mem read of a stopped target returns the bytes");
    TEST_ASSERT(st_match, "mem read returns the RW page bytes");
    TEST_EXPECT_EQ(dev_write, 0L, "mem write of a device window returns 0");
    TEST_ASSERT(mem_untainted_before, "premise: the mem target was untainted before the write, the refused device write included");
    TEST_EXPECT_EQ(st_write, 64L, "mem write of a stopped target");
    TEST_ASSERT(st_landed == 0x77, "mem write landed in the target page");
    TEST_ASSERT(mem_tainted_after, "a mem WRITE stamps the debug taint on the target");
    TEST_EXPECT_EQ(hole_read, 0L, "mem read of a hole returns 0");
    TEST_EXPECT_EQ(dev_read, 0L, "mem read of a device window returns 0");
    TEST_EXPECT_EQ(devwb_read, 0L, "mem read of a device address behind Normal-WB returns 0");
    TEST_EXPECT_EQ(edge_read, 32L, "mem read that runs into a device window is short at the boundary");
    TEST_ASSERT(caller_plain, "test caller lacks CAP_HOSTOWNER/CAP_DEBUG (the denied case is meaningful)");
    TEST_EXPECT_EQ(other_read, (long)-T_E_ACCES, "mem read by a non-owner (no CAP_DEBUG) is refused (I-39, EACCES)");
    TEST_EXPECT_EQ(nd_control, 64L, "control: the owner's mem read of a stopped target returns the bytes");
    TEST_EXPECT_EQ(nd_read, (long)-T_E_ACCES, "the dump seal refuses a mem READ (EACCES)");
    TEST_EXPECT_EQ(nd_write, 64L, "the dump seal does not refuse a mem WRITE -- that is control, NOTRACE's");
    TEST_ASSERT(nd_landed == 0x33, "the mem write to the NODUMP target landed");
}

// The mem copy never waits for the target space's lock inside the table-lock
// hold (DEBUG-FS-DESIGN 3.2, vote 132). `found` runs as each walk finds the
// target, before its gates: it counts the walk and, while a leg wants the space
// busy, takes the space's lock -- the real lock, so the copy's try really fails,
// as it would against a sibling's clone (no gate takes that lock). `dropped`
// gives it back from the caller's wait point, and `waited` runs after the wait,
// before the unpin. Each leg reads where the wait ran (interrupts masked means a
// table-lock hold, which is always taken irqsave; the same probe under the hold
// is the control), how many walks and waits the read took, and the space's
// references at the drop and after the wait (the pin) and after the read
// (balanced).
static struct Proc      *g_mb_target;
static struct AddrSpace *g_mb_holding;
static u32  g_mb_busy_left, g_mb_walks, g_mb_drops, g_mb_waits;
static bool g_mb_held_masked, g_mb_drop_masked, g_mb_lift_stop, g_mb_unlink;
static int  g_mb_drop_refs, g_mb_wait_refs;

static void mb_found(struct Proc *target) {
    g_mb_walks++;
    g_mb_held_masked = irqs_masked();
    if (g_mb_busy_left == 0) return;
    g_mb_busy_left--;
    spin_lock(&target->as->lock);
    g_mb_holding = target->as;
}

static void mb_dropped(struct AddrSpace *as) {
    g_mb_drops++;
    if (irqs_masked()) g_mb_drop_masked = true;
    g_mb_drop_refs = addrspace_ref_count(as);
    if (g_mb_lift_stop) g_mb_target->debug_stop_req = 0;   // a resume in the gap
    if (g_mb_holding == as) { g_mb_holding = NULL; spin_unlock(&as->lock); }
    if (g_mb_unlink) proc_test_unlink(g_mb_target);         // gone in the gap
}

static void mb_waited(struct AddrSpace *as) {
    g_mb_waits++;
    g_mb_wait_refs = addrspace_ref_count(as);
}

// A dying target can be stopped for its debugger in a wait of its last drops, when it has left its
// address space (ARCH 7.9): its memory is not there, and asking for it ends nothing.
void test_devproc_mem_of_a_target_that_left(void) {
    struct Thread *tt = current_thread();
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL && tgt->as, "alloc the mem target");
    tgt->principal_id   = tt->proc->principal_id;
    tgt->state          = PROC_STATE_ALIVE;
    tgt->debug_stop_req = 1;
    proc_test_link(tgt);
    struct Spoor *mem = open_mem_for_pid(tgt->pid);
    u8 buf[8] = { 0 };
    const long there = mem ? devproc.read(mem, buf, sizeof(buf), 0x20000000) : -2;
    struct AddrSpace *own = tgt->as;
    tgt->as = NULL;
    const long left = mem ? devproc.read(mem, buf, sizeof(buf), 0x20000000) : -2;
    tgt->as = own;
    if (mem) spoor_clunk(mem);
    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);
    TEST_ASSERT(mem != NULL, "its mem file opens");
    TEST_EXPECT_EQ(there, 0L, "control: a hole in a space reads short");
    TEST_EXPECT_EQ(left, -1L, "no space is no memory");
}

void test_devproc_mem_waits_outside_the_hold(void) {
    // control, busy once, busy always, stop lifted in the gap, busy once on a write,
    // gone in the gap
    enum { LEGS = 6 };
    static const u32  busy[LEGS] = { 0, 1, 100, 1, 1, 1 };
    static const bool lift[LEGS] = { false, false, false, true, false, false };
    static const bool wr[LEGS]   = { false, false, false, false, true, false };
    static const bool gone[LEGS] = { false, false, false, false, false, true };
    long got[LEGS];
    u32  walks[LEGS], drops[LEGS], waits[LEGS];
    bool held_masked[LEGS], drop_masked[LEGS], bytes_ok[LEGS], stranded[LEGS];
    bool untainted_before_write = false;
    int  refs_before[LEGS], drop_refs[LEGS], wait_refs[LEGS], refs_after[LEGS];
    u8   buf[64], wbuf[64];

    // The premise of the wait's probe: this thread runs unmasked outside any hold.
    bool outside_masked = irqs_masked();
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL && tgt->as, "alloc the mem target");
    tgt->principal_id = tt->proc->principal_id;   // owner -> I-39 authorized
    tgt->state        = PROC_STATE_ALIVE;

    const u64 VA = 0x20000000ull;
    struct page *pg = alloc_pages(0, KP_ZERO);
    if (!pg) { tgt->state = PROC_STATE_ZOMBIE; proc_free(tgt); }
    TEST_ASSERT(pg != NULL, "alloc the backing page");
    u8 *kva = (u8 *)pa_to_kva(page_to_pa(pg));
    for (int i = 0; i < 64; i++) kva[i] = (u8)(0xC0 + i);
    int map_rc = mmu_install_user_pte(tgt->as, proc_resource_exempt(tgt), VA,
                                      page_to_pa(pg), VMA_PROT_RW, false);
    proc_test_link(tgt);
    struct Spoor *mem = open_mem_for_pid(tgt->pid);

    g_mb_target = tgt;
    for (int l = 0; l < LEGS; l++) {
        tgt->debug_stop_req = 1;
        g_mb_busy_left   = busy[l];
        g_mb_lift_stop   = lift[l];
        g_mb_unlink      = gone[l];
        g_mb_walks       = 0;
        g_mb_drops       = 0;
        g_mb_waits       = 0;
        g_mb_held_masked = false;
        g_mb_drop_masked = false;
        g_mb_drop_refs   = -1;
        g_mb_wait_refs   = -1;
        refs_before[l]   = addrspace_ref_count(tgt->as);
        for (int i = 0; i < 64; i++) { buf[i] = 0; wbuf[i] = (u8)(0x10 * l + i); }
        if (wr[l])
            untainted_before_write =
                (__atomic_load_n(&tgt->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED) == 0;
        devproc_mem_test_set_hooks(mb_found, mb_dropped, mb_waited);
        if (!mem)       got[l] = -2;
        else if (wr[l]) got[l] = devproc.write(mem, wbuf, 64, (s64)VA);
        else            got[l] = devproc.read(mem, buf, 64, (s64)VA);
        devproc_mem_test_set_hooks(NULL, NULL, NULL);
        if (gone[l]) proc_test_link(tgt);
        // A walk that took the lock and then did not report it busy would leave
        // it held, and the next leg's take would never return.
        stranded[l] = g_mb_holding != NULL;
        if (g_mb_holding) { spin_unlock(&g_mb_holding->lock); g_mb_holding = NULL; }
        walks[l]       = g_mb_walks;
        drops[l]       = g_mb_drops;
        waits[l]       = g_mb_waits;
        held_masked[l] = g_mb_held_masked;
        drop_masked[l] = g_mb_drop_masked;
        drop_refs[l]   = g_mb_drop_refs;
        wait_refs[l]   = g_mb_wait_refs;
        refs_after[l]  = addrspace_ref_count(tgt->as);
        bool ok = true;
        for (int i = 0; i < 64; i++)
            if (wr[l] ? kva[i] != (u8)(0x10 * l + i) : buf[i] != kva[i]) ok = false;
        bytes_ok[l] = ok;
    }
    g_mb_target = NULL;
    bool tainted = (__atomic_load_n(&tgt->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED) != 0;

    if (mem) spoor_clunk(mem);
    proc_test_unlink(tgt);
    free_pages(pg, 0);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_ASSERT(!outside_masked, "premise: the test thread runs with interrupts unmasked");
    TEST_EXPECT_EQ(map_rc, 0, "map the target's page");
    TEST_ASSERT(mem != NULL, "open /proc/<pid>/mem");
    for (int l = 0; l < LEGS; l++) {
        TEST_ASSERT(!stranded[l], "no walk kept the space's lock it found held");
        TEST_ASSERT(held_masked[l], "control: the probe reads masked under the table lock");
        TEST_EXPECT_EQ(refs_after[l], refs_before[l], "the read's pins are all dropped");
    }
    TEST_EXPECT_EQ(got[0], 64L, "control: an uncontended read copies");
    TEST_ASSERT(bytes_ok[0], "control: the bytes are the page's");
    TEST_EXPECT_EQ((long)walks[0], 1L, "control: one walk");
    TEST_EXPECT_EQ((long)drops[0], 0L, "control: no drop");
    TEST_EXPECT_EQ((long)waits[0], 0L, "control: no wait");

    TEST_EXPECT_EQ((long)drops[1], 1L, "busy once: the walk dropped the hold to wait");
    TEST_ASSERT(!drop_masked[1], "busy once: the wait runs outside the table lock");
    TEST_EXPECT_EQ(drop_refs[1], refs_before[1] + 1, "busy once: the space is pinned at the drop");
    TEST_EXPECT_EQ((long)waits[1], 1L, "busy once: one wait");
    TEST_EXPECT_EQ(wait_refs[1], refs_before[1] + 1, "busy once: still pinned after the wait");
    TEST_EXPECT_EQ((long)walks[1], 2L, "busy once: a second walk");
    TEST_EXPECT_EQ(got[1], 64L, "busy once: the second walk copies");
    TEST_ASSERT(bytes_ok[1], "busy once: the bytes are the page's");

    TEST_EXPECT_EQ(got[2], (long)-T_E_BUSY, "busy always: the read answers EBUSY, not the not-stopped -1");
    TEST_EXPECT_EQ((long)walks[2], (long)8, "busy always: eight walks");
    TEST_EXPECT_EQ((long)drops[2], (long)8, "busy always: each one dropped the hold");
    TEST_EXPECT_EQ((long)waits[2], (long)7, "busy always: the last drop does not wait");
    TEST_ASSERT(!drop_masked[2], "busy always: no wait under the table lock");

    TEST_EXPECT_EQ((long)drops[3], 1L, "stop lifted: one drop");
    TEST_EXPECT_EQ((long)walks[3], 2L, "stop lifted: the read walks again (the gate refuses the second)");
    TEST_EXPECT_EQ(got[3], -1L, "stop lifted: the second walk's gate refuses");

    TEST_EXPECT_EQ((long)walks[4], 2L, "write: a second walk");
    TEST_EXPECT_EQ(got[4], 64L, "write: the second walk writes");
    TEST_ASSERT(bytes_ok[4], "write: the bytes landed");
    TEST_ASSERT(untainted_before_write, "premise: the target was untainted before the write");
    TEST_ASSERT(tainted, "write: the target carries the debug taint");

    TEST_EXPECT_EQ((long)drops[5], 1L, "gone in the gap: one drop");
    TEST_EXPECT_EQ((long)waits[5], 1L, "gone in the gap: the wait ran before the re-walk");
    TEST_EXPECT_EQ((long)walks[5], 1L, "gone in the gap: the re-walk does not find the pid");
    TEST_EXPECT_EQ(got[5], -1L, "gone in the gap: the read answers -1, not EBUSY");
}

// 8a-1b-gamma-2: /proc/<pid>/regs + fpregs -- the saved EL0 register frames of a
// STOPPED target's head thread (I-39; DEBUG-FS 4.5). Drives the full devproc
// path on a SYNTHETIC parked thread with a real kstack buffer + a known
// trapframe + FP ctx. The headline check is the SPSR (pstate) privilege guard:
// a regs write applies x0..x30 + sp + pc but NEVER SPSR -- an arbitrary SPSR
// could eret the target to EL1.
// The legs that assert INLINE run in this helper, so a failing TEST_ASSERT returns
// HERE and test_devproc_debug_regs still unlinks its stack-local thread before that
// frame dies. `*done` is set only when every leg passed.
static void debug_regs_inline_legs(struct Proc *tgt, struct Thread *th,
                                   struct exception_context *tf,
                                   struct t_user_regs *ur, struct t_user_regs *wr,
                                   struct t_user_fpregs *uf, bool *done) {
    // --- regs read ---
    struct Spoor *regs = open_pidfile_for(tgt->pid, "regs", 2);   // ORDWR
    TEST_ASSERT(regs != NULL, "open /proc/<pid>/regs");
    TEST_EXPECT_EQ(devproc.read(regs, ur, (long)sizeof(*ur), 0), (long)sizeof(*ur), "regs read: full struct");
    bool m = true; for (int i = 0; i < 31; i++) if (ur->regs[i] != 0x1000ull + (u64)i) m = false;
    TEST_ASSERT(m, "regs read: x0..x30");
    TEST_EXPECT_EQ(ur->sp,     0xDEAD0000ull, "regs read: sp = SP_EL0");
    TEST_EXPECT_EQ(ur->pc,     0xCAFE0000ull, "regs read: pc = ELR_EL1");
    TEST_EXPECT_EQ(ur->pstate, 0x60000000ull, "regs read: pstate = SPSR_EL1");

    // --- regs write: x0..x30 + sp + pc applied; pstate (SPSR) IGNORED (guard) ---
    // Field-wise init (every field is set below), NOT `*wr = *ur`: the 272-byte
    // struct copy lowers to a memcpy call the freestanding kernel does not link
    // under the UBSan (low-opt) build.
    for (int i = 0; i < 31; i++) wr->regs[i] = 0x2000ull + (u64)i;
    wr->sp     = 0xBEEF0000ull;
    wr->pc     = 0xF00D0000ull;
    wr->pstate = 0x00000005ull;   // an EL1h-mode SPSR (M[3:0]=0b0101) -- MUST be ignored
    TEST_EXPECT_EQ(devproc.write(regs, wr, (long)sizeof(*wr), 0), (long)sizeof(*wr), "regs write");
    m = true; for (int i = 0; i < 31; i++) if (tf->regs[i] != 0x2000ull + (u64)i) m = false;
    TEST_ASSERT(m, "regs write applied x0..x30");
    TEST_EXPECT_EQ(tf->sp,  0xBEEF0000ull, "regs write applied sp (SP_EL0)");
    TEST_EXPECT_EQ(tf->elr, 0xF00D0000ull, "regs write applied pc (ELR_EL1)");
    TEST_EXPECT_EQ(tf->spsr, 0x60000000ull,
                   "regs write did NOT change SPSR (the EL1-mode pstate was ignored -- privilege guard)");
    // Control of a target's REGISTERS is control of its image -- point its pc at
    // a store and it writes for you -- so a regs write taints exactly as a mem
    // write does.
    TEST_ASSERT(__atomic_load_n(&tgt->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED,
                "a regs WRITE stamps the debug taint on the target");
    spoor_clunk(regs);

    // --- fpregs read + write (all fields; no privilege bits) ---
    struct Spoor *fp = open_pidfile_for(tgt->pid, "fpregs", 2);
    TEST_ASSERT(fp != NULL, "open /proc/<pid>/fpregs");
    TEST_EXPECT_EQ(devproc.read(fp, uf, (long)sizeof(*uf), 0), (long)sizeof(*uf), "fpregs read: full struct");
    m = true; for (int i = 0; i < 512; i++) if (uf->vregs[i] != (u8)(0x30 + (i & 0x3f))) m = false;
    TEST_ASSERT(m, "fpregs read: V0..V31");
    TEST_EXPECT_EQ(uf->fpsr, 0xFEEDFACEu, "fpregs read: fpsr");
    TEST_EXPECT_EQ(uf->fpcr, 0x0BADF00Du, "fpregs read: fpcr");
    uf->fpcr = 0x11112222u;
    TEST_EXPECT_EQ(devproc.write(fp, uf, (long)sizeof(*uf), 0), (long)sizeof(*uf), "fpregs write");
    TEST_EXPECT_EQ(th->ctx.fpcr, 0x11112222u, "fpregs write applied fpcr");
    spoor_clunk(fp);

    // --- not-stopped -> refused (stopped-only) ---
    tgt->debug_stop_req = 0;
    struct Spoor *regs2 = open_pidfile_for(tgt->pid, "regs", 2);
    TEST_EXPECT_EQ(devproc.read(regs2, ur, (long)sizeof(*ur), 0), (long)-1,
                   "regs of a NOT-stopped target is refused");
    spoor_clunk(regs2);
    *done = true;
}

void test_devproc_debug_regs(void) {
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");
    struct Proc *caller = tt->proc;

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc regs target");
    tgt->principal_id = caller->principal_id;   // owner -> I-39 authorized
    tgt->state        = PROC_STATE_ALIVE;

    // A real kstack buffer (8 pages) + a synthetic parked head thread.
    struct page *kstk = alloc_pages(THREAD_KSTACK_TOTAL_ORDER, KP_ZERO);
    if (!kstk) { tgt->state = PROC_STATE_ZOMBIE; proc_free(tgt); }
    TEST_ASSERT(kstk != NULL, "alloc synthetic kstack");
    u8 *kbase = (u8 *)pa_to_kva(page_to_pa(kstk));

    struct Thread th;
    for (size_t i = 0; i < sizeof(th); i++) ((u8 *)&th)[i] = 0;
    th.magic            = THREAD_MAGIC;
    th.state            = THREAD_SLEEPING;
    th.kstack_base      = kbase;
    th.kstack_size      = THREAD_KSTACK_TOTAL_SIZE;
    th.on_cpu           = false;
    th.rendez_blocked_on = &th.debug_rendez;    // "parked on its own debug_rendez"
    th.next_in_proc     = NULL;
    for (int i = 0; i < 512; i++) th.ctx.fp_v[i] = (u8)(0x30 + (i & 0x3f));
    th.ctx.fpsr = 0xFEEDFACEu;
    th.ctx.fpcr = 0x0BADF00Du;

    // 8a-1c: the trapframe location is NOT a fixed kstack offset -- build_regs
    // reads th.debug_trapframe (what el0_return_stop_check records at the park).
    // A real EL0 thread's frame sits below kstack_top-288; here we place the
    // synthetic frame at the top and point debug_trapframe at it.
    struct exception_context *tf = (struct exception_context *)
        (kbase + THREAD_KSTACK_TOTAL_SIZE - EXCEPTION_CTX_SIZE);
    for (int i = 0; i < 31; i++) tf->regs[i] = 0x1000ull + (u64)i;
    tf->sp   = 0xDEAD0000ull;
    tf->elr  = 0xCAFE0000ull;
    tf->spsr = 0x60000000ull;   // NZCV-ish, EL0t (M[3:0]=0)
    th.debug_trapframe = tf;

    tgt->threads       = &th;
    tgt->debug_stop_req = 1;     // "stopped" (this one parked thread + on_cpu==false)
    proc_test_link(tgt);

    // Zeroed here: the capture legs below reuse them even if a leg above failed.
    struct t_user_regs ur, wr;
    struct t_user_fpregs uf;
    for (size_t i = 0; i < sizeof(ur); i++) { ((u8 *)&ur)[i] = 0; ((u8 *)&wr)[i] = 0; }
    for (size_t i = 0; i < sizeof(uf); i++) ((u8 *)&uf)[i] = 0;
    bool inline_ok = false;
    debug_regs_inline_legs(tgt, &th, tf, &ur, &wr, &uf, &inline_ok);

    // --- 8a-1c holotype HF1 regression: a DYING target is never debug-stopped ---
    // (a) A pending group_exit_msg (SYS_EXIT_GROUP / kill in flight): the parked
    //     head thread still satisfies all_threads_parked, so pre-HF1 the read
    //     returned the full struct -- a torn-ctx read racing the exiting
    //     thread's final sched(). Death wins (debug_stop.tla DeathWinsOverStop).
    tgt->debug_stop_req = 1;
    __atomic_store_n(&tgt->group_exit_msg, "hf1-dying", __ATOMIC_RELEASE);
    struct Spoor *regs3 = open_pidfile_for(tgt->pid, "regs", 2);
    long hf1_msg_rc = regs3 ? devproc.read(regs3, &ur, (long)sizeof(ur), 0) : -2;
    if (regs3) spoor_clunk(regs3);
    __atomic_store_n(&tgt->group_exit_msg, (const char *)NULL, __ATOMIC_RELEASE);

    // (a') An exec's claim (ARCH 7.3.3): its doomed threads die on the same exit
    //      path, so a claimed target is not stopped either. The claim names th,
    //      parked here, which no live exec can do; only the gate's reading of a
    //      held claim is under test. The seal's control below reads the same
    //      target once the claim is gone.
    irq_state_t cs = proc_threads_lock(tgt);
    __atomic_store_n(&tgt->exec_task, &th, __ATOMIC_RELEASE);
    proc_threads_unlock(tgt, cs);
    struct Spoor *regs_x = open_pidfile_for(tgt->pid, "regs", 2);
    long exec_claim_rc = regs_x ? devproc.read(regs_x, &ur, (long)sizeof(ur), 0) : -2;
    if (regs_x) spoor_clunk(regs_x);
    cs = proc_threads_lock(tgt);
    __atomic_store_n(&tgt->exec_task, (struct Thread *)NULL, __ATOMIC_RELEASE);
    proc_threads_unlock(tgt, cs);

    // (b) The EXITING backstop: all-EXITING peers are SKIPPED by
    //     all_threads_parked (vacuously parked, group_exit_msg already NULL
    //     again), so the read must refuse rather than report an exiting thread
    //     (devproc_focus_thread selects none; build_regs backstops it).
    th.state = THREAD_EXITING;
    struct Spoor *regs4 = open_pidfile_for(tgt->pid, "regs", 2);
    long hf1_exiting_rc = regs4 ? devproc.read(regs4, &ur, (long)sizeof(ur), 0) : -2;
    if (regs4) spoor_clunk(regs4);
    th.state = THREAD_SLEEPING;

    // (c) F-4: the newest thread has exited. p->threads is head-inserted, so a
    //     thread that exited and that no live peer has reaped sits at the head,
    //     EXITING, while main parks (all_threads_parked skips it). A manual stop
    //     sets no focus, so regs reads and writes main -- before the fix both
    //     took the head and refused. A focus naming the exited thread falls back
    //     to main the same way. One variable away from (b): main is live.
    //     The exited thread is static: a second struct Thread on this frame
    //     would deepen the suite's kernel stack by its whole size.
    static struct Thread ex;
    for (size_t i = 0; i < sizeof(ex); i++) ((u8 *)&ex)[i] = 0;
    ex.magic = THREAD_MAGIC;
    ex.state = THREAD_EXITING;
    tgt->debug_stop_req = 1;
    irq_state_t xs = proc_threads_lock(tgt);
    ex.next_in_proc = &th;
    tgt->threads    = &ex;
    proc_threads_unlock(tgt, xs);
    u64 f4_main_pc = tf->elr;
    struct Spoor *regs5 = open_pidfile_for(tgt->pid, "regs", 2);
    ur.pc = 0;
    long f4_read_rc = regs5 ? devproc.read(regs5, &ur, (long)sizeof(ur), 0) : -2;
    u64  f4_read_pc = ur.pc;
    wr.pc = 0xF4F40000ull;
    long f4_write_rc = regs5 ? devproc.write(regs5, &wr, (long)sizeof(wr), 0) : -2;
    u64  f4_written  = tf->elr;
    __atomic_store_n(&tgt->debug_focus_thread, &ex, __ATOMIC_RELEASE);
    ur.pc = 0;
    long f4_focus_rc = regs5 ? devproc.read(regs5, &ur, (long)sizeof(ur), 0) : -2;
    u64  f4_focus_pc = ur.pc;
    __atomic_store_n(&tgt->debug_focus_thread, NULL, __ATOMIC_RELEASE);
    if (regs5) spoor_clunk(regs5);
    xs = proc_threads_lock(tgt);
    tgt->threads = &th;
    proc_threads_unlock(tgt, xs);

    // The dump seal refuses regs/fpregs READS (extraction) and neither WRITE
    // (control, NOTRACE's). LAST, because the bit is one-way and every leg above
    // would otherwise be refused by the seal instead of by the guard it names. HF1's
    // perturbations are undone above (thread SLEEPING, no group exit); the target is
    // stopped, and each read has a positive control one variable away.
    tgt->debug_stop_req = 1;
    struct Spoor *nd_r = open_pidfile_for(tgt->pid, "regs", 2);
    struct Spoor *nd_f = open_pidfile_for(tgt->pid, "fpregs", 2);
    long nd_regs_ctl = nd_r ? devproc.read(nd_r, &ur, (long)sizeof(ur), 0) : -2;
    long nd_fp_ctl   = nd_f ? devproc.read(nd_f, &uf, (long)sizeof(uf), 0) : -2;
    proc_seal(tgt, PROC_FLAG_NODUMP);
    long nd_regs_rd  = nd_r ? devproc.read(nd_r, &ur, (long)sizeof(ur), 0) : -2;
    long nd_fp_rd    = nd_f ? devproc.read(nd_f, &uf, (long)sizeof(uf), 0) : -2;
    long nd_regs_wr  = nd_r ? devproc.write(nd_r, &wr, (long)sizeof(wr), 0) : -2;
    long nd_fp_wr    = nd_f ? devproc.write(nd_f, &uf, (long)sizeof(uf), 0) : -2;
    if (nd_r) spoor_clunk(nd_r);
    if (nd_f) spoor_clunk(nd_f);

    // Cleanup BEFORE the HF1 asserts: unlink + drop the synthetic (stack-local)
    // thread BEFORE the frame dies, free the kstack, then the Proc. TEST_ASSERT
    // returns on failure -- asserting first would leave tgt linked with a
    // dangling tgt->threads (the kregs lesson).
    proc_test_unlink(tgt);
    tgt->threads = NULL;
    free_pages(kstk, THREAD_KSTACK_TOTAL_ORDER);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);
    if (!inline_ok) return;   // its failure is already recorded; the captures are moot

    TEST_EXPECT_EQ(hf1_msg_rc, (long)-1,
                   "regs of a group-terminating target is refused (HF1)");
    TEST_EXPECT_EQ(exec_claim_rc, (long)-1,
                   "regs of a target an exec holds is refused (ARCH 7.3.3)");
    TEST_EXPECT_EQ(hf1_exiting_rc, (long)-1,
                   "regs with every thread EXITING is refused (HF1; the selector returns NULL)");
    TEST_ASSERT(f4_main_pc != 0, "premise: main's pc is nonzero, so a failed read cannot match it");
    TEST_EXPECT_EQ(f4_read_rc, (long)sizeof(ur), "F-4: regs reads main while the newest thread has exited");
    TEST_EXPECT_EQ(f4_read_pc, f4_main_pc, "F-4: the frame read is main's");
    TEST_EXPECT_EQ(f4_write_rc, (long)sizeof(wr), "F-4: a regs write lands while the newest thread has exited");
    TEST_EXPECT_EQ(f4_written, 0xF4F40000ull, "F-4: the write went to main's frame");
    TEST_EXPECT_EQ(f4_focus_rc, (long)sizeof(ur), "F-4: a focus naming the exited thread falls back to main");
    TEST_EXPECT_EQ(f4_focus_pc, 0xF4F40000ull, "F-4: the fallback frame is main's");
    TEST_EXPECT_EQ(nd_regs_ctl, (long)sizeof(ur), "control: regs reads before the seal");
    TEST_EXPECT_EQ(nd_fp_ctl,   (long)sizeof(uf), "control: fpregs reads before the seal");
    TEST_EXPECT_EQ(nd_regs_rd,  (long)-T_E_ACCES, "the dump seal refuses a regs READ (EACCES)");
    TEST_EXPECT_EQ(nd_fp_rd,    (long)-T_E_ACCES, "the dump seal refuses an fpregs READ (EACCES)");
    TEST_EXPECT_EQ(nd_regs_wr,  (long)sizeof(wr), "the dump seal does not refuse a regs WRITE (control)");
    TEST_EXPECT_EQ(nd_fp_wr,    (long)sizeof(uf), "the dump seal does not refuse an fpregs WRITE (control)");
}

// 8a-1b-gamma-3: /proc/<pid>/{kregs,kstack,wait} -- the kernel-side inspection +
// stop-notification files of a STOPPED target's head thread (I-39; DEBUG-FS
// 4.5/4.6). Drives the full devproc path on a SYNTHETIC parked thread with a
// real kstack, a known t->ctx GP frame, and a hand-built fp-chain in the usable
// kstack region. The kstack walk reuses the additive halls_walk_kernel_frames
// primitive (the dying-machine dump path stays byte-unchanged). The blocking
// wait path (block-until-a-real-thread-parks) is the in-guest E2E (8a-1c); here
// a target that is ALREADY stopped returns immediately (level-triggered).
//
// STRUCTURE (deliberate): capture every result into locals, then CLEAN UP the
// linked target BEFORE any content assert. TEST_ASSERT `return`s on failure, so
// an assert after proc_test_link would skip the cleanup and leave `tgt` linked
// with a DANGLING tgt->threads (this stack-local `th`) -- a later proc-table
// walk then derefs a dead stack frame (the mystery downstream hang this test
// itself first exposed). Cleanup-before-assert makes a failure report cleanly.
void test_devproc_debug_kregs_kstack_wait(void) {
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");
    struct Proc *caller = tt->proc;
    TEST_ASSERT(!(caller->caps & (CAP_HOSTOWNER | CAP_DEBUG)),
                "test caller lacks CAP_HOSTOWNER/CAP_DEBUG (the non-owner deny case is meaningful)");

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc debug target");
    tgt->principal_id = caller->principal_id;   // owner -> I-39 authorized
    tgt->state        = PROC_STATE_ALIVE;

    struct page *kstk = alloc_pages(THREAD_KSTACK_TOTAL_ORDER, KP_ZERO);
    if (!kstk) { tgt->state = PROC_STATE_ZOMBIE; proc_free(tgt); }
    TEST_ASSERT(kstk != NULL, "alloc synthetic kstack");
    u8 *kbase = (u8 *)pa_to_kva(page_to_pa(kstk));

    // Hand-built kernel fp-chain in the USABLE kstack region (above the guard):
    //   fp0 -> fp1 -> 0(sentinel).  Frame record = [fp]=next_fp, [fp+8]=saved LR.
    // Strictly-increasing addresses (fp0 < fp1) so halls_fp_is_sane accepts them.
    u8 *fp0 = kbase + THREAD_KSTACK_TOTAL_SIZE - 256;   // 16-aligned, in [guard, top)
    u8 *fp1 = kbase + THREAD_KSTACK_TOTAL_SIZE - 128;
    *(volatile u64 *)fp0        = (u64)(uintptr_t)fp1;   // next frame
    *(volatile u64 *)(fp0 + 8)  = 0x22220000ull;        // LR0 (frame #1)
    *(volatile u64 *)fp1        = 0;                     // sentinel -> the walk stops
    *(volatile u64 *)(fp1 + 8)  = 0x33330000ull;        // LR1 (frame #2)

    struct Thread th;
    for (size_t i = 0; i < sizeof(th); i++) ((u8 *)&th)[i] = 0;
    th.magic             = THREAD_MAGIC;
    th.state             = THREAD_SLEEPING;
    th.kstack_base       = kbase;
    th.kstack_size       = THREAD_KSTACK_TOTAL_SIZE;
    th.on_cpu            = false;
    th.rendez_blocked_on = &th.debug_rendez;    // "parked on its own debug_rendez"
    th.next_in_proc      = NULL;
    // Kernel-side saved GP frame (t->ctx): x19..x28 + fp/lr/sp + TLS. fp = fp0
    // (the walk start), lr = 0x11110000 (the walk's frame #0 PC). x-values are
    // 0xC200 + i (sequential, distinct from sp=0xC096 / tpidr=0xC104).
    th.ctx.x19 = 0xC200ull; th.ctx.x20 = 0xC201ull; th.ctx.x21 = 0xC202ull;
    th.ctx.x22 = 0xC203ull; th.ctx.x23 = 0xC204ull; th.ctx.x24 = 0xC205ull;
    th.ctx.x25 = 0xC206ull; th.ctx.x26 = 0xC207ull; th.ctx.x27 = 0xC208ull;
    th.ctx.x28 = 0xC209ull;
    th.ctx.fp        = (u64)(uintptr_t)fp0;
    th.ctx.lr        = 0x11110000ull;
    th.ctx.sp        = 0xC096ull;
    th.ctx.tpidr_el0 = 0xC104ull;
    th.ctx.ttbr0     = 0xDEADBEEFull;   // MUST NOT appear in kregs (info-leak omission)

    tgt->threads        = &th;
    tgt->debug_stop_req = 1;            // "stopped" (one parked thread + on_cpu==false)
    proc_test_link(tgt);

    // --- Capture every result while linked+stopped (NO content asserts yet) ---
    // Pre-filled, so a field the kernel withholds reads as a WRITTEN zero rather
    // than a byte the read never touched.
    struct t_kernel_regs kr, kr_cap;
    for (size_t i = 0; i < sizeof(kr); i++) { ((u8 *)&kr)[i] = 0xA5; ((u8 *)&kr_cap)[i] = 0xA5; }
    long kregs_rlen = -999, kregs_wlen = -999, kregs_cap_rlen = -999;
    struct Spoor *kregs = open_pidfile_for(tgt->pid, "kregs", 0);   // OREAD
    if (kregs) {
        kregs_rlen = devproc.read(kregs, &kr, (long)sizeof(kr), 0);   // the OWNER axis
        kregs_wlen = devproc.write(kregs, &kr, (long)sizeof(kr), 0);   // RO -> -1
        // I-16: the raw kernel frame belongs to the CAP tier, like kstack's raw
        // addresses -- the one variable between this read and the one above.
        __atomic_fetch_or(&caller->caps, CAP_DEBUG, __ATOMIC_RELEASE);
        kregs_cap_rlen = devproc.read(kregs, &kr_cap, (long)sizeof(kr_cap), 0);
        __atomic_fetch_and(&caller->caps, ~(u64)CAP_DEBUG, __ATOMIC_RELEASE);
        spoor_clunk(kregs);
    }

    // 8b F1 (I-16): the raw slid frame addrs are CAP-tier only; this walk-frame
    // verification reads in the CAP_DEBUG tier to see them (the owner axis gets the
    // KASLR-independent symbolic form, covered by devproc.debug_kstack_settled).
    char sbuf[512]; for (size_t i = 0; i < sizeof(sbuf); i++) sbuf[i] = 0;
    long slen = -999;
    __atomic_fetch_or(&caller->caps, CAP_DEBUG, __ATOMIC_RELEASE);
    struct Spoor *ks = open_pidfile_for(tgt->pid, "kstack", 0);
    if (ks) { slen = devproc.read(ks, sbuf, (long)sizeof(sbuf), 0); spoor_clunk(ks); }
    __atomic_fetch_and(&caller->caps, ~(u64)CAP_DEBUG, __ATOMIC_RELEASE);

    // The dump seal, after every unsealed kregs/kstack read (it is one-way): kregs
    // carries tpidr_el0, something the target HOLDS, so a sealed target refuses it;
    // kstack is the kernel's own state and still answers -- the one-variable
    // control. The wait legs below run on the sealed target on purpose: wait is
    // control, and the seal must not change it.
    proc_seal(tgt, PROC_FLAG_NODUMP);
    long nd_kregs = -999, nd_kstack = -999;
    struct Spoor *kregs_nd = open_pidfile_for(tgt->pid, "kregs", 0);
    if (kregs_nd) {
        struct t_kernel_regs junk;
        nd_kregs = devproc.read(kregs_nd, &junk, (long)sizeof(junk), 0);
        spoor_clunk(kregs_nd);
    }
    struct Spoor *ks_nd = open_pidfile_for(tgt->pid, "kstack", 0);
    if (ks_nd) {
        char junk[256];
        nd_kstack = devproc.read(ks_nd, junk, (long)sizeof(junk), 0);
        spoor_clunk(ks_nd);
    }

    char wbuf[16], ebuf[16]; long wl = -999, wl_nonowner = -999, el = -999;
    for (size_t i = 0; i < sizeof(wbuf); i++) { wbuf[i] = 0; ebuf[i] = 0; }
    struct Spoor *w = open_pidfile_for(tgt->pid, "wait", 0);
    if (w) {
        wl = devproc.read(w, wbuf, (long)sizeof(wbuf), 0);   // stopped -> "stopped\n"
        // Non-owner -> denied (I-39), even while stopped (immediate, no block).
        u32 saved_pid = tgt->principal_id;
        tgt->principal_id = (caller->principal_id == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
        char junk[16];
        wl_nonowner = devproc.read(w, junk, (long)sizeof(junk), 0);
        tgt->principal_id = saved_pid;
        // Exiting target -> "exited" (the debugger unblocks on the target's death).
        tgt->state = PROC_STATE_ZOMBIE;
        el = devproc.read(w, ebuf, (long)sizeof(ebuf), 0);
        spoor_clunk(w);
    }

    // --- Cleanup FIRST: unlink the target + drop the stack-local thread before
    //     any content assert can `return` and strand a linked Proc. ---
    proc_test_unlink(tgt);
    tgt->threads = NULL;
    free_pages(kstk, THREAD_KSTACK_TOTAL_ORDER);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    // --- Now assert on the captured results (safe: nothing linked) ---
    // kregs, OWNER axis: the EL0 TLS base only. The kernel half is raw slid state
    // (ctx.lr is the return into sched), i.e. the KASLR slide (I-16).
    TEST_EXPECT_EQ(kregs_rlen, (long)sizeof(kr), "kregs read (owner axis): full struct");
    bool withheld = true;
    for (int i = 0; i < 10; i++) if (kr.x[i] != 0) withheld = false;
    TEST_ASSERT(withheld, "kregs (owner axis): x19..x28 withheld (I-16)");
    TEST_EXPECT_EQ(kr.fp,        0ull,      "kregs (owner axis): fp withheld (I-16)");
    TEST_EXPECT_EQ(kr.lr,        0ull,      "kregs (owner axis): lr withheld -- it is the KASLR slide (I-16)");
    TEST_EXPECT_EQ(kr.sp,        0ull,      "kregs (owner axis): sp withheld (I-16)");
    TEST_EXPECT_EQ(kr.tpidr_el0, 0xC104ull, "kregs (owner axis): tpidr_el0 still delivered (Delve's g)");
    // kregs, CAP_DEBUG tier: the whole saved frame.
    TEST_EXPECT_EQ(kregs_cap_rlen, (long)sizeof(kr_cap), "kregs read (CAP tier): full struct");
    bool m = true;
    for (int i = 0; i < 10; i++) if (kr_cap.x[i] != 0xC200ull + (u64)i) m = false;
    TEST_ASSERT(m, "kregs (CAP tier): x19..x28 (callee-saved)");
    TEST_EXPECT_EQ(kr_cap.fp,        (u64)(uintptr_t)fp0, "kregs (CAP tier): fp = ctx.fp (kstack-walk start)");
    TEST_EXPECT_EQ(kr_cap.lr,        0x11110000ull,       "kregs (CAP tier): lr = ctx.lr");
    TEST_EXPECT_EQ(kr_cap.sp,        0xC096ull,           "kregs (CAP tier): sp");
    TEST_EXPECT_EQ(kr_cap.tpidr_el0, 0xC104ull,           "kregs (CAP tier): tpidr_el0");
    TEST_EXPECT_EQ(kregs_wlen,   (long)-1,            "kregs is RO (write refused)");
    TEST_EXPECT_EQ(nd_kregs, (long)-T_E_ACCES, "the dump seal refuses a kregs READ (it carries tpidr_el0; EACCES)");
    TEST_ASSERT(nd_kstack > 0, "control: kstack is the kernel's own state -- it still reads when sealed");

    // kstack: the symbolized kernel fp-chain walk. Three frames: #0 = ctx.lr
    // (0x11110000), #1 = LR0 (0x22220000), #2 = LR1 (0x33330000). KASLR is off in
    // the test kernel (koff=0) + the addresses are below any slide, so link ==
    // runtime addr. The sentinel (fp2=0) stops the walk at 3 frames.
    TEST_ASSERT(slen > 0,                              "kstack read produced text");
    TEST_ASSERT(contains(sbuf, (size_t)slen, "#0"),         "kstack: frame #0 present");
    TEST_ASSERT(contains(sbuf, (size_t)slen, "0x11110000"), "kstack: frame #0 addr = ctx.lr");
    TEST_ASSERT(contains(sbuf, (size_t)slen, "#1"),         "kstack: frame #1 present");
    TEST_ASSERT(contains(sbuf, (size_t)slen, "0x22220000"), "kstack: frame #1 addr = LR0");
    TEST_ASSERT(contains(sbuf, (size_t)slen, "#2"),         "kstack: frame #2 present");
    TEST_ASSERT(contains(sbuf, (size_t)slen, "0x33330000"), "kstack: frame #2 addr = LR1");
    TEST_ASSERT(!contains(sbuf, (size_t)slen, "#3"),        "kstack: the sentinel stopped the walk at 3 frames");

    // wait: stopped / denied / exited (all level-triggered immediate returns).
    TEST_EXPECT_EQ(wl, 8L, "wait on a stopped target returns 'stopped\\n'");
    TEST_ASSERT(wl == 8 && contains(wbuf, (size_t)wl, "stopped"), "wait status = stopped");
    TEST_EXPECT_EQ(wl_nonowner, (long)-T_E_ACCES, "wait by a non-owner (no CAP_DEBUG) is refused (I-39, EACCES)");
    TEST_EXPECT_EQ(el, 7L, "wait on an exiting target returns 'exited\\n'");
    TEST_ASSERT(el == 7 && contains(ebuf, (size_t)el, "exited"), "wait status = exited");
}

// 8b: the SETTLED-thread kstack inspect (DEBUG-FS 5b). Reads a thread's KERNEL
// stack while it is BLOCKED in a syscall (on_cpu==false, debug_stop_req==0)
// WITHOUT a debug-stop -- the Linux /proc/<pid>/stack tier. The 8a fully_stopped
// gate rejected this (debug_stop_req==0 -> -1); the 8b relaxation walks it. Also:
// a running head (on_cpu==true) reports "<running>", and I-39 is preserved.
void test_devproc_debug_kstack_settled(void) {
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");
    struct Proc *caller = tt->proc;
    TEST_ASSERT(!(caller->caps & (CAP_HOSTOWNER | CAP_DEBUG)),
                "test caller lacks CAP_HOSTOWNER/CAP_DEBUG (the non-owner deny case is meaningful)");

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc debug target");
    tgt->principal_id = caller->principal_id;   // owner -> I-39 authorized
    tgt->state        = PROC_STATE_ALIVE;

    struct page *kstk = alloc_pages(THREAD_KSTACK_TOTAL_ORDER, KP_ZERO);
    if (!kstk) { tgt->state = PROC_STATE_ZOMBIE; proc_free(tgt); }
    TEST_ASSERT(kstk != NULL, "alloc synthetic kstack");
    u8 *kbase = (u8 *)pa_to_kva(page_to_pa(kstk));

    // Hand-built kernel fp-chain (fp0 -> fp1 -> sentinel), the gamma-3 shape.
    u8 *fp0 = kbase + THREAD_KSTACK_TOTAL_SIZE - 256;
    u8 *fp1 = kbase + THREAD_KSTACK_TOTAL_SIZE - 128;
    *(volatile u64 *)fp0        = (u64)(uintptr_t)fp1;
    *(volatile u64 *)(fp0 + 8)  = 0x22220000ull;
    *(volatile u64 *)fp1        = 0;
    *(volatile u64 *)(fp1 + 8)  = 0x33330000ull;

    struct Thread th;
    for (size_t i = 0; i < sizeof(th); i++) ((u8 *)&th)[i] = 0;
    th.magic             = THREAD_MAGIC;
    th.state             = THREAD_SLEEPING;
    th.kstack_base       = kbase;
    th.kstack_size       = THREAD_KSTACK_TOTAL_SIZE;
    th.on_cpu            = false;
    // Blocked on a NON-debug rendez (a real syscall block) -- the 8b case the
    // fully_stopped gate rejected. The relaxed read never consults this field.
    th.rendez_blocked_on = NULL;
    th.next_in_proc      = NULL;
    th.ctx.fp = (u64)(uintptr_t)fp0;
    th.ctx.lr = 0x11110000ull;

    tgt->threads        = &th;
    tgt->debug_stop_req = 0;            // NOT debug-stopped -- the 8b relaxation
    proc_test_link(tgt);

    // --- Capture every result (NO content asserts yet; cleanup precedes asserts) ---
    // (a) settled + NOT debug-stopped, OWNER axis (no cap) -> the 8b walk in the
    //     SYMBOLIC form (F1/I-16: no raw slid addr -> no koff leak to the owner).
    char sbuf[512]; for (size_t i = 0; i < sizeof(sbuf); i++) sbuf[i] = 0;
    long slen_settled = -999;
    struct Spoor *ks = open_pidfile_for(tgt->pid, "kstack", 0);
    if (ks) { slen_settled = devproc.read(ks, sbuf, (long)sizeof(sbuf), 0); spoor_clunk(ks); }

    // (a2) the SAME settled read with CAP_DEBUG -> the RAW form (the debugger tier
    //      sees the slid addr, exactly as it reads /ctl/kernel-base).
    char cbuf[512]; for (size_t i = 0; i < sizeof(cbuf); i++) cbuf[i] = 0;
    long slen_cap = -999;
    __atomic_fetch_or(&caller->caps, CAP_DEBUG, __ATOMIC_RELEASE);
    struct Spoor *kc = open_pidfile_for(tgt->pid, "kstack", 0);
    if (kc) { slen_cap = devproc.read(kc, cbuf, (long)sizeof(cbuf), 0); spoor_clunk(kc); }
    __atomic_fetch_and(&caller->caps, ~(u64)CAP_DEBUG, __ATOMIC_RELEASE);

    // (b) a running head -> "<running>" (no walk of a stale ctx).
    char rbuf[512]; for (size_t i = 0; i < sizeof(rbuf); i++) rbuf[i] = 0;
    long slen_running = -999;
    th.on_cpu = true;
    struct Spoor *kr = open_pidfile_for(tgt->pid, "kstack", 0);
    if (kr) { slen_running = devproc.read(kr, rbuf, (long)sizeof(rbuf), 0); spoor_clunk(kr); }
    th.on_cpu = false;

    // (c) I-39: a non-owner (no CAP_DEBUG) is refused even for the read-only inspect.
    char jbuf[64]; long slen_nonowner = -999;
    u32 saved_pid = tgt->principal_id;
    tgt->principal_id = (caller->principal_id == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
    struct Spoor *kn = open_pidfile_for(tgt->pid, "kstack", 0);
    if (kn) { slen_nonowner = devproc.read(kn, jbuf, (long)sizeof(jbuf), 0); spoor_clunk(kn); }
    tgt->principal_id = saved_pid;

    // (d) F3: the only thread EXITING -> empty (never walk a thread running its
    //     exit path). Since F-4 the selector returns NULL here, before the
    //     format-time state clause.
    char dbuf[64]; for (size_t i = 0; i < sizeof(dbuf); i++) dbuf[i] = 0;
    long slen_exiting = -999;
    th.state = THREAD_EXITING;
    struct Spoor *kx = open_pidfile_for(tgt->pid, "kstack", 0);
    if (kx) { slen_exiting = devproc.read(kx, dbuf, (long)sizeof(dbuf), 0); spoor_clunk(kx); }
    th.state = THREAD_SLEEPING;   // restore (cleanup nulls threads next anyway)

    // --- Cleanup FIRST (before any content assert can return + strand the link) ---
    proc_test_unlink(tgt);
    tgt->threads = NULL;
    free_pages(kstk, THREAD_KSTACK_TOTAL_ORDER);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    // --- Assert (safe: nothing linked) ---
    // The 8b headline: a settled-but-NOT-stopped thread's kernel stack walks.
    // Revert-probe: restoring the fully_stopped gate makes slen_settled == -1
    // (debug_stop_req==0 -> devproc_target_fully_stopped false).
    TEST_ASSERT(slen_settled > 0,                              "8b: settled (not debug-stopped) kstack walks");
    TEST_ASSERT(contains(sbuf, (size_t)slen_settled, "#0"),         "8b: frame #0 present");
    // F1 (I-16): the OWNER axis gets NO raw slid addr (no koff leak). Revert-probe:
    // dropping the raw-gate (always-raw) makes this CONTAIN "0x11110000" -> FAIL.
    TEST_ASSERT(!contains(sbuf, (size_t)slen_settled, "0x11110000"),
                "8b F1: owner axis -> no raw slid addr (koff protected)");
    // The CAP_DEBUG tier gets the raw slid addr (the debugger view; frame #0 = ctx.lr).
    TEST_ASSERT(slen_cap > 0,                                  "8b: CAP-tier settled kstack walks");
    TEST_ASSERT(contains(cbuf, (size_t)slen_cap, "0x11110000"),
                "8b F1: CAP tier -> raw slid addr (frame #0 = ctx.lr)");
    // A running head reports the marker (its live regs are in HW, not ctx).
    TEST_ASSERT(slen_running > 0,                             "8b: running head produced text");
    TEST_ASSERT(contains(rbuf, (size_t)slen_running, "running"), "8b: running head reports <running>");
    // I-39 authorization preserved for the inspect tier.
    TEST_EXPECT_EQ(slen_nonowner, (long)-T_E_ACCES, "8b: non-owner (no CAP_DEBUG) inspect refused (I-39, EACCES)");
    // F3: the only thread EXITING -> empty (the death-adjacent guard; the relaxed
    // gate no longer rejects a dying target, so the selection must refuse it).
    TEST_EXPECT_EQ(slen_exiting, 0L, "8b F3: every thread EXITING -> empty read (never walk a dying thread)");
}

static void put_str(char *b, size_t cap, size_t *n, const char *s) {
    while (*s && *n + 1 < cap) b[(*n)++] = *s++;
    b[*n] = '\0';
}

// devproc's fmt_hex form: "0x" and the minimal lowercase digits.
static void put_hex(char *b, size_t cap, size_t *n, u64 v) {
    char d[16];
    int m = 0;
    do { u64 x = v & 0xfu; d[m++] = (char)(x < 10u ? ('0' + x) : ('a' + (x - 10u))); v >>= 4; } while (v);
    put_str(b, cap, n, "0x");
    while (m && *n + 1 < cap) b[(*n)++] = d[--m];
    b[*n] = '\0';
}

// kstack names a saved LR at its call, and frame 0 at itself. Both frames hold
// the same address, a function's first instruction, read from the real symbol
// table: as frame 0 it is a never-run thread's resume PC (its trampoline's
// entry), named proc_alloc+0x0; as frame 1 it is the return address of a call
// that ended the function before it, which is where the frame is.
void test_devproc_debug_kstack_names_returns_at_call(void) {
    struct Thread *tt = current_thread();
    TEST_ASSERT(tt && tt->proc, "test thread has a proc");
    struct Proc *caller = tt->proc;
    TEST_ASSERT(!(caller->caps & (CAP_HOSTOWNER | CAP_DEBUG)),
                "test caller lacks CAP_HOSTOWNER/CAP_DEBUG (the owner axis prints names only)");

    u64 code = (u64)(uintptr_t)proc_alloc;
    u64 link = halls_link_addr(code, kaslr_get_offset());
    u64 entry_off = 1, call_off = 1;
    const char *entry_name = halls_symbolize(link, &entry_off);
    const char *call_name  = halls_symbolize(link - 4u, &call_off);
    TEST_ASSERT(entry_name && entry_off == 0u,
                "proc_alloc's entry is a symbol start in the linked table (not the stub)");
    TEST_ASSERT(call_name != (const char *)0, "a symbol owns the instruction before it");

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc debug target");
    tgt->principal_id = caller->principal_id;   // owner -> I-39 authorized
    tgt->state        = PROC_STATE_ALIVE;

    struct page *kstk = alloc_pages(THREAD_KSTACK_TOTAL_ORDER, KP_ZERO);
    if (!kstk) { tgt->state = PROC_STATE_ZOMBIE; proc_free(tgt); }
    TEST_ASSERT(kstk != NULL, "alloc synthetic kstack");
    u8 *kbase = (u8 *)pa_to_kva(page_to_pa(kstk));

    // One frame record whose next fp ends the walk: frames #0 and #1.
    u8 *fp0 = kbase + THREAD_KSTACK_TOTAL_SIZE - 256;
    *(volatile u64 *)fp0       = 0;
    *(volatile u64 *)(fp0 + 8) = code;

    struct Thread th;
    for (size_t i = 0; i < sizeof(th); i++) ((u8 *)&th)[i] = 0;
    th.magic             = THREAD_MAGIC;
    th.state             = THREAD_SLEEPING;
    th.kstack_base       = kbase;
    th.kstack_size       = THREAD_KSTACK_TOTAL_SIZE;
    th.on_cpu            = false;
    th.rendez_blocked_on = NULL;
    th.next_in_proc      = NULL;
    th.ctx.fp            = (u64)(uintptr_t)fp0;
    th.ctx.lr            = code;

    tgt->threads        = &th;
    tgt->debug_stop_req = 0;
    proc_test_link(tgt);

    char sbuf[256]; for (size_t i = 0; i < sizeof(sbuf); i++) sbuf[i] = 0;
    long slen = -999;
    struct Spoor *ks = open_pidfile_for(tgt->pid, "kstack", 0);
    if (ks) { slen = devproc.read(ks, sbuf, (long)sizeof(sbuf) - 1, 0); spoor_clunk(ks); }

    proc_test_unlink(tgt);
    tgt->threads = NULL;
    free_pages(kstk, THREAD_KSTACK_TOTAL_ORDER);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    char want[256];
    size_t wn = 0;
    put_str(want, sizeof(want), &wn, "#0  ");
    put_str(want, sizeof(want), &wn, entry_name);
    put_str(want, sizeof(want), &wn, "+0x0\n#1  ");
    put_str(want, sizeof(want), &wn, call_name);
    put_str(want, sizeof(want), &wn, "+");
    put_hex(want, sizeof(want), &wn, call_off + 4u);
    put_str(want, sizeof(want), &wn, "\n");

    TEST_ASSERT(wn + 1 < sizeof(want), "the expected text fits");
    TEST_EXPECT_EQ(slen, (long)wn, "kstack is the two named frames");
    TEST_ASSERT(streq(sbuf, want),
                "frame 0 named at its address, frame 1 at its call with the return address's offset");
}

// =============================================================================
// VIVARIUM V-4a-0: /proc/<pid>/exe -- the executable's namespace name.
// =============================================================================
//
// The source the diorama re-presents as Linux's /proc/self/exe (VIVARIUM.md
// section 6.3 Tier 1). Before this, NOTHING in the system knew what a running
// program was CALLED: struct Proc carried no name, the Image cache is qid-keyed
// and the text Burrow anonymous, and format_cmdline is a stub -- so the file
// could not be rendered from any existing surface at all.
//
// Drives the real devproc read path on a Proc with a real #66 Path, and pins
// the four properties a consumer depends on:
//   (a) the bytes are the path EXACTLY -- no NUL, no newline (readlink("/proc/
//       self/exe") yields a bare path; a terminator lands inside every caller's
//       buffer);
//   (b) no recorded name -> an EMPTY read, never -1 (kproc + the blob-loaded
//       init /joey legitimately have none -- I-33 fail-soft);
//   (c) the offset window matches a full read (the 9P/pread path);
//   (d) proc_set_exe_path is ref-new-BEFORE-unref-old, so the self-assignment
//       the rfork inherit reaches (a child re-execing the parent's own binary)
//       cannot free the Path it is about to store.
void test_devproc_read_exe(void) {
    u64 alloc0 = path_total_allocated();
    u64 freed0 = path_total_freed();

    // (b) FIRST, on kproc (pid 0): blob-loaded, so exe_path is NULL. An empty
    //     read, NOT an error -- the file exists and is honest about not knowing.
    struct Spoor *ke = open_pidfile_for(0, "exe", 0);
    TEST_ASSERT(ke != NULL, "open /proc/0/exe (the file exists for a nameless Proc)");
    char kbuf[64];
    long kn = devproc.read(ke, kbuf, (long)sizeof(kbuf), 0);
    spoor_clunk(ke);
    TEST_EXPECT_EQ(kn, 0L, "V-4a-0: no recorded exe -> empty read (not -1)");

    // A target with a real resolved name, built exactly as stalk builds one.
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc exe target");
    tgt->state = PROC_STATE_ALIVE;
    proc_test_link(tgt);           // so the /proc/<pid> walk resolves it

    struct Path *root = path_make_root();
    TEST_ASSERT(root != NULL, "path_make_root");
    struct Path *bin = path_addelem(root, "bin", 3);
    TEST_ASSERT(bin != NULL, "path_addelem /bin");
    struct Path *prog = path_addelem(bin, "diorama", 7);
    TEST_ASSERT(prog != NULL, "path_addelem /bin/diorama");
    path_unref(root);
    path_unref(bin);
    // prog now holds the sole ref; proc_set_exe_path takes its own.
    proc_set_exe_path(tgt, prog);
    path_unref(prog);              // the Proc is the only holder now

    // (d) Self-assignment must NOT free the Path (ref-new-before-unref-old).
    //     A unref-first implementation drops the last ref here and then refs
    //     freed storage -- the read below would return garbage or extinct.
    proc_set_exe_path(tgt, tgt->exe_path);

    char buf[64];
    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (char)0xAA;
    struct Spoor *e = open_pidfile_for(tgt->pid, "exe", 0);
    long n = -999;
    if (e) { n = devproc.read(e, buf, (long)sizeof(buf), 0); spoor_clunk(e); }

    // (c) the offset window: bytes [3, 3+len) of a fresh read must match.
    char wbuf[64];
    for (size_t i = 0; i < sizeof(wbuf); i++) wbuf[i] = (char)0x55;
    long wn = -999;
    struct Spoor *e2 = open_pidfile_for(tgt->pid, "exe", 0);
    if (e2) { wn = devproc.read(e2, wbuf, 4, 3); spoor_clunk(e2); }

    // Cleanup BEFORE any assert can return and strand the table link.
    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    // --- Assert (safe: nothing linked) ---
    TEST_EXPECT_EQ(n, 12L, "V-4a-0: /proc/<pid>/exe reads the whole path");
    // (a) the exact bytes, no terminator. Revert-probe: appending a '\n' or a
    //     NUL in format_exe makes n == 13 and this comparison fail.
    TEST_ASSERT(n == 12 && buf[0] == '/' && buf[1] == 'b' && buf[2] == 'i' &&
                buf[3] == 'n' && buf[4] == '/' && buf[5] == 'd' && buf[6] == 'i' &&
                buf[7] == 'o' && buf[8] == 'r' && buf[9] == 'a' && buf[10] == 'm' &&
                buf[11] == 'a',
                "V-4a-0: exe is exactly \"/bin/diorama\" -- no NUL, no newline");
    TEST_ASSERT(buf[12] == (char)0xAA, "V-4a-0: nothing written past the path");
    TEST_EXPECT_EQ(wn, 4L, "V-4a-0: offset read returns the window");
    TEST_ASSERT(wn == 4 && wbuf[0] == 'n' && wbuf[1] == '/' && wbuf[2] == 'd' &&
                wbuf[3] == 'i',
                "V-4a-0: exe[3..7) == \"n/di\" (offset window matches)");

    // (d) again, from the other side: every Path this test allocated is freed.
    //     A leaked ref (proc_free forgetting path_unref) or a double-free (the
    //     self-assign order bug) both break this equality.
    TEST_EXPECT_EQ(path_total_allocated() - alloc0,
                   path_total_freed() - freed0,
                   "V-4a-0: exe Path refs balance (no leak, no double-free)");
}

// VIVARIUM V-4b-1: /proc/<pid>/cwd -- the Territory's cwd, the source the diorama
// re-presents as Linux's /proc/self/cwd. Unlike exe this is never empty for a
// live Proc: a NULL dot_path means "/" (territory_getdot's contract), so the
// Linux consumer always gets a usable path. Bare bytes, like exe.
// VIVARIUM V-4b-2: /proc/<pid>/maps -- the VMA table the diorama re-presents as
// Linux's /proc/self/maps. Builds a synthetic address space with one VMA of each
// shape the renderer discriminates (a plain anon mapping, an anon mapping AT the
// exec stack base, and a guard VMA with no backing Burrow), then reads the file
// and checks each row. Revert-probe anchors are noted per assert.
void test_devproc_maps(void) {
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc maps target");
    tgt->state = PROC_STATE_ALIVE;
    proc_test_link(tgt);

    // (1) a plain RW anon mapping, well clear of the exec layout constants.
    const u64 plain_va = 0x0000000010000000ull;
    struct Burrow *b1 = burrow_create_anon(PAGE_SIZE, false);
    int rc1 = b1 ? burrow_map(tgt, b1, plain_va, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (b1) burrow_unref(b1);            // the mapping ref keeps it alive

    // (2) an anon mapping exactly at the stack base -> role "stack".
    struct Burrow *b2 = burrow_create_anon(PAGE_SIZE, false);
    int rc2 = b2 ? burrow_map(tgt, b2, EXEC_USER_STACK_BASE, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (b2) burrow_unref(b2);

    // (3) a guard VMA: no Burrow, prot == 0 -> type "none", role "guard".
    struct Vma *g = vma_alloc_guard(EXEC_USER_STACK_GUARD_BASE, EXEC_USER_STACK_BASE);
    int rc3 = -1;
    if (g) {
        rc3 = vma_insert(tgt, g);
        if (rc3 != 0) vma_free(g);
    }

    char buf[1024];
    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (char)0xAA;
    long n = -999;
    struct Spoor *c = open_pidfile_for(tgt->pid, "maps", 0);
    if (c) { n = devproc.read(c, buf, (long)sizeof(buf) - 1, 0); spoor_clunk(c); }
    if (n > 0) buf[n] = '\0'; else buf[0] = '\0';

    // Cleanup BEFORE any assert can return and strand the table link. proc_free
    // runs vma_drain, which releases every mapping ref -- and since we already
    // dropped our handle refs, that frees both Burrows (the I-7 dual count).
    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    // --- Assert (safe: nothing linked) ---
    TEST_EXPECT_EQ((long)rc1, 0L, "V-4b-2: mapped the plain anon VMA");
    TEST_EXPECT_EQ((long)rc2, 0L, "V-4b-2: mapped the stack-base anon VMA");
    TEST_EXPECT_EQ((long)rc3, 0L, "V-4b-2: inserted the guard VMA");
    TEST_ASSERT(n > 0, "V-4b-2: /proc/<pid>/maps reads non-empty");

    // The header names the columns, so a consumer can split without a schema.
    TEST_ASSERT(contains(buf, (size_t)n, "start-end perms off type file role\n"),
                "V-4b-2: maps leads with the column header");

    // The plain mapping: RW, private, anon-backed, no file identity, no role.
    // Revert-probe: flip the perms order, or emit `s` unconditionally, and the
    // "rw-p" here fails.
    TEST_ASSERT(contains(buf, (size_t)n, "0x10000000-0x10001000 rw-p 0x0 anon - -\n"),
                "V-4b-2: the plain anon row is exactly rw-p/anon/-/-");

    // The stack mapping: same shape, but the role column names it. Revert-probe:
    // drop the EXEC_USER_STACK_BASE arm from maps_role_name and this fails while
    // the row above still passes -- so the two are independently pinned.
    TEST_ASSERT(contains(buf, (size_t)n, " rw-p 0x0 anon - stack\n"),
                "V-4b-2: the VMA at the exec stack base carries role \"stack\"");

    // The guard VMA: prot == 0 renders "---p", a NULL Burrow renders type "none"
    // AND role "guard" -- the two are separate arms, so this pins both.
    TEST_ASSERT(contains(buf, (size_t)n, " ---p 0x0 none - guard\n"),
                "V-4b-2: a guard VMA is ---p / none / guard");

    // Ascending order is vma_insert's contract; the renderer must not reorder.
    // The guard sits one page below the stack, so its row must precede it.
    long guard_at = index_of(buf, (size_t)n, " guard\n");
    long stack_at = index_of(buf, (size_t)n, " stack\n");
    TEST_ASSERT(guard_at >= 0 && stack_at >= 0 && guard_at < stack_at,
                "V-4b-2: rows are emitted in ascending-VA order");
}

// B-2b: who may see where a Proc's code aliases lie. Driven with synthetic
// (caller, target) pairs, the prowl-5-F4 precedent; the read path that consults it
// is pinned end to end by test_devproc_maps_code_redacted.
// Votes 117 + 119: a shared anonymous mapping renders as Linux's does -- the
// share flag and its own type -- beside a private lazy mapping one variable
// away (the same mint, not shared), which stays 'p' and "lazy".
void test_devproc_maps_shared_anon(void) {
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc maps target");
    tgt->state = PROC_STATE_ALIVE;
    proc_test_link(tgt);
    const u64 sva = 0x0000000010000000ull, pva = 0x0000000010002000ull;
    struct Burrow *bs = burrow_create_anon_shared(PAGE_SIZE, tgt->as, false);
    int rcs = bs ? burrow_map(tgt, bs, sva, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (bs) burrow_unref(bs);
    struct Burrow *bp = burrow_create_anon_lazy(PAGE_SIZE);
    int rcp = bp ? burrow_map(tgt, bp, pva, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (bp) burrow_unref(bp);

    char buf[1024];
    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (char)0xAA;
    long n = -999;
    struct Spoor *c = open_pidfile_for(tgt->pid, "maps", 0);
    if (c) { n = devproc.read(c, buf, (long)sizeof(buf) - 1, 0); spoor_clunk(c); }
    if (n > 0) buf[n] = '\0'; else buf[0] = '\0';

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_EXPECT_EQ((long)rcs, 0L, "mapped the shared mapping");
    TEST_EXPECT_EQ((long)rcp, 0L, "mapped the private one");
    TEST_ASSERT(n > 0, "/proc/<pid>/maps reads non-empty");
    TEST_ASSERT(contains(buf, (size_t)n, "0x10000000-0x10001000 rw-s 0x0 shared - -\n"),
                "the shared row: rw-s, type shared");
    TEST_ASSERT(contains(buf, (size_t)n, "0x10002000-0x10003000 rw-p 0x0 lazy - -\n"),
                "control: the private row stays rw-p, type lazy");
}

// The maps read pins the space under g_proc_table_lock and renders it after the
// walk, so a long holder of the space's lock never stalls the table lock; what
// admitted the read is asked again under the lock after the render. Each leg
// acts in the window between the pin and the render, on a target mapping one
// page at 0x10000000: a page mapped there shows (the render follows the walk),
// a seal refuses the read, an exec-shaped swap of the space renders the new
// space (a second render), and a target unlinked there reads as gone. A last
// leg seals AFTER the render, before the read is admitted again: a read that
// asked before it rendered would hand the rows out. The idle leg reads the
// space's references in the window, where the pin must be held; every leg checks
// that the read dropped it, and the swap's second pin, on the other space.
static struct Proc *g_mw_target, *g_mw_other;
static int          g_mw_calls, g_mw_map_rc, g_mw_window_refs;

static void mw_nothing(void) {
    g_mw_calls++;
    g_mw_window_refs = addrspace_ref_count(g_mw_target->as);
}
static void mw_map(void) {
    g_mw_calls++;
    struct Burrow *b = burrow_create_anon_lazy(PAGE_SIZE);
    g_mw_map_rc = b ? burrow_map(g_mw_target, b, 0x10004000ull, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (b) burrow_unref(b);
}
static void mw_seal(void)   { g_mw_calls++; proc_seal(g_mw_target, PROC_FLAG_NODUMP); }
static void mw_unlink(void) { g_mw_calls++; proc_test_unlink(g_mw_target); }
static void mw_swap(void) {
    if (g_mw_calls++ != 0) return;              // one exec: the second render is the new space
    irq_state_t s = proc_table_lock_acquire();
    struct AddrSpace *as = g_mw_target->as;
    g_mw_target->as = g_mw_other->as;
    g_mw_other->as  = as;
    proc_table_lock_release(s);
}

void test_devproc_maps_render_after_the_walk(void) {
    static void (*const window[])(void)   = { mw_nothing, mw_map, mw_seal, mw_swap, mw_unlink, NULL };
    static void (*const rendered[])(void) = { NULL, NULL, NULL, NULL, NULL, mw_seal };
    enum { LEGS = (int)(sizeof(window) / sizeof(window[0])) };
    long got[LEGS];
    bool built[LEGS], first_row[LEGS], new_row[LEGS], other_row[LEGS];
    int  calls[LEGS], refs_before[LEGS], refs_after[LEGS], orefs_before[LEGS], orefs_after[LEGS];
    char buf[1024];
    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    g_mw_map_rc = -9;
    g_mw_window_refs = -1;
    for (int i = 0; i < LEGS; i++) {
        got[i] = -2;
        built[i] = first_row[i] = new_row[i] = other_row[i] = false;
        calls[i] = refs_before[i] = refs_after[i] = orefs_before[i] = orefs_after[i] = -1;
        struct Proc *tgt = proc_alloc();
        struct Proc *oth = proc_alloc();
        struct Burrow *b = burrow_create_anon_lazy(PAGE_SIZE);
        struct Burrow *ob = burrow_create_anon_lazy(PAGE_SIZE);
        if (tgt && oth && b && ob) {
            tgt->principal_id = th->proc->principal_id;
            tgt->state        = PROC_STATE_ALIVE;
            tgt->caps         = 0;
            built[i] = burrow_map(tgt, b, 0x10000000ull, PAGE_SIZE, VMA_PROT_RW) == 0 &&
                       burrow_map(oth, ob, 0x10008000ull, PAGE_SIZE, VMA_PROT_RW) == 0;
        }
        if (b)  burrow_unref(b);
        if (ob) burrow_unref(ob);
        struct AddrSpace *own = tgt ? tgt->as : NULL;
        struct AddrSpace *oas = oth ? oth->as : NULL;
        if (built[i]) {
            proc_test_link(tgt);
            struct Spoor *f = open_pidfile_for(tgt->pid, "maps", 0);
            g_mw_target = tgt;
            g_mw_other  = oth;
            g_mw_calls  = 0;
            refs_before[i]  = addrspace_ref_count(own);
            orefs_before[i] = addrspace_ref_count(oas);
            devproc_maps_test_set_window_hook(window[i]);
            devproc_maps_test_set_rendered_hook(rendered[i]);
            for (size_t k = 0; k < sizeof(buf); k++) buf[k] = 0;
            got[i] = f ? devproc.read(f, buf, (long)sizeof(buf) - 1, 0) : -3;
            devproc_maps_test_set_rendered_hook(NULL);
            devproc_maps_test_set_window_hook(NULL);
            calls[i] = g_mw_calls;
            refs_after[i]  = addrspace_ref_count(own);
            orefs_after[i] = addrspace_ref_count(oas);
            const size_t n = got[i] > 0 ? (size_t)got[i] : 0;
            first_row[i] = contains(buf, n, "0x10000000-0x10001000 rw-p");
            new_row[i]   = contains(buf, n, "0x10004000-0x10005000 rw-p");
            other_row[i] = contains(buf, n, "0x10008000-0x10009000 rw-p");
            if (f) spoor_clunk(f);
            if (tgt->as != own) {                   // undo the swap
                oth->as = tgt->as;
                tgt->as = own;
            }
            if (window[i] != mw_unlink) proc_test_unlink(tgt);
        }
        if (tgt) { tgt->state = PROC_STATE_ZOMBIE; proc_free(tgt); }
        if (oth) { oth->state = PROC_STATE_ZOMBIE; proc_free(oth); }
    }

    for (int i = 0; i < LEGS; i++) TEST_ASSERT(built[i], "each leg's target and its other space");
    for (int i = 0; i < LEGS; i++) {
        TEST_EXPECT_EQ(refs_after[i], refs_before[i], "the read dropped its pin");
        TEST_EXPECT_EQ(orefs_after[i], orefs_before[i], "and any pin on the other space (the swap's second render)");
    }
    TEST_ASSERT(got[0] > 0 && first_row[0], "control: past an idle window, the target's row");
    TEST_EXPECT_EQ(calls[0], 1, "control: one render");
    TEST_EXPECT_EQ(g_mw_window_refs, refs_before[0] + 1, "the walk pinned the space it renders");
    TEST_EXPECT_EQ(g_mw_map_rc, 0, "the window mapped a second page");
    TEST_ASSERT(got[1] > 0 && first_row[1] && new_row[1],
                "a page mapped after the walk shows: the render follows it");
    TEST_EXPECT_EQ(got[2], (long)-T_E_ACCES, "a seal landing before the render refuses the read");
    TEST_EXPECT_EQ(calls[3], 2, "the swap: a second render");
    TEST_ASSERT(got[3] > 0 && other_row[3] && !first_row[3],
                "an exec-shaped swap renders the new space, not the one pinned first");
    TEST_EXPECT_EQ(got[4], -1L, "a Proc gone during the render reads as gone");
    TEST_EXPECT_EQ(calls[5], 1, "the seal landed after the render");
    TEST_EXPECT_EQ(got[5], (long)-T_E_ACCES, "a seal landing after the render, before the read is admitted, refuses it");
}

void test_devproc_maps_code_visible(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");
    target->principal_id = 0xA11CEu;
    target->caps         = 0;

    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    bool foreign = devproc_maps_code_visible(caller, target);
    caller->principal_id = 0xA11CEu;
    bool owner = devproc_maps_code_visible(caller, target);
    target->caps = CAP_JIT;                          // a cap the owner lacks
    bool uncovered = devproc_maps_code_visible(caller, target);
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_DEBUG;
    bool debug = devproc_maps_code_visible(caller, target);
    target->proc_flags |= PROC_FLAG_NOTRACE;
    bool debug_notrace = devproc_maps_code_visible(caller, target);
    bool self_notrace  = devproc_maps_code_visible(target, target);
    bool self_debug    = devproc_debug_authorized(target, target);
    bool nobody        = devproc_maps_code_visible(NULL, target);

    caller->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    target->state = PROC_STATE_ZOMBIE;
    proc_free(target);

    TEST_ASSERT(!foreign, "B-2b: a non-owner without caps does not see code addresses");
    TEST_ASSERT(owner, "B-2b: the owner whose caps cover the target does");
    TEST_ASSERT(!uncovered, "B-2b: an owner lacking one of the target's caps does not");
    TEST_ASSERT(debug, "B-2b: CAP_DEBUG does");
    TEST_ASSERT(!debug_notrace, "B-2b: nobody else does once the target is NOTRACE");
    TEST_ASSERT(!self_debug, "B-2b: (control) I-39 refuses a NOTRACE Proc even to itself");
    TEST_ASSERT(self_notrace, "B-2b: but a Proc always sees its own code addresses");
    TEST_ASSERT(!nobody, "B-2b: a reader with no Proc sees none");
}

// "0x<hex>-": how a maps row starting at `va` begins (fmt_hex's format).
static void maps_va_prefix(u64 va, char out[24]) {
    char d[16];
    int m = 0, n = 0;
    out[n++] = '0'; out[n++] = 'x';
    if (va == 0) d[m++] = '0';
    while (va) { u64 x = va & 0xfu; d[m++] = (char)(x < 10u ? '0' + x : 'a' + (x - 10u)); va >>= 4; }
    while (m) out[n++] = d[--m];
    out[n++] = '-';
    out[n] = '\0';
}

static long maps_count(const char *buf, size_t n, const char *needle) {
    long c = 0;
    size_t k = 0;
    while (needle[k]) k++;
    for (size_t i = 0; k && i + k <= n; i++) {
        size_t j = 0;
        while (j < k && buf[i + j] == needle[j]) j++;
        if (j == k) c++;
    }
    return c;
}

static long maps_read(int pid, char *buf, long cap) {
    long n = -2;
    struct Spoor *c = open_pidfile_for(pid, "maps", 0);
    if (c) { n = devproc.read(c, buf, cap - 1, 0); spoor_clunk(c); }
    buf[n > 0 ? n : 0] = '\0';
    return n;
}

static u8 g_maps_thunk[12] = { 0x40, 0x05, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6 };

// B-2b audit F2: /proc/<pid>/maps of a Proc holding code regions. A reader without
// debug authority gets every code row with zeroed addresses, after every other row
// and grouped by permission, so its listing is the SAME bytes whichever addresses
// the aliases drew; the owner (one variable away: the target's principal) gets
// the real addresses. The anon page at the window's top is above every alias, so
// a zeroed row left in address order would precede it. The target is a live JIT
// holder and the reader holds CAP_JIT for both reads, so the owner's caps cover it.
void test_devproc_maps_code_redacted(void) {
    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    struct Proc *rp = th->proc;
    const caps_t rp_caps = rp->caps;
    const u32 self_principal = th->proc->principal_id;
    const u32 foreign = (self_principal == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
    const u64 low_va = 0x0000000010000000ull;
    const u64 top_va = EXEC_USER_BURROW_TOP - PAGE_SIZE;
    const u64 jit_len = 2ull * PAGE_SIZE;

    enum { ROOM = 2048 };
    char *const a1 = test_scratch(ROOM);
    char *const a2 = test_scratch(ROOM);
    char *const b1 = test_scratch(ROOM);
    char *const b2 = test_scratch(ROOM);
    if (!a1 || !a2 || !b1 || !b2) return;
    long na1 = -2, na2 = -2, nb1 = -2, nb2 = -2;
    int  rc_low = -1, rc_top = -1;
    s64  rc_c1 = -1, rc_s1 = -1, rc_c2 = -1, rc_s2 = -1, rc_d1 = -1, rc_e1 = -1;
    u64  w1 = 0, x1 = 0, s1 = 0, w2 = 0, x2 = 0, s2 = 0;

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc the maps target");
    tgt->state = PROC_STATE_ALIVE;
    tgt->caps  = CAP_JIT;
    proc_test_link(tgt);

    struct Burrow *bl = burrow_create_anon(PAGE_SIZE, false);
    rc_low = bl ? burrow_map(tgt, bl, low_va, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (bl) burrow_unref(bl);
    struct Burrow *bt = burrow_create_anon(PAGE_SIZE, false);
    rc_top = bt ? burrow_map(tgt, bt, top_va, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (bt) burrow_unref(bt);

    rc_c1 = sys_jit_create_region(tgt, jit_len, &w1, &x1);
    rc_s1 = sys_jit_create_sealed_region(tgt, g_maps_thunk, 0, sizeof g_maps_thunk, &s1);
    rp->caps |= CAP_JIT;
    tgt->principal_id = foreign;
    na1 = maps_read(tgt->pid, a1, (long)ROOM);
    tgt->principal_id = self_principal;
    nb1 = maps_read(tgt->pid, b1, (long)ROOM);

    // The same shapes again, at whatever addresses the aliases draw this time.
    rc_d1 = rc_c1 == 0 ? sys_jit_destroy_for_proc(tgt, w1) : -1;
    rc_e1 = rc_s1 == 0 ? sys_jit_destroy_for_proc(tgt, s1) : -1;
    rc_c2 = sys_jit_create_region(tgt, jit_len, &w2, &x2);
    rc_s2 = sys_jit_create_sealed_region(tgt, g_maps_thunk, 0, sizeof g_maps_thunk, &s2);
    tgt->principal_id = foreign;
    na2 = maps_read(tgt->pid, a2, (long)ROOM);
    tgt->principal_id = self_principal;
    nb2 = maps_read(tgt->pid, b2, (long)ROOM);
    rp->caps = rp_caps;

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_EXPECT_EQ((long)rc_low, 0L, "mapped the low anon page");
    TEST_EXPECT_EQ((long)rc_top, 0L, "mapped the anon page at the window's top");
    TEST_EXPECT_EQ(rc_c1, 0, "created a writer/exec region");
    TEST_EXPECT_EQ(rc_s1, 0, "created a sealed region");
    TEST_EXPECT_EQ(rc_d1, 0, "destroyed the region");
    TEST_EXPECT_EQ(rc_e1, 0, "destroyed the sealed region");
    TEST_EXPECT_EQ(rc_c2, 0, "created the region again");
    TEST_EXPECT_EQ(rc_s2, 0, "created the sealed region again");
    TEST_ASSERT(na1 > 0 && na2 > 0 && nb1 > 0 && nb2 > 0, "all four reads returned rows");

    char pw[24], px[24], ps[24], ptop[24];
    maps_va_prefix(w1, pw); maps_va_prefix(x1, px); maps_va_prefix(s1, ps);
    maps_va_prefix(top_va, ptop);

    // The owner: real addresses (the positive control for every negative below).
    TEST_ASSERT(contains(b1, (size_t)nb1, pw) && contains(b1, (size_t)nb1, px) &&
                contains(b1, (size_t)nb1, ps),
                "B-2b: the owner reads every code alias's address");

    // The foreign reader: none of them.
    TEST_ASSERT(!contains(a1, (size_t)na1, pw), "B-2b: a foreign reader does not see the writer's address");
    TEST_ASSERT(!contains(a1, (size_t)na1, px), "B-2b: nor the exec alias's");
    TEST_ASSERT(!contains(a1, (size_t)na1, ps), "B-2b: nor the sealed alias's");
    TEST_ASSERT(contains(a1, (size_t)na1, "0x10000000-0x10001000 rw-p 0x0 anon - -\n"),
                "B-2b: the other rows keep their addresses");
    TEST_EXPECT_EQ(maps_count(a1, (size_t)na1, "0x0-0x0 rw-p 0x0 code - -\n"), 1L,
                   "B-2b: one zeroed writer row");
    TEST_EXPECT_EQ(maps_count(a1, (size_t)na1, "0x0-0x0 r-xp 0x0 code - -\n"), 1L,
                   "B-2b: one zeroed exec row");
    TEST_EXPECT_EQ(maps_count(a1, (size_t)na1, "0x0-0x0 --xp 0x0 code - -\n"), 1L,
                   "B-2b: one zeroed execute-only row");

    // Placement: after every other row, grouped by permission class.
    long top_at = index_of(a1, (size_t)na1, ptop);
    long rw_at  = index_of(a1, (size_t)na1, "0x0-0x0 rw-p");
    long xo_at  = index_of(a1, (size_t)na1, "0x0-0x0 --xp");
    long rx_at  = index_of(a1, (size_t)na1, "0x0-0x0 r-xp");
    TEST_ASSERT(top_at >= 0 && rw_at > top_at && xo_at > top_at && rx_at > top_at,
                "B-2b: the zeroed rows follow the highest other row");
    TEST_ASSERT(rw_at < xo_at && xo_at < rx_at, "B-2b: in permission-class order");

    // Independence: new addresses, the same bytes for the foreign reader -- while
    // the owner's listing changed, so the addresses really did move.
    bool same_a = na1 == na2;
    for (long i = 0; same_a && i < na1; i++) if (a1[i] != a2[i]) same_a = false;
    bool same_b = nb1 == nb2;
    for (long i = 0; same_b && i < nb1; i++) if (b1[i] != b2[i]) same_b = false;
    TEST_ASSERT(!same_b, "B-2b: (control) the owner's listing changed with the addresses");
    TEST_ASSERT(same_a, "B-2b: the foreign reader's listing did not");
}

// B-2b audit F2: a listing the buffer truncates prints no code rows to a reader
// without debug authority. A cluster of anon pages at the window's top -- more
// rows than the buffer holds -- puts the truncation above every alias, so the
// walk has counted the code rows by the time it stops; printing them would say
// they lie below the cut. The owner's listing, which shows the aliases in place,
// is the control that they really are below it.
void test_devproc_maps_code_truncated(void) {
    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    struct Proc *rp = th->proc;
    const caps_t rp_caps = rp->caps;
    const u32 self_principal = th->proc->principal_id;
    const u32 foreign = (self_principal == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
    enum { CLUSTER = 64 };                            // > 2048 / ~48-byte rows
    const u64 cluster_va = EXEC_USER_BURROW_TOP - 2ull * CLUSTER * PAGE_SIZE;

    enum { ROOM = 2048 };
    char *const fa = test_scratch(ROOM);
    char *const ow = test_scratch(ROOM);
    if (!fa || !ow) return;
    long nf = -2, no = -2;
    int mapped = 0;
    s64 rc = -1;
    u64 w = 0, x = 0;

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc the maps target");
    tgt->state = PROC_STATE_ALIVE;
    proc_test_link(tgt);
    for (int i = 0; i < CLUSTER; i++) {              // a page, then a hole: no two adjacent
        struct Burrow *b = burrow_create_anon(PAGE_SIZE, false);
        if (b && burrow_map(tgt, b, cluster_va + 2ull * (u64)i * PAGE_SIZE, PAGE_SIZE,
                            VMA_PROT_RW) == 0)
            mapped++;
        if (b) burrow_unref(b);
    }
    tgt->caps = CAP_JIT;
    rc = sys_jit_create_region(tgt, 2ull * PAGE_SIZE, &w, &x);
    rp->caps |= CAP_JIT;
    tgt->principal_id = foreign;
    nf = maps_read(tgt->pid, fa, (long)ROOM);
    tgt->principal_id = self_principal;
    no = maps_read(tgt->pid, ow, (long)ROOM);
    rp->caps = rp_caps;

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_EXPECT_EQ((long)mapped, (long)CLUSTER, "mapped the cluster");
    TEST_EXPECT_EQ(rc, 0, "created a writer/exec region below it");
    TEST_ASSERT(nf > 0 && no > 0, "both reads returned rows");
    char last[24];
    maps_va_prefix(cluster_va + 2ull * (CLUSTER - 1) * PAGE_SIZE, last);
    TEST_ASSERT(!contains(ow, (size_t)no, last) && !contains(fa, (size_t)nf, last),
                "B-2b: (premise) the buffer truncates both listings inside the cluster");
    TEST_EXPECT_EQ(maps_count(ow, (size_t)no, " code - -\n"), 2L,
                   "B-2b: (control) the owner sees both aliases, below the cut");
    TEST_EXPECT_EQ(maps_count(fa, (size_t)nf, " code - -\n"), 0L,
                   "B-2b: a foreign reader's truncated listing prints no code row");
    TEST_ASSERT(fa[nf - 1] == '\n', "B-2b: and ends on a whole row");
}

// B-2b audit r2: the zeroed rows of a complete listing take their room from the
// end -- whole rows dropped until they fit. Fifty 40-byte anon rows below the
// window fill 2035 of 2048 bytes, and three 26-byte zeroed rows need 78: the foreign
// reader's listing loses the last two anon rows and carries all three zeroed
// ones. The owner's, which prints the aliases in place above the anon rows, keeps
// all fifty -- the premise that they fit.
void test_devproc_maps_code_trimmed(void) {
    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    struct Proc *rp = th->proc;
    const caps_t rp_caps = rp->caps;
    const u32 self_principal = rp->principal_id;
    const u32 foreign = (self_principal == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
    enum { ROWS = 50 };
    const u64 base_va = 0x0000000010000000ull;

    enum { ROOM = 2048 };
    char *const fa = test_scratch(ROOM);
    char *const ow = test_scratch(ROOM);
    if (!fa || !ow) return;
    long nf = -2, no = -2;
    int mapped = 0;
    s64 rc_c = -1, rc_s = -1;
    u64 w = 0, x = 0, s = 0;

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc the maps target");
    tgt->state = PROC_STATE_ALIVE;
    tgt->caps  = CAP_JIT;
    proc_test_link(tgt);
    for (int i = 0; i < ROWS; i++) {                 // a page, then a hole: no two adjacent
        struct Burrow *b = burrow_create_anon(PAGE_SIZE, false);
        if (b && burrow_map(tgt, b, base_va + 2ull * (u64)i * PAGE_SIZE, PAGE_SIZE,
                            VMA_PROT_RW) == 0)
            mapped++;
        if (b) burrow_unref(b);
    }
    rc_c = sys_jit_create_region(tgt, 2ull * PAGE_SIZE, &w, &x);
    rc_s = sys_jit_create_sealed_region(tgt, g_maps_thunk, 0, sizeof g_maps_thunk, &s);
    rp->caps |= CAP_JIT;
    tgt->principal_id = foreign;
    nf = maps_read(tgt->pid, fa, (long)ROOM);
    tgt->principal_id = self_principal;
    no = maps_read(tgt->pid, ow, (long)ROOM);
    rp->caps = rp_caps;

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_EXPECT_EQ((long)mapped, (long)ROWS, "mapped the anon rows");
    TEST_EXPECT_EQ(rc_c, 0, "created a writer/exec region");
    TEST_EXPECT_EQ(rc_s, 0, "created a sealed region");
    TEST_ASSERT(nf > 0 && no > 0, "both reads returned rows");
    char kept[24], dropped[24], last[24];
    maps_va_prefix(base_va + 2ull * (ROWS - 3) * PAGE_SIZE, kept);
    maps_va_prefix(base_va + 2ull * (ROWS - 2) * PAGE_SIZE, dropped);
    maps_va_prefix(base_va + 2ull * (ROWS - 1) * PAGE_SIZE, last);
    TEST_EXPECT_EQ(maps_count(ow, (size_t)no, " rw-p 0x0 anon - -\n"), (long)ROWS,
                   "B-2b: (premise) every anon row fits the owner's listing");
    TEST_EXPECT_EQ(maps_count(fa, (size_t)nf, "0x0-0x0 rw-p 0x0 code - -\n"), 1L,
                   "B-2b: the trimmed listing carries the zeroed writer row");
    TEST_EXPECT_EQ(maps_count(fa, (size_t)nf, "0x0-0x0 r-xp 0x0 code - -\n"), 1L,
                   "B-2b: and the zeroed exec row");
    TEST_EXPECT_EQ(maps_count(fa, (size_t)nf, "0x0-0x0 --xp 0x0 code - -\n"), 1L,
                   "B-2b: and the zeroed execute-only row");
    TEST_EXPECT_EQ(maps_count(fa, (size_t)nf, " rw-p 0x0 anon - -\n"), (long)(ROWS - 2),
                   "B-2b: room for them came from the last two anon rows");
    TEST_ASSERT(contains(fa, (size_t)nf, kept) && !contains(fa, (size_t)nf, dropped) &&
                !contains(fa, (size_t)nf, last),
                "B-2b: the rows dropped are the highest ones, whole");
    TEST_ASSERT(fa[nf - 1] == '\n', "B-2b: and the listing ends on a whole row");
}

// B-2b audit r2: the walk's budget. A withheld row takes no buffer, so the walk
// counts it against as many zeroed rows as the buffer holds -- (2048 - 35) / 26 =
// 77 -- and stops past that; a stopped walk prints no zeroed row. The region count
// is derived from the same two lengths (a hand count of the row once said 27, and
// 76 aliases then fit the budget), and every alias lies below the anon page at the
// window's top, so the foreign reader gets the header and nothing else. The owner,
// whose rows show the aliases in place, gets a listing the buffer truncates among
// them: the control that they are there and lie below the top row.
void test_devproc_maps_code_budget_stop(void) {
    struct Thread *th = current_thread();
    TEST_ASSERT(th && th->proc, "test thread has a proc");
    struct Proc *rp = th->proc;
    const caps_t rp_caps = rp->caps;
    const u32 self_principal = rp->principal_id;
    const u32 foreign = (self_principal == 0x0D0D0D0Du) ? 0x0E0E0E0Eu : 0x0D0D0D0Du;
    const u64 top_va = EXEC_USER_BURROW_TOP - PAGE_SIZE;
    static const char header[] = "start-end perms off type file role\n";
    static const char zeroed[] = "0x0-0x0 ---p 0x0 code - -\n";
    const long budget  = (2048L - (long)(sizeof header - 1)) / (long)(sizeof zeroed - 1);
    const int  regions = (int)(budget / 2) + 1;      // two aliases each: past the budget

    enum { ROOM = 2048 };
    char *const fa = test_scratch(ROOM);
    char *const ow = test_scratch(ROOM);
    if (!fa || !ow) return;
    long nf = -2, no = -2;
    int rc_top = -1, made = 0;

    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc the maps target");
    tgt->state = PROC_STATE_ALIVE;
    tgt->caps  = CAP_JIT;
    proc_test_link(tgt);
    struct Burrow *bt = burrow_create_anon(PAGE_SIZE, false);
    rc_top = bt ? burrow_map(tgt, bt, top_va, PAGE_SIZE, VMA_PROT_RW) : -1;
    if (bt) burrow_unref(bt);
    for (int i = 0; i < regions; i++) {
        u64 w = 0, x = 0;
        if (sys_jit_create_region(tgt, PAGE_SIZE, &w, &x) == 0) made++;
    }
    rp->caps |= CAP_JIT;
    tgt->principal_id = foreign;
    nf = maps_read(tgt->pid, fa, (long)ROOM);
    tgt->principal_id = self_principal;
    no = maps_read(tgt->pid, ow, (long)ROOM);
    rp->caps = rp_caps;

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);

    TEST_EXPECT_EQ((long)rc_top, 0L, "mapped the anon page at the window's top");
    TEST_EXPECT_EQ((long)made, (long)regions, "created every region");
    TEST_ASSERT(nf > 0 && no > 0, "both reads returned rows");
    char ptop[24];
    maps_va_prefix(top_va, ptop);
    TEST_ASSERT(maps_count(ow, (size_t)no, " code - -\n") > 0 && !contains(ow, (size_t)no, ptop),
                "B-2b: (control) the owner's listing shows aliases, cut below the top row");
    TEST_EXPECT_EQ(nf, (long)(sizeof header - 1),
                   "B-2b: past the budget the foreign reader gets the header alone");
    TEST_ASSERT(contains(fa, (size_t)nf, header), "B-2b: (and it is the header)");
}

// The image's record of the holders that have left it (DEBUG-FS-DESIGN 3.3). A
// code region is CAP_JIT's authority held by the IMAGE: an RFMEM child, born
// without the cap, keeps the aliases once their creator is reaped. Driven as that
// shape: a second Proc sharing the creator's space, the creator then freed (the
// proc_free departure). The cover must still ask for CAP_JIT, or an owner without
// the cap takes total control of a writer/exec pair, and sees where it lies -- and
// it still must once the aliases are gone, because what the creator held is in the
// record until exec. The creator is never linked into the table, so only the
// record can refuse here. Controls one variable away: the same orphan before its
// creator left, and a caller holding CAP_JIT.
void test_devproc_debug_cover_weighs_departed(void) {
    struct Proc *maker  = proc_alloc();
    struct Proc *orphan = maker ? proc_alloc_in(maker->as, proc_default_page_budget()) : NULL;
    struct Proc *caller = proc_alloc();
    const bool built = maker && orphan && caller;
    bool bare = false, orphaned = false, orphaned_maps = false, with_jit = false, after = true;
    s64 rc = -1, rd = -1;
    u64 w = 0, x = 0;

    if (built) {
        maker->principal_id  = 0xA11CEu;
        orphan->principal_id = 0xA11CEu;
        caller->principal_id = 0xA11CEu;
        maker->caps  = CAP_JIT;
        orphan->caps = 0;
        caller->caps = 0;
        rc = sys_jit_create_region(maker, 2ull * PAGE_SIZE, &w, &x);
        bare = devproc_debug_authorized(caller, orphan);
        maker->state = PROC_STATE_ZOMBIE;            // reaped: the aliases stay
        proc_free(maker);
        maker = NULL;
        orphaned      = devproc_debug_authorized(caller, orphan);
        orphaned_maps = devproc_maps_code_visible(caller, orphan);
        caller->caps  = CAP_JIT;
        with_jit      = devproc_debug_authorized(caller, orphan);
        caller->caps  = 0;
        rd    = rc == 0 ? sys_jit_destroy_for_proc(orphan, w) : -1;
        after = devproc_debug_authorized(caller, orphan);
    }
    if (maker)  { maker->state  = PROC_STATE_ZOMBIE; proc_free(maker); }
    if (orphan) { orphan->state = PROC_STATE_ZOMBIE; proc_free(orphan); }
    if (caller) { caller->state = PROC_STATE_ZOMBIE; proc_free(caller); }

    TEST_ASSERT(built, "proc_alloc the creator, its RFMEM child and the caller");
    TEST_EXPECT_EQ(rc, 0, "the creator made a writer/exec region");
    TEST_EXPECT_EQ(rd, 0, "the orphan destroyed it");
    TEST_ASSERT(bare, "(control) before the creator leaves, the walk cannot see it (never linked) and "
                      "the record is empty, so the capless owner covers the child");
    TEST_ASSERT(!orphaned, "once the creator has left, the record still asks for CAP_JIT");
    TEST_ASSERT(!orphaned_maps, "nor does the capless owner see where the aliases lie");
    TEST_ASSERT(with_jit, "(control) an owner holding CAP_JIT is admitted");
    TEST_ASSERT(!after, "the record is sticky: the aliases gone, the image still asks for CAP_JIT");
}

// A seal outlives the holder that took it. Seals do not cross fork, so an RFMEM
// child taken AFTER its parent sealed carries no bit of its own; the join read the
// parent's bit while the parent mapped the image, and nothing once it was reaped --
// while the sealed bytes are still the child's. The bits are written DIRECTLY on
// the parent, as test_devproc_image_seal_join does, so no stamp can supply them to
// the child. Control one variable away: an unsealed parent's orphan, whose maps a
// peer reads.
void test_devproc_seal_outlives_its_holder(void) {
    struct Proc *e  = proc_alloc();
    struct Proc *c  = e ? proc_alloc_in(e->as, e->page_budget) : NULL;
    struct Proc *e2 = proc_alloc();
    struct Proc *c2 = e2 ? proc_alloc_in(e2->as, e2->page_budget) : NULL;
    struct Proc *b  = proc_alloc();
    const bool built = e && c && e2 && c2 && b;
    bool premise = false, traced = true, traced_control = false;
    long sealed_maps = -2, control_maps = -2;
    char buf[512];

    if (built) {
        struct Thread *th = current_thread();
        u32 who = th && th->proc ? th->proc->principal_id : 0xA11CEu;
        e->principal_id = c->principal_id = e2->principal_id = c2->principal_id = who;
        b->principal_id = who;
        e->caps = c->caps = e2->caps = c2->caps = b->caps = 0;
        __atomic_fetch_or(&e->proc_flags, PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE, __ATOMIC_RELAXED);
        premise = (c->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0 &&
                  (e2->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0;
        e->state = PROC_STATE_ZOMBIE;
        proc_free(e);
        e = NULL;
        e2->state = PROC_STATE_ZOMBIE;
        proc_free(e2);
        e2 = NULL;
        c->state = c2->state = PROC_STATE_ALIVE;
        proc_test_link(c);
        proc_test_link(c2);
        struct Spoor *m = open_pidfile_for(c->pid, "maps", 0);
        sealed_maps = m ? devproc.read(m, buf, (long)sizeof(buf), 0) : -2;
        if (m) spoor_clunk(m);
        struct Spoor *m2 = open_pidfile_for(c2->pid, "maps", 0);
        control_maps = m2 ? devproc.read(m2, buf, (long)sizeof(buf), 0) : -2;
        if (m2) spoor_clunk(m2);
        traced = devproc_debug_authorized(b, c);
        traced_control = devproc_debug_authorized(b, c2);
        proc_test_unlink(c2);
        proc_test_unlink(c);
    }
    if (e)  { e->state  = PROC_STATE_ZOMBIE; proc_free(e); }
    if (e2) { e2->state = PROC_STATE_ZOMBIE; proc_free(e2); }
    if (c)  { c->state  = PROC_STATE_ZOMBIE; proc_free(c); }
    if (c2) { c2->state = PROC_STATE_ZOMBIE; proc_free(c2); }
    if (b)  { b->state  = PROC_STATE_ZOMBIE; proc_free(b); }

    TEST_ASSERT(built, "alloc two sharing pairs and the peer");
    TEST_ASSERT(premise, "premise: neither orphan nor the control parent carries a seal bit");
    TEST_EXPECT_EQ(sealed_maps, (long)-T_E_ACCES,
                   "the sealed parent gone, its NODUMP still refuses the orphan's maps");
    TEST_ASSERT(!traced, "and its NOTRACE still refuses control of the orphan");
    TEST_ASSERT(control_maps >= 0, "(control) an unsealed parent's orphan reads");
    TEST_ASSERT(traced_control, "(control) and the same peer controls the unsealed parent's orphan");
}

// The taint rides the record too. Today it is redundant there -- the taint is
// inherited at fork and stamped onto every mapper -- so this pins the record's
// own arm: a departed holder whose bit is written DIRECTLY (no stamp reaches the
// orphan) still refuses the orphan's elevation, at the real legate stamp, while
// an untainted creator's orphan elevates.
void test_devproc_taint_outlives_its_holder(void) {
    struct Proc *e  = proc_alloc();
    struct Proc *c  = e ? proc_alloc_in(e->as, e->page_budget) : NULL;
    struct Proc *e2 = proc_alloc();
    struct Proc *c2 = e2 ? proc_alloc_in(e2->as, e2->page_budget) : NULL;
    const bool built = e && c && e2 && c2;
    bool premise = false;
    int tainted_rc = 0, clean_rc = -1;

    if (built) {
        e->caps = c->caps = e2->caps = c2->caps = 0;
        __atomic_fetch_or(&e->proc_flags, PROC_FLAG_DEBUG_TAINTED, __ATOMIC_RELAXED);
        premise = (c->proc_flags & PROC_FLAG_DEBUG_TAINTED) == 0 &&
                  (c2->proc_flags & PROC_FLAG_DEBUG_TAINTED) == 0;
        e->state = PROC_STATE_ZOMBIE;
        proc_free(e);
        e = NULL;
        e2->state = PROC_STATE_ZOMBIE;
        proc_free(e2);
        e2 = NULL;
        c->state = c2->state = PROC_STATE_ALIVE;
        proc_test_link(c);
        proc_test_link(c2);
        tainted_rc = proc_become_legate(c, CAP_KILL, 1u, 0u, 0u);
        clean_rc   = proc_become_legate(c2, CAP_KILL, 1u, 0u, 0u);
        proc_test_unlink(c2);
        proc_test_unlink(c);
    }
    if (e)  { e->state  = PROC_STATE_ZOMBIE; proc_free(e); }
    if (e2) { e2->state = PROC_STATE_ZOMBIE; proc_free(e2); }
    if (c)  { c->state  = PROC_STATE_ZOMBIE; proc_free(c); }
    if (c2) { c2->state = PROC_STATE_ZOMBIE; proc_free(c2); }

    TEST_ASSERT(built, "alloc two sharing pairs");
    TEST_ASSERT(premise, "premise: neither orphan carries the taint itself");
    TEST_ASSERT(tainted_rc != 0, "a tainted creator gone, its orphan still may not elevate");
    TEST_EXPECT_EQ(clean_rc, 0, "(control) an untainted creator's orphan elevates");
}

// The ZOMBIE transition records the departing holder, before any reap: the
// record must hold the child's caps and its seal while the child is a zombie
// nobody has waited for yet, which is the window a reap's unlink used to open
// (the walk stops seeing the Proc there, and proc_free has not run). Driven
// through the real rfork, proc_seal and exits, on proc_become_zombie_locked
// itself; the space stays alive through a second holder the child takes on the
// way out, and after the reap that holder's maps still read sealed. The child is
// spawned with CAP_ALL: the plain rfork carves a kernel child to CAP_NONE, and a
// zero would satisfy every equality below.
static struct {
    struct AddrSpace *as;
    struct Proc      *holder;
    caps_t            caps;
    caps_t            before;
    caps_t            after_exec;
    u32               guards_before;
    u32               guards_after;
    volatile u32      done;
} g_departure;

static void zombie_departure_thunk(void *arg) {
    (void)arg;
    struct Proc *me = current_thread()->proc;
    g_departure.as     = me->as;
    g_departure.holder = proc_alloc_in(me->as, me->page_budget);
    g_departure.caps   = __atomic_load_n(&me->caps, __ATOMIC_ACQUIRE);
    g_departure.before = __atomic_load_n(&me->as->caps_ever, __ATOMIC_ACQUIRE);
    g_departure.guards_before = __atomic_load_n(&me->as->guards_ever, __ATOMIC_ACQUIRE);
    proc_seal(me, PROC_FLAG_NODUMP);
    __atomic_store_n(&g_departure.done, 1u, __ATOMIC_RELEASE);
    exits("ok");
}

void test_devproc_zombie_records_departure(void) {
    g_departure.as = NULL; g_departure.holder = NULL;
    g_departure.caps = 0; g_departure.before = ~0ull; g_departure.done = 0;
    g_departure.guards_before = ~0u;
    int pid = rfork_with_caps(RFPROC, zombie_departure_thunk, NULL, CAP_ALL);
    bool zombie = false;
    caps_t recorded = 0;
    u32 sealed = 0;
    long holder_maps = -2;
    char buf[256];
    if (pid > 0) {
        struct test_limit deadline = test_limit(TEST_YIELD_BUDGET_NS);
        while (test_limit_left(&deadline)) {
            struct Proc *q = proc_find_by_pid(pid);
            if (q && __atomic_load_n(&q->state, __ATOMIC_ACQUIRE) == PROC_STATE_ZOMBIE) {
                zombie = true;
                break;
            }
            sched();
        }
        // The state was read lock-free, and the transition stores it plainly
        // under g_proc_table_lock: one more pass through that lock is what makes
        // everything the transition wrote, the record included, visible here.
        if (zombie && g_departure.as) {
            (void)proc_find_by_pid(pid);
            recorded = __atomic_load_n(&g_departure.as->caps_ever, __ATOMIC_ACQUIRE);
            sealed   = __atomic_load_n(&g_departure.as->guards_ever, __ATOMIC_ACQUIRE);
        }
    }
    int st = -1;
    int reaped = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    struct Proc *h = g_departure.holder;
    if (h) {
        struct Thread *th = current_thread();
        h->principal_id = th && th->proc ? th->proc->principal_id : 0xA11CEu;
        h->state = PROC_STATE_ALIVE;
        proc_test_link(h);
        struct Spoor *m = open_pidfile_for(h->pid, "maps", 0);
        holder_maps = m ? devproc.read(m, buf, (long)sizeof(buf), 0) : -2;
        if (m) spoor_clunk(m);
        proc_test_unlink(h);
        h->state = PROC_STATE_ZOMBIE;
        proc_free(h);
    }

    TEST_ASSERT(pid > 0 && reaped == pid, "the child spawned and was reaped");
    TEST_ASSERT(g_departure.done == 1u && g_departure.holder != NULL,
                "the child took a second holder on its space");
    TEST_ASSERT(g_departure.caps != 0, "premise: the child holds caps to record");
    TEST_EXPECT_EQ(g_departure.before, 0ull, "(control) nothing had left the space before the child");
    TEST_EXPECT_EQ(g_departure.guards_before, 0u, "(control) nor any seal");
    TEST_ASSERT(zombie, "the child became a zombie within the budget");
    TEST_ASSERT(recorded != 0, "the record is not empty");
    TEST_EXPECT_EQ(recorded, g_departure.caps,
                   "a zombie nobody has reaped is already in its space's record");
    TEST_ASSERT(sealed & PROC_FLAG_NODUMP, "and so is the seal it took");
    TEST_EXPECT_EQ(holder_maps, (long)-T_E_ACCES,
                   "after the reap, the sharer's maps still read sealed");
}

// exec is a departure too: the old space keeps what the exec'ing Proc held. Driven
// by the child running proc_exec_replace on itself (the swap needs the exec'ing
// thread), spawned with CAP_ALL for the zombie test's reason. Nothing else writes the OLD space's record here: the child's death
// records into the space it exec'd onto, so this is the swap's witness alone.
static void exec_departure_thunk(void *arg) {
    (void)arg;
    struct Proc *me = current_thread()->proc;
    struct AddrSpace *old = me->as;
    g_departure.as     = old;
    g_departure.holder = proc_alloc_in(old, me->page_budget);
    g_departure.caps   = __atomic_load_n(&me->caps, __ATOMIC_ACQUIRE);
    g_departure.before = __atomic_load_n(&old->caps_ever, __ATOMIC_ACQUIRE);
    g_departure.guards_before = __atomic_load_n(&old->guards_ever, __ATOMIC_ACQUIRE);
    proc_seal(me, PROC_FLAG_NOTRACE);
    struct AddrSpace *nas = g_departure.holder ? addrspace_alloc(me->page_budget) : NULL;
    if (nas) {
        proc_exec_replace(me, nas, me->phenotype);
        g_departure.after_exec   = __atomic_load_n(&old->caps_ever, __ATOMIC_ACQUIRE);
        g_departure.guards_after = __atomic_load_n(&old->guards_ever, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_departure.done, 1u, __ATOMIC_RELEASE);
    }
    exits("ok");
}

void test_devproc_exec_records_departure(void) {
    g_departure.as = NULL; g_departure.holder = NULL; g_departure.caps = 0;
    g_departure.before = ~0ull; g_departure.after_exec = 0; g_departure.done = 0;
    g_departure.guards_before = ~0u; g_departure.guards_after = 0;
    int pid = rfork_with_caps(RFPROC, exec_departure_thunk, NULL, CAP_ALL);
    int st = -1;
    int reaped = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    caps_t kept = (g_departure.holder && g_departure.as)
                ? __atomic_load_n(&g_departure.as->caps_ever, __ATOMIC_ACQUIRE) : 0;
    if (g_departure.holder) {
        g_departure.holder->state = PROC_STATE_ZOMBIE;
        proc_free(g_departure.holder);
    }

    TEST_ASSERT(pid > 0 && reaped == pid, "the child spawned and was reaped");
    TEST_ASSERT(g_departure.done == 1u, "the child exec'd onto a fresh space");
    TEST_ASSERT(g_departure.caps != 0, "premise: the child holds caps to record");
    TEST_EXPECT_EQ(g_departure.before, 0ull, "(control) nothing had left the old space before the exec");
    TEST_EXPECT_EQ(g_departure.guards_before, 0u, "(control) nor any seal");
    TEST_ASSERT(g_departure.after_exec != 0, "the old space's record is not empty");
    TEST_EXPECT_EQ(g_departure.after_exec, g_departure.caps,
                   "the exec swap recorded the child in the space it left");
    TEST_ASSERT(g_departure.guards_after & PROC_FLAG_NOTRACE, "and the seal it carried");
    TEST_EXPECT_EQ(kept, g_departure.caps,
                   "and the old space kept it after the child died elsewhere");
}

// VIVARIUM V-4b-6: /proc/<pid>/environ -- the gate, the wiring, the 0400 mode,
// and the short-read-not-truncation property of the per-call clamp.
//
// The gate's axes, driven through environ's own predicate with synthetic (caller,
// target) pairs -- the prowl-5-F4 precedent. The call site is pinned separately, end
// to end, by test_devproc_dump_seal_disclosure: the in-kernel runner holds NO
// CAP_HOSTOWNER (CAP_ALL excludes every elevation-only cap), so a cross-principal
// environ read is reachable there and must read -1.
void test_devproc_environ(void) {
    // --- the gate ----------------------------------------------------------
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");
    target->principal_id = 0xA11CEu;

    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    TEST_ASSERT(!devproc_extract_authorized(caller, target),
                "V-4b-6: a non-owner without caps cannot read a peer's environ");
    caller->principal_id = 0xA11CEu;
    TEST_ASSERT(devproc_extract_authorized(caller, target),
                "V-4b-6: the owner can");
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_HOSTOWNER;
    TEST_ASSERT(devproc_extract_authorized(caller, target),
                "V-4b-6: CAP_HOSTOWNER can");
    // CAP_DEBUG is deliberately NOT an axis: environ is an info file, and a
    // debugger's authority to stop a Proc is a different grant from a reader's.
    caller->caps = CAP_DEBUG;
    TEST_ASSERT(!devproc_extract_authorized(caller, target),
                "V-4b-6: CAP_DEBUG alone is not an environ axis");
    caller->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    target->state = PROC_STATE_ZOMBIE;
    proc_free(target);

    // --- the live read -----------------------------------------------------
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "proc_alloc environ target");
    tgt->principal_id = current_thread()->proc->principal_id;   // owner -> allowed
    tgt->state        = PROC_STATE_ALIVE;
    proc_test_link(tgt);

    u64 a = env_create(tgt, "A", 1);
    u64 b = env_create(tgt, "BB", 2);
    TEST_ASSERT(a != 0 && b != 0, "populate the target's env");
    TEST_EXPECT_EQ(env_write(tgt, a, 0, "1", 1),  1L, "A=1");
    TEST_EXPECT_EQ(env_write(tgt, b, 0, "22", 2), 2L, "BB=22");

    struct Spoor *c = open_pidfile_for(tgt->pid, "environ", 0);
    TEST_ASSERT(c != NULL, "walk + open /proc/<pid>/environ");

    struct t_stat st;
    TEST_EXPECT_EQ(devproc.stat_native(c, &st), 0, "stat_native(environ) ok");
    TEST_EXPECT_EQ(st.mode, (u32)(T_S_IFREG | 0400u),
                   "V-4b-6: environ is 0400 -- gated, unlike its 0444 siblings");

    char buf[64];
    long n = devproc.read(c, buf, (long)sizeof(buf), 0);
    const char want[] = "A=1\0BB=22\0";
    const long wlen = (long)sizeof(want) - 1;
    TEST_EXPECT_EQ(n, wlen, "V-4b-6: the read is wired to the env render");
    bool same = (n == wlen);
    for (long i = 0; same && i < wlen; i++) same = (buf[i] == want[i]);
    TEST_ASSERT(same, "V-4b-6: /proc/<pid>/environ serves the NUL-separated block");
    spoor_clunk(c);

    // --- the per-call clamp is a SHORT READ, not a truncation ---------------
    //
    // One call copies at most DEVPROC_ENVIRON_READ_MAX (8 KiB) because it runs
    // with IRQs off; the FILE is unbounded. The property that makes that safe is
    // that a consumer looping from the returned offset still gets everything --
    // so build a block past the clamp and prove the loop completes. (Off the
    // stack: 12 KiB of environment needs a real buffer.)
    for (int i = 0; i < 3; i++) {
        char nm[4] = { 'V', (char)('0' + i), '\0', '\0' };
        u64 id = env_create(tgt, nm, 2);
        TEST_ASSERT(id != 0, "create a big var");
        char chunk[512];
        for (size_t k = 0; k < sizeof(chunk); k++) chunk[k] = (char)('a' + i);
        for (int off = 0; off < 4096; off += (int)sizeof(chunk)) {
            TEST_EXPECT_EQ(env_write(tgt, id, off, chunk, (long)sizeof(chunk)),
                           (long)sizeof(chunk), "fill 4 KiB");
        }
    }
    // 2 small records + 3 * (2 name + 1 '=' + 4096 value + 1 NUL) = 12307 bytes.
    const long big_total = wlen + 3 * (2 + 1 + 4096 + 1);
    TEST_ASSERT(big_total > 8192L, "the block really does exceed the clamp");

    struct page *pg = alloc_pages(2, KP_ZERO);          // 16 KiB
    TEST_ASSERT(pg != NULL, "alloc a 16 KiB read buffer");
    char *big = (char *)pa_to_kva(page_to_pa(pg));

    struct Spoor *c2 = open_pidfile_for(tgt->pid, "environ", 0);
    TEST_ASSERT(c2 != NULL, "re-open environ");
    long first = devproc.read(c2, big, 16384L, 0);
    TEST_EXPECT_EQ(first, 8192L,
                   "V-4b-6: one call clamps at DEVPROC_ENVIRON_READ_MAX");

    long total = first;
    for (int guard = 0; guard < 8; guard++) {
        long k = devproc.read(c2, big + total, 16384L - total, total);
        if (k <= 0) break;
        total += k;
    }
    TEST_EXPECT_EQ(total, big_total,
                   "V-4b-6: looping past the clamp reads the WHOLE environment");
    // The first two records survived the big ones -- so the clamp shortened the
    // call, it did not drop content (the failure mode a format-and-slice render
    // would have had).
    same = true;
    for (long i = 0; same && i < wlen; i++) same = (big[i] == want[i]);
    TEST_ASSERT(same, "V-4b-6: the head of the block is unchanged by the clamp");
    spoor_clunk(c2);
    free_pages(pg, 2);

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);
}

void test_devproc_read_cwd(void) {
    // (1) A Proc that never chdir'd holds the NULL dot sentinel, which renders
    //     "/": the never-empty property. It needs its own fresh Territory --
    //     kproc's dot is stamped by the boot, below.
    struct Proc *tgt = proc_alloc();
    TEST_ASSERT(tgt != NULL, "alloc cwd target");
    tgt->territory = territory_alloc();
    tgt->state = PROC_STATE_ALIVE;
    proc_test_link(tgt);

    char fresh[64];
    for (size_t i = 0; i < sizeof(fresh); i++) fresh[i] = (char)0xAA;
    long nf = -999;
    struct Spoor *cf = tgt->territory ? open_pidfile_for(tgt->pid, "cwd", 0) : NULL;
    if (cf) { nf = devproc.read(cf, fresh, (long)sizeof(fresh), 0); spoor_clunk(cf); }

    proc_test_unlink(tgt);
    tgt->state = PROC_STATE_ZOMBIE;
    proc_free(tgt);                      // drops the Territory with the Proc

    // (2) kproc: joey_root_kproc_at_devramfs ran before the suite and put its
    //     dot where the initrd keeps its programs, so every boot child inherits
    //     /bin. Also pins the render of a non-sentinel dot.
    char kbuf[64];
    for (size_t i = 0; i < sizeof(kbuf); i++) kbuf[i] = (char)0xAA;
    long nk = -999;
    struct Spoor *ck = open_pidfile_for(0, "cwd", 0);
    if (ck) { nk = devproc.read(ck, kbuf, (long)sizeof(kbuf), 0); spoor_clunk(ck); }

    TEST_EXPECT_EQ(nf, 1L, "V-4b-1: an un-chdir'd Proc's cwd is \"/\" (1 byte)");
    TEST_ASSERT(nf == 1 && fresh[0] == '/',
                "V-4b-1: cwd renders \"/\" -- bare, no NUL, no newline");
    // Revert-probe anchor: appending a terminator makes n == 2 and fails above.
    TEST_ASSERT(fresh[1] == (char)0xAA, "V-4b-1: nothing written past the path");

    TEST_EXPECT_EQ(nk, 4L, "V-4b-1: kproc's cwd is the boot stamp \"/bin\" (4 bytes)");
    TEST_ASSERT(nk == 4 && kbuf[0] == '/' && kbuf[1] == 'b' && kbuf[2] == 'i' &&
                kbuf[3] == 'n', "V-4b-1: kproc's cwd renders \"/bin\"");
    TEST_ASSERT(kbuf[4] == (char)0xAA, "V-4b-1: nothing written past kproc's path");
}


// =============================================================================
// #133 -- the settled-park decision.
// =============================================================================
//
// A stale park must not read as stopped. wake_rendez_waiter sets
// state = THREAD_RUNNABLE and ready()s the thread but deliberately leaves
// rendez_blocked_on set, so between a resume's wakeup and the thread actually
// running, "registered" and "!on_cpu" BOTH hold on a thread that is leaving the
// park. Reading that as stopped is what made a `stop` following a `start` return
// early; the read that followed then landed after the thread had cleared
// rendez_blocked_on and before it re-parked, and answered EPERM.
//
// The RUNNABLE row is the regression. The rest of the table is here so a future
// edit cannot quietly drop one of the other two terms either.
void test_devproc_park_state_settled(void) {
    // Settled: in the park, not running, not woken.
    TEST_ASSERT(devproc_park_state_is_settled(true, false, THREAD_SLEEPING),
                "registered + off-cpu + SLEEPING is the settled park");

    // THE #133 ROW. Registered and off-cpu, but WOKEN -- a resume has already
    // readied it and it simply has not been dispatched yet. Reporting this as
    // stopped is the bug.
    TEST_ASSERT(!devproc_park_state_is_settled(true, false, THREAD_RUNNABLE),
                "a WOKEN-but-undispatched thread is NOT settled -- rendez_blocked_on "
                "outlives the wake, so the first two terms lie on their own");

    // The other two terms, unchanged by #133.
    TEST_ASSERT(!devproc_park_state_is_settled(false, false, THREAD_SLEEPING),
                "not registered on the debug rendez -> not parked at all");
    TEST_ASSERT(!devproc_park_state_is_settled(true, true, THREAD_SLEEPING),
                "on-cpu -> mid-switch; its ctx may be being written");

    // And a running thread is not settled however the other bits fall.
    TEST_ASSERT(!devproc_park_state_is_settled(true, false, THREAD_RUNNING),
                "RUNNING is not settled");
    TEST_ASSERT(!devproc_park_state_is_settled(false, true, THREAD_RUNNING),
                "nothing about a plainly-running thread is settled");

    // THE WIRING. The pure test above proves the DECISION; it is completely
    // blind to devproc_all_threads_parked passing the wrong arguments -- a call
    // site that hardcoded THREAD_SLEEPING would leave every row above green.
    // So drive the walk itself, over a stack Thread whose state is the only
    // thing that changes between the two assertions.
    //
    // Two zero-init stack Threads are not used here (a struct Thread `= {0}`
    // would emit a memset the freestanding kernel does not link, per the
    // focus-select test above); only the fields the predicate reads are set.
    struct Proc *pt = proc_alloc();
    TEST_ASSERT(pt != NULL, "alloc park-walk target");
    pt->state = PROC_STATE_ALIVE;
    struct Thread pth;
    pth.proc = pt;
    pth.note_direct = 0;
    pth.next_in_proc = NULL;
    spin_lock_init(&pth.wait_lock);
    pth.rendez_blocked_on = &pth.debug_rendez;    // registered in the debug park
    pth.on_cpu = false;
    struct Thread *pt_saved = pt->threads;        // NULL for a fresh proc_alloc
    pt->threads = &pth;

    pth.state = THREAD_SLEEPING;
    irq_state_t pts = proc_threads_lock(pt);
    bool parked_sleeping = devproc_all_threads_parked(pt);
    pth.state = THREAD_RUNNABLE;
    bool parked_woken = devproc_all_threads_parked(pt);
    proc_threads_unlock(pt, pts);
    TEST_ASSERT(parked_sleeping,
                "the walk reports a SLEEPING registered peer as parked");
    TEST_ASSERT(!parked_woken,
                "the walk reports a WOKEN registered peer as NOT parked -- this is "
                "the wiring, and the pure assertions above cannot see it");

    pt->threads = pt_saved;                       // unlink before free
    pt->state = PROC_STATE_ZOMBIE;
    proc_free(pt);
}

// =============================================================================
// IM-2: /proc/<pid>/imperium -- the legate scope as the kernel holds it, behind
// the owner-or-CAP_HOSTOWNER gate (the sched/environ posture).
// =============================================================================

void test_devproc_imperium_read_gated(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");
    target->principal_id = 0xA11CEu;
    // A propagating scope worth reading: DAC|CHOWN flow, KILL held as a further
    // extra (the axe), a deadline. The block, then the scope_id RELEASE store.
    target->legate_session_id  = 77u;
    target->legate_caps        = CAP_DAC_OVERRIDE | CAP_CHOWN;
    target->legate_flags       = LEGATE_FLAG_PROPAGATING;
    target->legate_valid_until = 12345u;
    target->caps               = CAP_DAC_OVERRIDE | CAP_CHOWN | CAP_KILL;
    __atomic_store_n(&target->legate_scope_id, 94u, __ATOMIC_RELEASE);

    char buf[256];
    bool denied;
    size_t n;

    // Non-owner, no caps -> DENIED, zero bytes formatted (no partial leak).
    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    denied = false;
    n = devproc_imperium_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(denied && n == 0, "non-owner imperium read denied, no bytes");

    // CAP_DAC_OVERRIDE is NOT an axis: an info file is owner-or-hostowner.
    caller->caps = CAP_DAC_OVERRIDE;
    denied = false;
    n = devproc_imperium_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(denied && n == 0, "CAP_DAC_OVERRIDE is not a read axis");

    // Owner -> the line, every field as held.
    caller->principal_id = 0xA11CEu;
    caller->caps         = 0;
    denied = true;
    n = devproc_imperium_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(!denied && n > 0, "owner imperium read allowed");
    TEST_ASSERT(contains(buf, n, "scope 94 session 77 propagating 1 rods 2 axe 1 caps 0x380 until 12345\n"),
                "imperium line: scope/session/propagating/rods/axe/caps/until");

    // CAP_HOSTOWNER (non-owner) -> allowed.
    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_HOSTOWNER;
    denied = true;
    n = devproc_imperium_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(!denied && n > 0, "CAP_HOSTOWNER imperium read allowed");

    // A plain (non-propagating) member with nothing flowing: rods 0, axe 0.
    target->legate_flags = 0u;
    target->legate_caps  = 0;
    target->caps         = CAP_JIT;
    n = devproc_imperium_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(!denied && contains(buf, n, "propagating 0 rods 0 axe 0 caps 0x800 until 12345"),
                "plain member line: nothing flows, JIT held shows in caps only");

    // The one fork-grantable right a scope can give shows as well, and no other that is held.
    target->legate_flags = LEGATE_FLAG_PROPAGATING;
    target->legate_caps  = CAP_POWER;
    target->caps         = CAP_POWER | CAP_LOCK_PAGES;
    n = devproc_imperium_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(!denied && contains(buf, n, "propagating 1 rods 1 axe 0 caps 0x8000 until 12345"),
                "a scope with CAP_POWER names it");

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);
}

// MM-1: /proc/<pid>/account, behind the sched posture, and the figures as a fill reads
// them from the account the target really has.
void test_devproc_account_read_gated(void) {
    struct Proc *caller = proc_alloc();
    struct Proc *target = proc_alloc();
    TEST_ASSERT(caller && target, "proc_alloc caller + target");
    target->principal_id = 0xA11CEu;

    char buf[512];
    bool denied;
    size_t n;

    caller->principal_id = 0xB0Bu;
    caller->caps         = 0;
    denied = false;
    n = devproc_account_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(denied && n == 0, "non-owner account read denied, no bytes");

    caller->caps = CAP_DAC_OVERRIDE;
    denied = false;
    n = devproc_account_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(denied && n == 0, "CAP_DAC_OVERRIDE is not a read axis");

    caller->principal_id = 0xA11CEu;
    caller->caps         = 0;
    denied = true;
    n = devproc_account_read_gated(caller, target, buf, sizeof(buf), &denied);
    TEST_ASSERT(!denied && n > 0, "owner account read allowed");
    TEST_ASSERT(contains(buf, n, "incarnation: 1\n"), "a fresh Proc reads the boot account");

    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account of the target's own");
    account_unref(target->account);
    target->account = a;
    account_charge(a, CLASS_META, 2);

    caller->principal_id = 0xB0Bu;
    caller->caps         = CAP_HOSTOWNER;
    denied = true;
    n = devproc_account_read_gated(caller, target, buf, sizeof(buf), &denied);
    account_refund(a, CLASS_META, 2);       // two pages that nobody has: the ledger's own tests count them
    TEST_ASSERT(!denied && n > 0, "CAP_HOSTOWNER account read allowed");
    TEST_ASSERT(!contains(buf, n, "incarnation: 1\n"), "the target's account, not the boot one");
    TEST_ASSERT(contains(buf, n, "alloc: used 0 reserved 0 limit "), "alloc line");
    TEST_ASSERT(contains(buf, n, "meta: used 8192 reserved 0 limit "), "meta line, in bytes");
    TEST_ASSERT(contains(buf, n, "device: used 0 reserved 0 limit none\n"), "device has no ceiling");

    caller->state = PROC_STATE_ZOMBIE;
    target->state = PROC_STATE_ZOMBIE;
    proc_free(caller);
    proc_free(target);
}

void test_devproc_read_imperium_format(void) {
    struct Spoor *root   = devproc.attach("");
    struct Spoor *piddir = walk_one(root, "0");
    struct Spoor *imp    = walk_one(piddir, "imperium");
    spoor_unref(piddir);
    spoor_unref(root);
    TEST_ASSERT(imp != NULL, "walk to /proc/0/imperium OK");
    TEST_ASSERT(devproc.open(imp, 0) != NULL, "open imperium");

    char buf[256];
    long got = devproc.read(imp, buf, (long)sizeof(buf), 0);
    TEST_ASSERT(got > 0, "imperium read positive (owner-gated allow for kproc-self)");
    // kproc: no scope, CAP_ALL holds no elevation-only bit.
    TEST_ASSERT(contains(buf, (size_t)got,
                         "scope 0 session 0 propagating 0 rods 0 axe 0 caps 0x0 until 0\n"),
                "kproc imperium line is the not-a-legate line");

    spoor_clunk(imp);
}

// =============================================================================
// The image join (H3): a guard on a Proc's IMAGE is evaluated over every Proc
// that MAPS that image, not over the named Proc alone.
// =============================================================================
//
// THE DEFECT, and why the ordinary cover test above could not see it: the
// capability-cover rule, both seal bits and the debug taint are per-PROC facts,
// while the image they guard lives in the AddrSpace, which rfork(RFPROC|RFMEM)
// SHARES. An elevated parent's vfork child is born with the elevation-only caps
// carved off (I-2), so it is a LOWER-authority Proc holding the SAME bytes --
// and a peer that merely matches the child covers it, attaches, and writes the
// parent's live image. musl's posix_spawn is exactly this shape, on every call.
//
// The fixture is that shape: E holds CAP_KILL, C shares E's address space with
// no caps at all, and B is C's equal. RED before the fix -- B was admitted to C,
// because C's own caps word is empty.
void test_devproc_image_cover_join(void) {
    struct Proc *e    = proc_alloc();
    struct Proc *c    = e ? proc_alloc_in(e->as, e->page_budget) : NULL;
    struct Proc *solo = proc_alloc();
    struct Proc *b    = proc_alloc();
    bool allocated = e && c && solo && b;
    bool shared_premise = false, solo_premise = false;
    bool peer_into_shared = true, covering_peer = false, peer_into_solo = false;
    bool peer_into_e = true;

    if (allocated) {
        e->principal_id = c->principal_id = solo->principal_id = 0xA11CEu;
        b->principal_id = 0xA11CEu;                       // the OWNER axis throughout
        e->state = c->state = solo->state = PROC_STATE_ALIVE;
        e->caps    = CAP_KILL;                            // the elevated parent
        c->caps    = 0;                                   // the carve stripped the child
        solo->caps = 0;                                   // same caps, no sharing
        proc_test_link(e);
        proc_test_link(c);
        proc_test_link(solo);

        // The premise, asserted rather than assumed: a fixture that failed to
        // share would satisfy every refusal below for the wrong reason.
        shared_premise = (e->as != NULL && c->as == e->as &&
                          addrspace_ref_count(e->as) == 2);
        solo_premise   = (solo->as != NULL && solo->as != e->as &&
                          addrspace_ref_count(solo->as) == 1);

        b->caps = 0;
        peer_into_shared = devproc_debug_authorized(b, c);   // THE REGRESSION
        peer_into_e      = devproc_debug_authorized(b, e);   // already refused pre-fix
        peer_into_solo   = devproc_debug_authorized(b, solo);
        b->caps = CAP_KILL;
        covering_peer    = devproc_debug_authorized(b, c);

        proc_test_unlink(solo);
        proc_test_unlink(c);
        proc_test_unlink(e);
    }
    if (c)    { c->state    = PROC_STATE_ZOMBIE; proc_free(c); }
    if (e)    { e->state    = PROC_STATE_ZOMBIE; proc_free(e); }
    if (solo) { solo->state = PROC_STATE_ZOMBIE; proc_free(solo); }
    if (b)    { b->state    = PROC_STATE_ZOMBIE; proc_free(b); }

    TEST_ASSERT(allocated, "alloc the sharing pair, the solo control and the peer");
    TEST_ASSERT(shared_premise, "premise: E and C really share one address space (ref 2)");
    TEST_ASSERT(solo_premise, "premise: the solo control shares with nobody (ref 1)");
    TEST_ASSERT(!peer_into_shared,
                "the join: a peer that does not cover the SHARER is refused the shared image");
    TEST_ASSERT(!peer_into_e,
                "control: the same peer was already refused E itself, on E's own caps");
    // The two controls that make the refusal mean something: the instrument
    // admits when the caller DOES cover the join, and an identical Proc that
    // merely shares with nobody is still debuggable. Without the second, a
    // blanket "refuse everything" would pass this test.
    TEST_ASSERT(covering_peer,
                "control: a peer that covers the whole image IS admitted");
    TEST_ASSERT(peer_into_solo,
                "control: an unshared Proc with the same empty caps is still debuggable");
}

// The seals over the image. Two mechanisms, tested apart because each must be
// able to fail alone:
//   - the JOIN reads another mapper's bit at the gate (this test);
//   - the STAMP puts the bit on every mapper when a Proc seals (the next).
// Here the sharer's bit is written DIRECTLY rather than through proc_seal,
// precisely so the stamp cannot supply the answer: with the stamp doing the work
// the target would carry its own bit and the old per-Proc read would pass too.
void test_devproc_image_seal_join(void) {
    struct Proc *e = proc_alloc();
    struct Proc *c = e ? proc_alloc_in(e->as, e->page_budget) : NULL;
    struct Proc *b = proc_alloc();
    bool allocated = e && c && b;
    bool premise = false, before_seal = false, after_notrace = true;
    long maps_before = -2, maps_after = -2, environ_after = -2;
    char buf[512];

    if (allocated) {
        struct Thread *th = current_thread();
        e->principal_id = c->principal_id = th && th->proc ? th->proc->principal_id
                                                           : 0xA11CEu;
        b->principal_id = e->principal_id;
        e->state = c->state = PROC_STATE_ALIVE;
        e->caps = c->caps = 0;
        b->caps = 0;
        proc_test_link(e);
        proc_test_link(c);
        premise = (e->as != NULL && c->as == e->as &&
                   addrspace_ref_count(e->as) == 2 &&
                   (c->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0);

        before_seal = devproc_debug_authorized(b, c);

        // NODUMP on the OTHER mapper: reading C's maps hands out E's sealed
        // layout, so the read must refuse. environ is the one-variable control --
        // per-Proc state that no sharer holds a copy of, so it must NOT be
        // sealed by a sibling's bit.
        struct Spoor *m1 = open_pidfile_for(c->pid, "maps", 0);
        maps_before = m1 ? devproc.read(m1, buf, (long)sizeof(buf), 0) : -2;
        __atomic_fetch_or(&e->proc_flags, PROC_FLAG_NODUMP, __ATOMIC_RELAXED);
        maps_after = m1 ? devproc.read(m1, buf, (long)sizeof(buf), 0) : -2;
        if (m1) spoor_clunk(m1);
        struct Spoor *en = open_pidfile_for(c->pid, "environ", 0);
        environ_after = en ? devproc.read(en, buf, (long)sizeof(buf), 0) : -2;
        if (en) spoor_clunk(en);

        // NOTRACE on the other mapper refuses CONTROL of this one.
        __atomic_fetch_or(&e->proc_flags, PROC_FLAG_NOTRACE, __ATOMIC_RELAXED);
        after_notrace = devproc_debug_authorized(b, c);

        proc_test_unlink(c);
        proc_test_unlink(e);
    }
    if (c) { c->state = PROC_STATE_ZOMBIE; proc_free(c); }
    if (e) { e->state = PROC_STATE_ZOMBIE; proc_free(e); }
    if (b) { b->state = PROC_STATE_ZOMBIE; proc_free(b); }

    TEST_ASSERT(allocated, "alloc the sharing pair + the peer");
    TEST_ASSERT(premise, "premise: the pair shares one space and C carries neither seal bit");
    TEST_ASSERT(before_seal, "control: unsealed, the peer is admitted to C");
    TEST_ASSERT(maps_before >= 0, "control: C's maps reads while the image is unsealed");
    TEST_EXPECT_EQ(maps_after, (long)-T_E_ACCES,
                   "the join: NODUMP on a SHARER refuses C's maps (it is E's layout; EACCES)");
    TEST_ASSERT(environ_after >= 0,
                "control: environ is per-Proc, so a sharer's NODUMP does not seal it");
    TEST_ASSERT(!after_notrace,
                "the join: NOTRACE on a SHARER refuses control of C");
}

// The stamp: sealing a Proc seals every Proc that maps its image. Through
// proc_seal, the production writer, so a regression in the real path is what
// this catches. RED before the fix -- the bit landed on the sealer alone, and
// its own vfork child stayed an unsealed door to the same bytes.
void test_proc_seal_stamps_the_image(void) {
    struct Proc *e    = proc_alloc();
    struct Proc *c    = e ? proc_alloc_in(e->as, e->page_budget) : NULL;
    struct Proc *solo = proc_alloc();
    bool allocated = e && c && solo;
    bool premise = false;
    u32 c_flags = 0, e_flags = 0, solo_flags = 0;

    if (allocated) {
        e->state = c->state = solo->state = PROC_STATE_ALIVE;
        proc_test_link(e);
        proc_test_link(c);
        proc_test_link(solo);
        premise = (e->as != NULL && c->as == e->as &&
                   addrspace_ref_count(e->as) == 2 &&
                   (c->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0);

        proc_seal(e, PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE);

        e_flags    = __atomic_load_n(&e->proc_flags, __ATOMIC_ACQUIRE);
        c_flags    = __atomic_load_n(&c->proc_flags, __ATOMIC_ACQUIRE);
        solo_flags = __atomic_load_n(&solo->proc_flags, __ATOMIC_ACQUIRE);

        proc_test_unlink(solo);
        proc_test_unlink(c);
        proc_test_unlink(e);
    }
    if (c)    { c->state    = PROC_STATE_ZOMBIE; proc_free(c); }
    if (e)    { e->state    = PROC_STATE_ZOMBIE; proc_free(e); }
    if (solo) { solo->state = PROC_STATE_ZOMBIE; proc_free(solo); }

    TEST_ASSERT(allocated, "alloc the sharing pair + the unrelated control");
    TEST_ASSERT(premise, "premise: the pair shares one space and C starts unsealed");
    TEST_ASSERT((e_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE))
                        == (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE),
                "control: the sealer itself carries both bits");
    TEST_ASSERT((c_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE))
                        == (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE),
                "the stamp: sealing E seals C, which maps the same image");
    TEST_ASSERT((solo_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0,
                "control: an unrelated Proc is NOT swept up by the stamp");
}

// The debug taint (C): a Proc whose image has been under debug CONTROL never
// gains authority again -- Linux's LSM_UNSAFE_PTRACE half, which the cover rule
// alone does not supply. Driven through the REAL attach write, so the production
// stamp site is what is under test, and refused at the REAL legate stamp.
//
// The attack it closes: a same-principal peer of EQUAL authority is admitted by
// cover, attaches to a Proc before that Proc redeems a clearance, writes its
// stack, detaches -- and the redeem then returns through the peer's address
// holding the elevation. The cover rule is point-in-time and sees none of it.
void test_proc_debug_taint_refuses_elevation(void) {
    struct Proc *clean   = proc_alloc();
    struct Proc *debugged = proc_alloc();
    struct Proc *e       = proc_alloc();
    struct Proc *shared  = e ? proc_alloc_in(e->as, e->page_budget) : NULL;
    bool allocated = clean && debugged && e && shared;
    bool premise = false;
    long attached = -1, detached = -1;
    int  clean_rc = 1, debugged_rc = 0, shared_rc = 0;
    u32  tainted_flags = 0;
    caps_t debugged_caps = CAP_ALL;

    if (allocated) {
        struct Thread *th = current_thread();
        u32 me = th && th->proc ? th->proc->principal_id : 0xA11CEu;
        clean->principal_id = debugged->principal_id = me;
        e->principal_id = shared->principal_id = me;
        clean->state = debugged->state = PROC_STATE_ALIVE;
        e->state = shared->state = PROC_STATE_ALIVE;
        clean->caps = debugged->caps = e->caps = shared->caps = 0;
        proc_test_link(clean);
        proc_test_link(debugged);
        proc_test_link(e);
        proc_test_link(shared);
        // BOTH fixtures' premises, not just the first: without the second, the
        // sharing assertion below is equally satisfied by a spuriously-tainted
        // `shared` -- two causes, one reading.
        premise = ((debugged->proc_flags & PROC_FLAG_DEBUG_TAINTED) == 0 &&
                   (shared->proc_flags & PROC_FLAG_DEBUG_TAINTED) == 0 &&
                   (e->proc_flags & PROC_FLAG_DEBUG_TAINTED) == 0 &&
                   e->as != NULL && shared->as == e->as &&
                   addrspace_ref_count(e->as) == 2);

        // The control FIRST: an untouched Proc elevates normally, so the
        // refusals below are the taint and the sharing rather than a legate
        // stamp that simply stopped working.
        clean_rc = proc_become_legate(clean, CAP_KILL, 1u, 0u, 0u);

        struct Spoor *ctl = open_ctl_for_pid(debugged->pid);
        if (ctl) {
            attached = devproc.write(ctl, "attach", 6, 0);
            detached = devproc.write(ctl, "detach", 6, 0);
            spoor_clunk(ctl);
        }
        tainted_flags = __atomic_load_n(&debugged->proc_flags, __ATOMIC_ACQUIRE);
        debugged_rc   = proc_become_legate(debugged, CAP_KILL, 1u, 0u, 0u);
        debugged_caps = __atomic_load_n(&debugged->caps, __ATOMIC_ACQUIRE);

        // Never debugged, but its image is still shared: a peer holding the
        // other door must not be handed this Proc's new authority.
        shared_rc = proc_become_legate(shared, CAP_KILL, 1u, 0u, 0u);

        proc_test_unlink(shared);
        proc_test_unlink(e);
        proc_test_unlink(debugged);
        proc_test_unlink(clean);
    }
    if (shared)   { shared->state   = PROC_STATE_ZOMBIE; proc_free(shared); }
    if (e)        { e->state        = PROC_STATE_ZOMBIE; proc_free(e); }
    if (debugged) { debugged->state = PROC_STATE_ZOMBIE; proc_free(debugged); }
    if (clean)    { clean->state    = PROC_STATE_ZOMBIE; proc_free(clean); }

    TEST_ASSERT(allocated, "alloc the clean, debugged and sharing fixtures");
    TEST_ASSERT(premise, "premise: the target starts untainted and the pair really shares");
    TEST_EXPECT_EQ(clean_rc, 0, "control: an untouched Proc still becomes a legate");
    TEST_EXPECT_EQ(attached, (long)6, "premise: the real attach write succeeded");
    TEST_EXPECT_EQ(detached, (long)6, "premise: the real detach write succeeded");
    TEST_ASSERT(tainted_flags & PROC_FLAG_DEBUG_TAINTED,
                "the attach stamped the taint on the target");
    TEST_ASSERT(debugged_rc != 0,
                "the taint: a Proc that has been attached does not become a legate");
    TEST_EXPECT_EQ((long)debugged_caps, (long)0,
                   "the refused redeem conferred no caps at all");
    TEST_ASSERT(shared_rc != 0,
                "sharing: a Proc whose image another Proc maps does not become a legate");
}

// The taint crosses FORK -- the one arm of the taint the image join can never
// cover, and therefore the one that has to be inherited rather than derived.
//
// Once a child execs it has a fresh address space and shares nothing, so the
// join has no mapper left to read and only a copied bit still carries the
// history. Without it the attack is trivial: a peer drives the shell it has
// tainted into forking a CLEAN child, and that child elevates instead.
//
// Driven through the REAL rfork, on the real publication path, because the
// inherit lives inside `rfork_internal`'s publication lock hold and a helper
// would pin nothing. The fixture is kproc -- the Proc a kernel test runs on --
// so the bit is RESTORED before any assertion runs: TEST_ASSERT returns on
// failure, and a taint left on kproc would be inherited by every later test's
// children and surface as an unrelated failure somewhere else (the reap-before-
// asserting lesson from test_addrspace's rfork leg, applied to a fixture that
// is shared rather than private).
static volatile u32 g_fork_inherit_child_flags;
static void fork_inherit_thunk(void *arg) {
    (void)arg;
    struct Thread *t = current_thread();
    g_fork_inherit_child_flags =
        (t && t->proc) ? __atomic_load_n(&t->proc->proc_flags, __ATOMIC_ACQUIRE) : 0u;
    exits("ok");
}

void test_proc_debug_taint_crosses_fork(void) {
    struct Proc *me = kproc();
    TEST_ASSERT(me != NULL, "kproc()");
    bool premise = (__atomic_load_n(&me->proc_flags, __ATOMIC_ACQUIRE)
                    & PROC_FLAG_DEBUG_TAINTED) == 0;

    // Leg 1: a tainted parent's child carries the bit.
    __atomic_fetch_or(&me->proc_flags, PROC_FLAG_DEBUG_TAINTED, __ATOMIC_RELAXED);
    g_fork_inherit_child_flags = 0xFFFFFFFFu;            // a value neither arm produces
    int pid = rfork(RFPROC, fork_inherit_thunk, NULL);
    int st = -1;
    int reaped = (pid > 0) ? wait_pid_for(pid, 0, &st) : -1;
    u32 tainted_child = g_fork_inherit_child_flags;

    // RESTORE before the control leg, and before every assertion.
    __atomic_and_fetch(&me->proc_flags, ~PROC_FLAG_DEBUG_TAINTED, __ATOMIC_RELAXED);

    // Leg 2, the control one variable away: with the parent clean again, the
    // child must come out clean. Without it, a child born tainted for any other
    // reason would satisfy leg 1.
    g_fork_inherit_child_flags = 0xFFFFFFFFu;
    int cpid = rfork(RFPROC, fork_inherit_thunk, NULL);
    int cst = -1;
    int creaped = (cpid > 0) ? wait_pid_for(cpid, 0, &cst) : -1;
    u32 clean_child = g_fork_inherit_child_flags;

    bool restored = (__atomic_load_n(&me->proc_flags, __ATOMIC_ACQUIRE)
                     & PROC_FLAG_DEBUG_TAINTED) == 0;

    TEST_ASSERT(premise, "premise: kproc starts untainted");
    TEST_ASSERT(pid > 0 && reaped == pid, "the tainted-parent fork spawned and reaped");
    TEST_ASSERT(cpid > 0 && creaped == cpid, "the clean-parent fork spawned and reaped");
    TEST_ASSERT(tainted_child != 0xFFFFFFFFu, "the child recorded its own flags");
    TEST_ASSERT(tainted_child & PROC_FLAG_DEBUG_TAINTED,
                "the taint crosses fork: a tainted parent's child is born tainted");
    TEST_ASSERT(clean_child != 0xFFFFFFFFu, "the control child recorded its own flags");
    TEST_ASSERT((clean_child & PROC_FLAG_DEBUG_TAINTED) == 0,
                "control: a clean parent's child is born clean");
    TEST_ASSERT(restored, "the fixture was restored -- kproc is untainted again");
}

// =============================================================================
// gcpark-b: a zombie's status shows the signal it died of
// =============================================================================

static void zsig_abort_thunk(void *arg) { (void)arg; exits_note(NOTE_NAME_SNARE_ABORT); }
static void zsig_exit_thunk(void *arg)  { (void)arg; exits_code(1, "one"); }

// The status text once the Proc is a zombie (only a zombie has an "exit:"
// line); 0 if it did not become one within the budget.
static long zsig_zombie_status(int pid, char *buf, long cap) {
    for (int tries = 0; tries < 2000; tries++) {
        struct Spoor *f = open_pidfile_for(pid, "status", 0);
        if (!f) return 0;
        long got = devproc.read(f, buf, cap - 1, 0);
        spoor_clunk(f);
        if (got > 0) {
            buf[got] = '\0';
            if (index_of(buf, (size_t)got, "exit:") >= 0) return got;
        }
        sched();
    }
    return 0;
}

// One variable away: both children reap with status 1; only the death by note
// has a signal, and only it shows a signal line.
void test_devproc_zombie_status_signal(void) {
    static char a[512], e[512];
    int pa = rfork(RFPROC, zsig_abort_thunk, NULL);
    int pe = rfork(RFPROC, zsig_exit_thunk, NULL);
    long la = pa > 0 ? zsig_zombie_status(pa, a, (long)sizeof a) : 0;
    long le = pe > 0 ? zsig_zombie_status(pe, e, (long)sizeof e) : 0;
    int sa = -1, se = -1;
    int ra = pa > 0 ? wait_pid_for(pa, 0, &sa) : -1;
    int re = pe > 0 ? wait_pid_for(pe, 0, &se) : -1;
    TEST_ASSERT(ra == pa && re == pe, "both children forked and were reaped");
    TEST_ASSERT(sa == 1 && se == 1, "both reap raw as status 1");
    TEST_ASSERT(la > 0 && le > 0, "both children were read as zombies");
    TEST_ASSERT(index_of(a, (size_t)la, "exit:    1\nsignal:  6\n") >= 0,
                "a death by snare:abort shows signal 6 after its exit status");
    TEST_ASSERT(index_of(e, (size_t)le, "exit:    1\n") >= 0 &&
                index_of(e, (size_t)le, "signal:") < 0,
                "an exit(1) shows no signal line");
}

// =============================================================================
// Vote 120 (DEBUG-FS-DESIGN 3.4): the image join across address spaces.
// =============================================================================
//
// Shared anonymous memory is the first writable memory a fork shares between
// TWO spaces, so a guard on either image must weigh the other side: the share
// family record the fork's publication writes (proc_image_share_fork_locked,
// vote 122), the stamp that reaches it, and the join that reads it. Each witness forks a
// real addrspace_clone of a parent's space and runs the publication's record
// write as rfork_internal does, under the lifecycle lock -- a kernel test cannot
// reach a fork that continues at EL0 (test_fork.c says why). The control for each
// is the same fork over a PRIVATE map, one variable away, and every premise pins
// that the two spaces are separate (owner counts of one), so the single-space
// join of section 3.3 cannot be what answers.
struct sj_pair {
    struct Proc      *p, *c;
    struct AddrSpace *cown;     // the child's own space, parked while it runs the clone
    struct AddrSpace *clone;
    u64               va;
    bool              linked;
};

static u32 sj_me(void) {
    struct Thread *th = current_thread();
    return th && th->proc ? th->proc->principal_id : 0xA11CEu;
}

static void sj_fork_len(struct sj_pair *s, bool shared, caps_t pcaps, u32 pseal, u64 len) {
    s->p = proc_alloc();
    s->c = proc_alloc();
    if (!s->p || !s->c) return;
    const u32 me = sj_me();
    s->p->principal_id = s->c->principal_id = me;
    s->p->state = s->c->state = PROC_STATE_ALIVE;
    s->p->caps = pcaps;
    s->c->caps = 0;                                   // the carve stripped the child
    s64 va = sys_mmap_anon_core(s->p, len, VMA_PROT_RW, VMA_PROT_RW, shared);
    if (va <= 0) return;
    s->va = (u64)va;
    if (pseal) proc_seal(s->p, pseal);                // sealed BEFORE the fork
    s->clone = addrspace_clone(s->p->as, false);
    if (!s->clone) return;
    s->cown  = s->c->as;
    s->c->as = s->clone;
    proc_test_link(s->p);
    proc_test_link(s->c);
    s->linked = true;
    irq_state_t st = proc_table_lock_acquire();
    struct ShareFamily *spare = proc_image_share_fork_locked(s->p, s->c);
    proc_table_lock_release(st);
    share_family_put(spare);
}

static void sj_fork(struct sj_pair *s, bool shared, caps_t pcaps, u32 pseal) {
    sj_fork_len(s, shared, pcaps, pseal, PAGE_SIZE);
}

static void sj_undo(struct sj_pair *s) {
    if (s->linked) { proc_test_unlink(s->c); proc_test_unlink(s->p); }
    if (s->c) {
        if (s->clone) { s->c->as = s->cown; addrspace_unref(s->clone); }
        s->c->state = PROC_STATE_ZOMBIE;
        proc_free(s->c);
    }
    if (s->p) { s->p->state = PROC_STATE_ZOMBIE; proc_free(s->p); }
}

// Two spaces, one owner each, and the page shared (one Burrow behind both) or
// private (the COW clone), as the fixture says.
static bool sj_premise(const struct sj_pair *s, bool shared) {
    if (!s->linked || s->p->as == s->c->as) return false;
    if (addrspace_owner_count(s->p->as) > 1 || addrspace_owner_count(s->c->as) > 1) return false;
    struct Vma *pv = vma_lookup(s->p, s->va), *cv = vma_lookup(s->c, s->va);
    if (!pv || !cv || !pv->burrow || !cv->burrow) return false;
    return shared ? (pv->burrow == cv->burrow &&
                     pv->burrow->type == BURROW_TYPE_ANON_SHARED)
                  : (pv->burrow != cv->burrow);
}

static long sj_read_maps(int pid) {
    char buf[512];
    struct Spoor *m = open_pidfile_for(pid, "maps", 0);
    long r = m ? devproc.read(m, buf, (long)sizeof(buf), 0) : -2;
    if (m) spoor_clunk(m);
    return r;
}

// Chain A: the parent holds a cap the child's carve stripped; a same-owner peer
// that covers only the child must not drive the memory the two share.
void test_devproc_share_join_cover(void) {
    struct sj_pair sh = { 0 }, pv = { 0 };
    sj_fork(&sh, true, CAP_KILL, 0);
    sj_fork(&pv, false, CAP_KILL, 0);
    struct Proc *b = proc_alloc();
    bool premise = false, into_shared = true, into_private = false, covering = false;
    if (sh.linked && pv.linked && b) {
        b->principal_id = sj_me();
        b->state = PROC_STATE_ALIVE;
        b->caps = 0;
        premise = sj_premise(&sh, true) && sj_premise(&pv, false);
        into_shared  = devproc_debug_authorized(b, sh.c);   // THE REGRESSION
        into_private = devproc_debug_authorized(b, pv.c);
        b->caps = CAP_KILL;
        covering     = devproc_debug_authorized(b, sh.c);
    }
    if (b) { b->state = PROC_STATE_ZOMBIE; proc_free(b); }
    sj_undo(&pv);
    sj_undo(&sh);

    TEST_ASSERT(premise, "premise: two spaces, one owner each, the page shared (or private)");
    TEST_ASSERT(!into_shared,
                "the join across spaces: a peer not covering the parent is refused the child sharing its memory");
    TEST_ASSERT(into_private, "control: the same fork over a private map leaves the child debuggable");
    TEST_ASSERT(covering, "control: a peer covering the parent too is admitted");
}

// Chain B: no sharer elevates while it maps the shared Burrow; unmapping it
// lifts the refusal (the record says ever-shared, the walk says while-mapped).
void test_devproc_share_join_elevation(void) {
    struct sj_pair sh = { 0 }, pv = { 0 };
    sj_fork(&sh, true, 0, 0);
    sj_fork(&pv, false, 0, 0);
    bool premise = false;
    int child_rc = 0, parent_rc = 0, private_rc = 1, after_rc = 1;
    caps_t refused_caps = CAP_ALL;
    s64 um = -1;
    if (sh.linked && pv.linked) {
        premise    = sj_premise(&sh, true) && sj_premise(&pv, false);
        private_rc = proc_become_legate(pv.p, CAP_KILL, 1u, 0u, 0u);   // control first
        child_rc   = proc_become_legate(sh.c, CAP_KILL, 1u, 0u, 0u);
        parent_rc  = proc_become_legate(sh.p, CAP_KILL, 1u, 0u, 0u);
        refused_caps = __atomic_load_n(&sh.p->caps, __ATOMIC_ACQUIRE);
        um       = sys_munmap_range_for_proc(sh.p, sh.va, PAGE_SIZE);
        after_rc = proc_become_legate(sh.p, CAP_KILL, 1u, 0u, 0u);
    }
    sj_undo(&pv);
    sj_undo(&sh);

    TEST_ASSERT(premise, "premise: two spaces, one owner each, the page shared (or private)");
    TEST_EXPECT_EQ(private_rc, 0, "control: a parent whose fork shares nothing becomes a legate");
    TEST_ASSERT(child_rc != 0, "the child mapping the shared Burrow does not elevate");
    TEST_ASSERT(parent_rc != 0, "the parent mapping it does not elevate either");
    TEST_EXPECT_EQ((long)refused_caps, (long)0, "the refused redeem conferred nothing");
    TEST_EXPECT_EQ(um, (s64)0, "the parent unmaps the shared page");
    TEST_EXPECT_EQ(after_rc, 0, "unmapped, an untainted parent elevates again");
}

// The seals reach across: NODUMP taken by the parent after the fork (the
// stamp) or before it (the publication's record) seals the child's maps, and
// NOTRACE after the fork refuses control of the child.
void test_devproc_share_join_seals(void) {
    struct sj_pair sh = { 0 }, pv = { 0 }, sb = { 0 }, pb = { 0 };
    sj_fork(&sh, true, 0, 0);
    sj_fork(&pv, false, 0, 0);
    sj_fork(&sb, true, 0, PROC_FLAG_NODUMP);
    sj_fork(&pb, false, 0, PROC_FLAG_NODUMP);
    struct Proc *b = proc_alloc();
    bool premise = false, ctl_before = false, ctl_after = true, ctl_private = false;
    long before = -2, after = 0, private_after = -2, pre_shared = 0, pre_private = -2;
    if (sh.linked && pv.linked && sb.linked && pb.linked && b) {
        b->principal_id = sj_me();
        b->state = PROC_STATE_ALIVE;
        b->caps = 0;
        premise = sj_premise(&sh, true) && sj_premise(&pv, false) &&
                  sj_premise(&sb, true) && sj_premise(&pb, false) &&
                  (sh.c->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0 &&
                  (sb.c->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) == 0;
        before = sj_read_maps(sh.c->pid);
        proc_seal(sh.p, PROC_FLAG_NODUMP);
        proc_seal(pv.p, PROC_FLAG_NODUMP);
        after         = sj_read_maps(sh.c->pid);
        private_after = sj_read_maps(pv.c->pid);
        ctl_before  = devproc_debug_authorized(b, sh.c);
        proc_seal(sh.p, PROC_FLAG_NOTRACE);
        proc_seal(pv.p, PROC_FLAG_NOTRACE);
        ctl_after   = devproc_debug_authorized(b, sh.c);
        ctl_private = devproc_debug_authorized(b, pv.c);
        pre_shared  = sj_read_maps(sb.c->pid);
        pre_private = sj_read_maps(pb.c->pid);
    }
    if (b) { b->state = PROC_STATE_ZOMBIE; proc_free(b); }
    sj_undo(&pb);
    sj_undo(&sb);
    sj_undo(&pv);
    sj_undo(&sh);

    TEST_ASSERT(premise, "premise: four forks, separate spaces, no child carrying a seal of its own");
    TEST_ASSERT(before >= 0, "control: the child's maps reads before any seal");
    TEST_EXPECT_EQ(after, (long)-T_E_ACCES,
                   "the stamp: the parent's NODUMP after the fork seals the sharing child's maps");
    TEST_ASSERT(private_after >= 0, "control: a private fork's child is not sealed by its parent");
    TEST_ASSERT(ctl_before, "control: unsealed, the peer may control the child");
    TEST_ASSERT(!ctl_after, "the stamp: the parent's NOTRACE refuses control of the sharing child");
    TEST_ASSERT(ctl_private, "control: a private fork's child stays controllable");
    TEST_EXPECT_EQ(pre_shared, (long)-T_E_ACCES,
                   "the publication: NODUMP taken before the fork seals the sharing child's maps");
    TEST_ASSERT(pre_private >= 0, "control: the same, over a private fork, does not");
}

// The taint reaches across and outlives the mapping: a debug stamp through the
// child taints the parent's IMAGE (the record, not the parent's word), the
// parent stays tainted after it unmaps the shared page (folded into its space's
// record), and so it still does not elevate.
void test_devproc_share_join_taint(void) {
    struct sj_pair sh = { 0 }, pv = { 0 };
    sj_fork(&sh, true, 0, 0);
    sj_fork(&pv, false, 0, 0);
    bool premise = false, p_tainted = false, pv_tainted = true, still = false;
    u32 word = PROC_FLAG_DEBUG_TAINTED;
    s64 um = -1;
    int rc = 0;
    if (sh.linked && pv.linked) {
        premise = sj_premise(&sh, true) && sj_premise(&pv, false) &&
                  ((sh.p->proc_flags | sh.c->proc_flags |
                    pv.p->proc_flags | pv.c->proc_flags) & PROC_FLAG_DEBUG_TAINTED) == 0;
        irq_state_t st = proc_table_lock_acquire();
        proc_mark_debug_tainted_locked(sh.c);
        proc_mark_debug_tainted_locked(pv.c);
        p_tainted  = proc_image_tainted_locked(sh.p);
        pv_tainted = proc_image_tainted_locked(pv.p);
        word = __atomic_load_n(&sh.p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED;
        proc_table_lock_release(st);
        um = sys_munmap_range_for_proc(sh.p, sh.va, PAGE_SIZE);
        st = proc_table_lock_acquire();
        still = proc_image_tainted_locked(sh.p);
        proc_table_lock_release(st);
        rc = proc_become_legate(sh.p, CAP_KILL, 1u, 0u, 0u);
    }
    sj_undo(&pv);
    sj_undo(&sh);

    TEST_ASSERT(premise, "premise: two forks, separate spaces, nobody tainted yet");
    TEST_ASSERT(p_tainted, "the taint through the child reaches the sharing parent's image");
    TEST_EXPECT_EQ(word, 0u, "carried by the record, not stamped on the parent's word");
    TEST_ASSERT(!pv_tainted, "control: a private fork's parent is not tainted by its child");
    TEST_EXPECT_EQ(um, (s64)0, "the parent unmaps the shared page");
    TEST_ASSERT(still, "the taint outlives the mapping (folded into the space's record)");
    TEST_ASSERT(rc != 0, "so the parent still does not elevate");
}

// The two taint carriers that run on a Proc's own thread: the fork's
// inheritance (a child of a tainted IMAGE is born tainted) and the exec swap's
// (the image's taint goes on the word before the image goes). A thunk child --
// a real Proc on its own thread, fresh space -- maps one page, has a second
// space cloned from it with the publication's record written (the sj_fork
// shape: rfork_internal's own clone needs an EL0 fork context), the far side
// debugged, then forks a grandchild and execs itself. Over a private map the
// same steps taint neither.
static struct {
    bool premise;
    u32  grandchild_word;   // the grandchild's own taint bit, read on its thread
    u32  exec_word;         // the thunk's taint bit after its exec
    int  done;
} g_sjr;

static void sjr_grandchild_thunk(void *arg) {
    (void)arg;
    g_sjr.grandchild_word = __atomic_load_n(&current_thread()->proc->proc_flags, __ATOMIC_ACQUIRE)
                          & PROC_FLAG_DEBUG_TAINTED;
    exits("ok");
}

static void sjr_thunk(void *arg) {
    const bool shared = arg != NULL;
    struct Proc *me = current_thread()->proc;
    s64 va = sys_mmap_anon_core(me, PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, shared);
    struct AddrSpace *clone = va > 0 ? addrspace_clone(me->as, false) : NULL;
    struct Proc *far = clone ? proc_alloc() : NULL;
    struct AddrSpace *fown = NULL;
    if (far) {
        fown = far->as;
        far->as = clone;
        far->principal_id = me->principal_id;
        far->state = PROC_STATE_ALIVE;
        irq_state_t st = proc_table_lock_acquire();
        struct ShareFamily *spare = proc_image_share_fork_locked(me, far);
        proc_mark_debug_tainted_locked(far);
        g_sjr.premise = (__atomic_load_n(&me->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED) == 0 &&
                        (__atomic_load_n(&far->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED) != 0;
        proc_table_lock_release(st);
        share_family_put(spare);
        int gpid = rfork_with_caps(RFPROC, sjr_grandchild_thunk, NULL, CAP_NONE);
        int gst = -1;
        if (gpid <= 0 || wait_pid_for(gpid, 0, &gst) != gpid) g_sjr.premise = false;
        struct AddrSpace *nas = addrspace_alloc(me->page_budget);
        if (nas) {
            proc_exec_replace(me, nas, me->phenotype);
            g_sjr.exec_word = __atomic_load_n(&me->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED;
            g_sjr.done = 1;
        }
        far->as = fown;
        far->state = PROC_STATE_ZOMBIE;
        proc_free(far);
    }
    if (clone) addrspace_unref(clone);
    exits("ok");
}

static void sjr_run(bool shared, bool *premise, u32 *gword, u32 *eword) {
    g_sjr.premise = false;
    g_sjr.grandchild_word = shared ? 0u : PROC_FLAG_DEBUG_TAINTED;   // the losing value
    g_sjr.exec_word       = shared ? 0u : PROC_FLAG_DEBUG_TAINTED;
    g_sjr.done = 0;
    int pid = rfork_with_caps(RFPROC, sjr_thunk, shared ? (void *)1 : NULL, CAP_NONE);
    int st = -1;
    int reaped = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    *premise = pid > 0 && reaped == pid && g_sjr.premise && g_sjr.done == 1;
    *gword = g_sjr.grandchild_word;
    *eword = g_sjr.exec_word;
}

void test_devproc_share_join_fork_and_exec(void) {
    bool sp = false, pp = false;
    u32 sg = 0, se = 0, pg = PROC_FLAG_DEBUG_TAINTED, pe = PROC_FLAG_DEBUG_TAINTED;
    sjr_run(true, &sp, &sg, &se);
    sjr_run(false, &pp, &pg, &pe);
    TEST_ASSERT(sp && pp, "premise: each thunk shared (or not) its page, the far side debugged, forked and exec'd");
    TEST_ASSERT(sg != 0, "a child forked from a shared image debugged elsewhere is born tainted");
    TEST_ASSERT(se != 0, "and the image's taint goes on the word at exec");
    TEST_EXPECT_EQ(pg, 0u, "control: a private fork's child is born clean");
    TEST_EXPECT_EQ(pe, 0u, "control: and its exec leaves the word clean");
}

// Vote 122 (DEBUG-FS-DESIGN 3.4): a rival fork. Two forks of one parent each
// clone before either publishes, so each clone gives its child a NEW family
// (the parent has none yet). The first publication links the parent to its
// child's family; the second finds the parent in another one and must move its
// child onto it and hand the spare back -- or a debug stamp through that child
// would land in a family no other space reads. The first child, which needed
// no move, is the control, and the live-record count is a second axis: one
// family for three spaces, the spare freed.
void test_devproc_share_family_rival_fork(void) {
    const u64 base = share_family_live_for_test();
    struct Proc *p = proc_alloc(), *ca = proc_alloc(), *cb = proc_alloc();
    struct AddrSpace *aown = NULL, *bown = NULL, *aclone = NULL, *bclone = NULL;
    struct ShareFamily *fa = NULL, *fb = NULL, *spare_a = NULL, *spare_b = NULL;
    bool premise = false, linked = false, a_kept = false, b_moved = false, b_recorded = false;
    bool p_clean = false, p_tainted = false, a_tainted = false;
    u64 live_two = 0, live_one = 0;
    if (p && ca && cb) {
        const u32 me = sj_me();
        p->principal_id = ca->principal_id = cb->principal_id = me;
        p->state = ca->state = cb->state = PROC_STATE_ALIVE;
        // Only the rival child holds CAP_KILL, so only its publication can put
        // it in a family: it must land in the one the parent reads.
        p->caps = ca->caps = 0;
        cb->caps = CAP_KILL;
        s64 va = sys_mmap_anon_core(p, PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true);
        aclone = va > 0 ? addrspace_clone(p->as, false) : NULL;
        bclone = aclone ? addrspace_clone(p->as, false) : NULL;
        if (bclone) {
            aown = ca->as; ca->as = aclone;
            bown = cb->as; cb->as = bclone;
            fa = aclone->family;
            fb = bclone->family;
            live_two = share_family_live_for_test();
            proc_test_link(p); proc_test_link(ca); proc_test_link(cb);
            linked = true;
            premise = fa && fb && fa != fb && !p->as->family && live_two == base + 2u;
        }
        // Without the two families the reads below have nothing to read: the
        // test fails at its premise instead of dereferencing a missing one.
        if (premise) {
            irq_state_t st = proc_table_lock_acquire();
            spare_a = proc_image_share_fork_locked(p, ca);
            // Read before the rival runs: nobody yet has given the family
            // CAP_KILL, so b_recorded below can come only from the rival.
            const bool a_no_kill = (__atomic_load_n(&fa->caps, __ATOMIC_ACQUIRE) & CAP_KILL) == 0;
            spare_b = proc_image_share_fork_locked(p, cb);      // THE RIVAL
            a_kept  = spare_a == NULL && ca->as->family == fa && p->as->family == fa && a_no_kill;
            b_moved = spare_b == fb && cb->as->family == fa;
            b_recorded = (__atomic_load_n(&fa->caps, __ATOMIC_ACQUIRE) & CAP_KILL) != 0;
            p_clean = !proc_image_tainted_locked(p);
            proc_mark_debug_tainted_locked(cb);
            p_tainted = proc_image_tainted_locked(p);
            a_tainted = proc_image_tainted_locked(ca);
            proc_table_lock_release(st);
            share_family_put(spare_a);
            share_family_put(spare_b);
            live_one = share_family_live_for_test();
        }
    }
    if (linked) { proc_test_unlink(cb); proc_test_unlink(ca); proc_test_unlink(p); }
    if (cb) {
        if (bclone) { cb->as = bown; addrspace_unref(bclone); }
        cb->state = PROC_STATE_ZOMBIE; proc_free(cb);
    }
    if (ca) {
        if (aclone) { ca->as = aown; addrspace_unref(aclone); }
        ca->state = PROC_STATE_ZOMBIE; proc_free(ca);
    }
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    const u64 live_end = share_family_live_for_test();

    TEST_ASSERT(premise, "premise: two clones before either publication, each in a new family, the parent in none");
    TEST_ASSERT(a_kept, "control: the first publication links the parent to its child's family and hands nothing back");
    TEST_ASSERT(b_moved, "the rival publication moves its child onto the parent's family and hands its own back");
    TEST_ASSERT(b_recorded, "and records its child's caps in that family, not the one it handed back");
    TEST_ASSERT(p_clean, "premise: nobody tainted before the stamp");
    TEST_ASSERT(p_tainted, "a debug stamp through the moved child reaches the parent's image");
    TEST_ASSERT(a_tainted, "and the other child's: one family for the three spaces");
    TEST_EXPECT_EQ(live_one, base + 1u, "the spare is freed: one live family record");
    TEST_EXPECT_EQ(live_end, base, "and none once every member space is gone");
}

// Vote 122: the count the family's join reads follows every piece of a split
// shared mapping. The parent maps three shared pages and forks; protecting the
// middle page splits the mapping into three; unmapping the first piece leaves
// two, so the parent still does not elevate. Unmapping the rest lets it: the
// control is the same Proc with nothing shared left.
void test_devproc_share_family_counts_every_piece(void) {
    struct sj_pair sh = { 0 };
    sj_fork_len(&sh, true, 0, 0, 3u * PAGE_SIZE);
    bool premise = false;
    u32 whole = 0, split = 0, two = 9, none = 9;
    s64 pr = -1, um1 = -1, um2 = -1;
    int refused = 0, admitted = 1;
    if (sh.linked) {
        premise = sj_premise(&sh, true) && sh.p->as->family != NULL &&
                  sh.p->as->family == sh.c->as->family;
        whole = sh.p->as->shared_maps;
        pr    = sys_burrow_protect_for_proc(sh.p, sh.va + PAGE_SIZE, PAGE_SIZE,
                                            (u64)BURROW_PROT_READ, 0);
        split = sh.p->as->shared_maps;
        um1   = sys_munmap_range_for_proc(sh.p, sh.va, PAGE_SIZE);
        two   = sh.p->as->shared_maps;
        refused = proc_become_legate(sh.p, CAP_KILL, 1u, 0u, 0u);   // THE REGRESSION
        um2   = sys_munmap_range_for_proc(sh.p, sh.va + PAGE_SIZE, 2u * PAGE_SIZE);
        none  = sh.p->as->shared_maps;
        admitted = proc_become_legate(sh.p, CAP_KILL, 1u, 0u, 0u);
    }
    sj_undo(&sh);

    TEST_ASSERT(premise, "premise: two spaces in one family over three shared pages");
    TEST_EXPECT_EQ(whole, 1u, "one shared mapping before the split");
    TEST_EXPECT_EQ(pr, (s64)0, "the middle page is protected read-only");
    TEST_EXPECT_EQ(split, 3u, "the split counts every piece");
    TEST_EXPECT_EQ(um1, (s64)0, "the first piece is unmapped");
    TEST_EXPECT_EQ(two, 2u, "two pieces still counted");
    TEST_ASSERT(refused != 0, "still mapping shared memory, the parent does not elevate");
    TEST_EXPECT_EQ(um2, (s64)0, "the rest is unmapped");
    TEST_EXPECT_EQ(none, 0u, "nothing shared left");
    TEST_EXPECT_EQ(admitted, 0, "control: with nothing shared left, the untainted parent elevates");
}

// Vote 122: the family record's references, one per member space. A sharing
// fork makes one record for two spaces; the child's space leaving drops one
// and the record stays for the parent; the parent's leaving frees it. A fork
// over a private map makes none (the control).
void test_devproc_share_family_lifetime(void) {
    const u64 base = share_family_live_for_test();
    struct sj_pair sh = { 0 }, pv = { 0 };
    sj_fork(&sh, true, 0, 0);
    const u64 after_shared = share_family_live_for_test();
    sj_fork(&pv, false, 0, 0);
    const u64 after_private = share_family_live_for_test();
    bool premise = false, one_record = false, private_none = false;
    u64 child_gone = 0;
    if (sh.linked && pv.linked) {
        premise = sj_premise(&sh, true) && sj_premise(&pv, false);
        one_record = sh.p->as->family != NULL && sh.p->as->family == sh.c->as->family &&
                     __atomic_load_n(&sh.p->as->family->refs, __ATOMIC_ACQUIRE) == 2u;
        private_none = pv.p->as->family == NULL && pv.c->as->family == NULL;
        // Off the table while its space is swapped, so no walker meets the
        // clone being freed; back on it with its own, as sj_undo expects.
        proc_test_unlink(sh.c);
        sh.c->as = sh.cown;
        addrspace_unref(sh.clone);
        sh.clone = NULL;
        proc_test_link(sh.c);
        child_gone = share_family_live_for_test();
    }
    sj_undo(&pv);
    sj_undo(&sh);
    const u64 end = share_family_live_for_test();

    TEST_ASSERT(premise, "premise: two forks, separate spaces, one shared and one private");
    TEST_EXPECT_EQ(after_shared, base + 1u, "a sharing fork makes one family record");
    TEST_ASSERT(one_record, "both spaces point at it, one reference each");
    TEST_EXPECT_EQ(after_private, base + 1u, "control: a private fork makes none");
    TEST_ASSERT(private_none, "control: and neither of its spaces is in a family");
    TEST_EXPECT_EQ(child_gone, base + 1u, "the child's space leaving keeps the record for the parent");
    TEST_EXPECT_EQ(end, base, "the parent's leaving frees it");
}

// The second fork of a space already in a family (audit round 37 P3-1): the
// clone gives the child the parent's family and takes its reference, so the
// publication has nothing to move or hand back. A missing reference would
// free the record under its members at their puts; a broken count therefore
// keeps an extra reference here, so it fails this test rather than the boot.
void test_devproc_share_family_second_fork_adopts(void) {
    const u64 base = share_family_live_for_test();
    struct sj_pair sh = { 0 };
    sj_fork(&sh, true, 0, 0);
    struct Proc *c2 = proc_alloc();
    struct AddrSpace *c2own = NULL, *clone2 = NULL;
    struct ShareFamily *f = NULL, *spare = NULL;
    bool premise = false, adopted = false, linked2 = false;
    u32 refs_clone = 0, refs_pub = 0;
    u64 live = 0;
    if (sh.linked && c2) {
        f = sh.p->as->family;
        premise = f != NULL && f == sh.c->as->family &&
                  __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE) == 2u;
        clone2 = premise ? addrspace_clone(sh.p->as, false) : NULL;
        if (clone2) {
            adopted    = clone2->family == f;
            refs_clone = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
            if (refs_clone != 3u) share_family_get(f);
            c2own = c2->as;
            c2->as = clone2;
            c2->principal_id = sj_me();
            c2->state = PROC_STATE_ALIVE;
            proc_test_link(c2);
            linked2 = true;
            irq_state_t st = proc_table_lock_acquire();
            spare = proc_image_share_fork_locked(sh.p, c2);
            refs_pub = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
            proc_table_lock_release(st);
            share_family_put(spare);
            live = share_family_live_for_test();
        }
    }
    if (c2) {
        if (linked2) proc_test_unlink(c2);
        if (clone2) { c2->as = c2own; addrspace_unref(clone2); }
        c2->state = PROC_STATE_ZOMBIE;
        proc_free(c2);
    }
    sj_undo(&sh);
    const u64 end = share_family_live_for_test();

    TEST_ASSERT(premise, "premise: a parent and its child in one family, one reference each");
    TEST_ASSERT(adopted, "the second clone gives its child the parent's family");
    TEST_EXPECT_EQ(refs_clone, 3u, "and takes the family's reference for it");
    TEST_ASSERT(spare == NULL, "the publication has nothing to hand back");
    TEST_EXPECT_EQ(refs_pub, 3u, "nor to take: one reference per member space");
    TEST_EXPECT_EQ(live, base + 1u, "one record for the three spaces");
    TEST_EXPECT_EQ(end, base, "and none once every member space is gone");
}

// A fork in flight across "unmap, then elevate" (audit round 37 P1-1). The
// clone copies the parent's image while it maps the shared page, so the
// child would map it too; a peer thread then unmaps it, a debugger stamps the
// family through the first child (it covered that family, which held nothing
// elevated), and the parent redeems a propagating clearance -- admitted, its
// image no longer reaching the family. The carve then runs with the caps the
// parent held before its clone: the child carries none of what the parent
// gained after the image was taken. The control is a fork begun after the
// elevation, whose carve propagates it, so the refusal is the clone-time
// bound's and not a scope that never propagates. The clone in rfork_internal
// is EL0-only, so its read before the clone is review's; the carve is the
// one it calls.
void test_devproc_share_family_fork_in_flight(void) {
    struct sj_pair sh = { 0 };
    sj_fork(&sh, true, 0, 0);
    struct AddrSpace *clone2 = NULL;
    struct ShareFamily *f = NULL;
    bool premise = false, adopted = false;
    caps_t in_flight = CAP_KILL, after = 0, held = 0;
    s64 um = -1;
    int rc = -1;
    u32 refs = 0;
    if (sh.linked) {
        f = sh.p->as->family;
        const caps_t at_clone = __atomic_load_n(&sh.p->caps, __ATOMIC_ACQUIRE);
        clone2 = f ? addrspace_clone(sh.p->as, false) : NULL;
        if (clone2) {
            adopted = clone2->family == f &&
                      __atomic_load_n(&clone2->shared_maps, __ATOMIC_ACQUIRE) == 1u;
            refs = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
            if (refs != 3u) share_family_get(f);
            um = sys_munmap_range_for_proc(sh.p, sh.va, PAGE_SIZE);
            irq_state_t st = proc_table_lock_acquire();
            proc_mark_debug_tainted_locked(sh.c);
            proc_table_lock_release(st);
            rc = proc_become_legate(sh.p, CAP_KILL, 1u, 0u, LEGATE_FLAG_PROPAGATING);
            held = __atomic_load_n(&sh.p->caps, __ATOMIC_ACQUIRE);
            const caps_t mask = CAP_ALL | CAP_ELEVATION_ONLY;
            in_flight = proc_fork_carve(sh.p, at_clone, mask).caps;   // THE REGRESSION
            after     = proc_fork_carve(sh.p, held, mask).caps;
            premise = at_clone == 0 && (held & CAP_KILL) != 0;
        }
    }
    if (clone2) addrspace_unref(clone2);
    sj_undo(&sh);

    TEST_ASSERT(f != NULL && adopted, "premise: the fork in flight maps the shared page, in the parent's family");
    TEST_EXPECT_EQ(refs, 3u, "premise: its space holds a reference to the family");
    TEST_EXPECT_EQ(um, (s64)0, "a peer thread unmaps the parent's shared page");
    TEST_EXPECT_EQ(rc, 0, "unmapped and untainted, the parent elevates (vote 122)");
    TEST_ASSERT(premise, "premise: the parent held nothing before the clone and CAP_KILL now");
    TEST_EXPECT_EQ((long)(in_flight & CAP_KILL), 0L,
                   "the fork in flight carries none of what the parent gained after its clone");
    TEST_ASSERT((after & CAP_KILL) != 0,
                "control: a fork begun after the elevation propagates it");
}

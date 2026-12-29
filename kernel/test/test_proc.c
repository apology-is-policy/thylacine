// rfork / exits / wait_pid lifecycle tests (P2-D / P2-Db).
//
// Three tests:
//
//   proc.rfork_basic_smoke
//     Boot kthread rforks one child running an entry that sets a flag
//     and calls exits("ok"). Boot calls wait_pid(&status); verifies the
//     reaped PID matches the rforked PID and status is 0.
//
//   proc.rfork_exits_status
//     Same shape, but the child calls exits("err"); verifies status
//     translates to non-zero.
//
//   proc.rfork_stress_1000
//     1000 iterations of rfork → exits → wait_pid in batches of 8.
//     Verifies proc_total_destroyed advances by 1000 and slub baseline
//     returns to within tolerance — primary leak check at the multi-
//     process surface (P2-A trip-hazards #80, #81 + the lifecycle gates
//     in proc_free + thread_free). Per-CPU run counters track which
//     CPU(s) executed children; sum must equal ITERS.
//
// At v1.0 P2-Db the children run in kernel mode (no userspace yet);
// rfork takes a kernel function pointer as entry. The full userspace
// rfork-from-syscall split lands at P2-G with the ELF loader.
//
// Cross-CPU placement note: at this phase secondaries do not run their
// own timer IRQs (per-CPU timer init lands later) and rfork doesn't
// send IPI_RESCHED to peers. Children placed by ready() into the local
// run tree are typically picked by the same CPU before secondaries
// have a chance to steal — so per-CPU work distribution is opportunistic
// rather than guaranteed at this phase. A dedicated cross-CPU test
// lands once either secondary timers OR rfork-driven IPI_RESCHED is
// wired (post-P2-Db; tracked as an open follow-up).

#include "test.h"
#include "test_ear.h"

#include "../../arch/arm64/exception.h"  // PTY-4: struct exception_context + syscall_dispatch
#include <thylacine/cons.h>       // #126: the drain-tap hooks the orphan-diag routing test uses
#include <thylacine/extinction.h>
#include <thylacine/notes.h>      // PTY-1f: the tty:* note names + queue walk
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/syscall.h>    // PTY-4: SYS_WAIT_PID + the wait flags
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/vivarium.h>  // #247/F3: the sigtab the exec reset frees
#include "../../mm/slub.h"      // #247/F3: kzalloc -- a REAL sigtab, so the kfree runs
#include <thylacine/types.h>
#include <thylacine/vivarium.h>      // #243: the sigtab accessors the exec-reset test drives
#include "../../mm/slub.h"           // #243: kzalloc for that test's disposition table

#include "../../arch/arm64/timer.h"   // PTY-1f: the sleeper thunk's deadlines
#include <thylacine/page.h>           // PTY-4e #19: the torpor sleeper's page
#include <thylacine/torpor.h>         // PTY-4e #19: the preserved-wait probe
#include <thylacine/devctl.h>

static volatile u32 g_proc_test_ran;
static volatile u64 g_cpu_run_count[DTB_MAX_CPUS];
static volatile u32 g_grandchild_ran;
static volatile u32 g_grandchild_status_seen;
static volatile u32 g_orphan_grandchild_ran;
static volatile u32 g_console_child_attached;
static volatile u32 g_console_parent_attached;
static volatile u64 g_stripes_child;

static void proc_test_child_ok(void *arg) {
    (void)arg;
    g_proc_test_ran++;
    exits("ok");
}

static void proc_test_child_err(void *arg) {
    (void)arg;
    g_proc_test_ran++;
    exits("err");
}

static void proc_test_child_record_cpu(void *arg) {
    (void)arg;
    unsigned cpu = smp_cpu_idx_self();
    if (cpu < DTB_MAX_CPUS) {
        __atomic_fetch_add(&g_cpu_run_count[cpu], 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&g_proc_test_ran, 1, __ATOMIC_RELAXED);
    exits("ok");
}

void test_proc_rfork_basic_smoke(void) {
    g_proc_test_ran = 0;

    u64 created_before   = proc_total_created();
    u64 destroyed_before = proc_total_destroyed();

    int child_pid = rfork(RFPROC, proc_test_child_ok, NULL);
    TEST_ASSERT(child_pid > 0, "rfork failed (returned <= 0)");
    TEST_ASSERT(proc_total_created() == created_before + 1,
        "proc_total_created did not advance");

    int status = -1;
    int reaped_pid = wait_pid(&status);

    TEST_EXPECT_EQ(reaped_pid, child_pid,
        "wait_pid returned a different PID than rfork");
    TEST_EXPECT_EQ(status, 0,
        "exits(\"ok\") should produce status 0");
    TEST_EXPECT_EQ(g_proc_test_ran, 1u,
        "child entry didn't run before exits");
    TEST_ASSERT(proc_total_destroyed() == destroyed_before + 1,
        "proc_total_destroyed did not advance");
}

void test_proc_rfork_exits_status(void) {
    g_proc_test_ran = 0;

    int child_pid = rfork(RFPROC, proc_test_child_err, NULL);
    TEST_ASSERT(child_pid > 0, "rfork failed");

    int status = 0;
    int reaped_pid = wait_pid(&status);

    TEST_EXPECT_EQ(reaped_pid, child_pid,
        "wait_pid returned a different PID");
    TEST_ASSERT(status != 0,
        "exits(\"err\") should produce non-zero status");
    TEST_EXPECT_EQ(g_proc_test_ran, 1u,
        "child entry didn't run");
}

// Stress: 1000 iterations of rfork → exits → wait_pid in batches of 8.
// Verifies no leak in the descriptor caches + alloc_pages baseline.
// Per-CPU run counters track which CPU(s) ran the children; sum must
// equal ITERS.
void test_proc_rfork_stress_1000(void) {
    enum { ITERS = 1000 };
    enum { BATCH = 8 };       // rfork BATCH children before reaping any

    u64 created_before     = proc_total_created();
    u64 destroyed_before   = proc_total_destroyed();
    u64 t_created_before   = thread_total_created();
    u64 t_destroyed_before = thread_total_destroyed();

    g_proc_test_ran = 0;
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) g_cpu_run_count[i] = 0;

    int done = 0;
    while (done < ITERS) {
        int batch = (ITERS - done < BATCH) ? (ITERS - done) : BATCH;

        // Fan out `batch` children into the local run tree.
        for (int j = 0; j < batch; j++) {
            int pid = rfork(RFPROC, proc_test_child_record_cpu, NULL);
            TEST_ASSERT(pid > 0, "rfork failed mid-stress");
        }

        // Reap them all.
        for (int j = 0; j < batch; j++) {
            int status = -1;
            int reaped_pid = wait_pid(&status);
            TEST_ASSERT(reaped_pid > 0, "wait_pid failed mid-stress");
            TEST_EXPECT_EQ(status, 0, "stress child wrong status");
        }

        done += batch;
    }

    u32 ran = __atomic_load_n(&g_proc_test_ran, __ATOMIC_RELAXED);
    TEST_EXPECT_EQ(ran, (u32)ITERS, "child ran count mismatch");
    TEST_ASSERT(proc_total_created() - created_before == ITERS,
        "proc_total_created didn't track ITERS");
    TEST_ASSERT(proc_total_destroyed() - destroyed_before == ITERS,
        "proc_total_destroyed didn't track ITERS");
    TEST_ASSERT(thread_total_created() - t_created_before == ITERS,
        "thread_total_created didn't track ITERS");
    TEST_ASSERT(thread_total_destroyed() - t_destroyed_before == ITERS,
        "thread_total_destroyed didn't track ITERS");

    u64 sum = 0;
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        sum += g_cpu_run_count[i];
    }
    TEST_ASSERT(sum == (u64)ITERS,
        "per-CPU run counters' sum mismatch with ITERS");
}

// =============================================================================
// P3-A (R5-H F75 close): cascading-lineage tests.
//
// Exercises three-level lineage (boot → child → grandchild) so the
// proc-table-lock paths in proc_link_child / proc_unlink_child /
// proc_reparent_children / wait_pid_for's locked re-scan are all exercised in
// nested configurations.
//
// At v1.0 P3-A this is also a regression-protector against future
// changes that bypass the locking discipline. The tests don't
// deterministically trigger the F75 race (timing-dependent on SMP
// interleaving), but they DO exercise every locked path. Combined with
// work-stealing's opportunistic placement, the stress variant has a
// real chance of triggering the race window and would surface a panic
// or a counter mismatch under regression.
// =============================================================================

static void grandchild_entry_ok(void *arg) {
    (void)arg;
    __atomic_fetch_add(&g_grandchild_ran, 1, __ATOMIC_RELAXED);
    exits("ok");
}

static void child_entry_with_grandchild_wait(void *arg) {
    (void)arg;

    int gc_pid = rfork(RFPROC, grandchild_entry_ok, NULL);
    if (gc_pid <= 0) extinction("test: grandchild rfork failed");

    int gc_status = -1;
    int reaped = wait_pid(&gc_status);
    if (reaped != gc_pid)
        extinction("test: child wait_pid returned wrong pid");
    if (gc_status == 0)
        __atomic_fetch_add(&g_grandchild_status_seen, 1, __ATOMIC_RELAXED);

    exits("ok");
}

// proc.cascading_rfork_wait_smoke
//   boot rforks A; A rforks B; B exits; A waits for B (reaps); A exits;
//   boot waits for A (reaps).
//
// Exercises:
//   * Multi-level rfork (boot's rfork → A's rfork from inside its kthread)
//   * Nested wait_pid (A waits for B; boot waits for A)
//   * Nested exits (B exits → wakes A; A exits → wakes boot)
//   * The proc-table-lock paths under nested concurrency on SMP
//
// At v1.0 P3-A: with work-stealing, A may run on a secondary CPU and
// B may run on yet another CPU — exercising the cross-CPU lineage path.
// All Procs are reaped; no leaks.
void test_proc_cascading_rfork_wait_smoke(void) {
    u64 created_before     = proc_total_created();
    u64 destroyed_before   = proc_total_destroyed();
    u64 t_created_before   = thread_total_created();
    u64 t_destroyed_before = thread_total_destroyed();

    g_grandchild_ran          = 0;
    g_grandchild_status_seen  = 0;

    int child_pid = rfork(RFPROC, child_entry_with_grandchild_wait, NULL);
    TEST_ASSERT(child_pid > 0, "outer rfork failed");

    int child_status = -1;
    int reaped = wait_pid(&child_status);
    TEST_EXPECT_EQ(reaped, child_pid,
        "boot wait_pid returned wrong pid");
    TEST_EXPECT_EQ(child_status, 0,
        "child status not 0 (cascading exits chain broken)");

    u32 gc_ran    = __atomic_load_n(&g_grandchild_ran, __ATOMIC_RELAXED);
    u32 gc_status = __atomic_load_n(&g_grandchild_status_seen, __ATOMIC_RELAXED);
    TEST_EXPECT_EQ(gc_ran, 1u,
        "grandchild did not run");
    TEST_EXPECT_EQ(gc_status, 1u,
        "grandchild status not observed by child wait_pid");

    // 2 procs created (child + grandchild); 2 destroyed (child reaped by
    // boot; grandchild reaped by child). 2 threads similarly.
    TEST_ASSERT(proc_total_created()   - created_before     == 2,
        "cascading: proc_total_created mismatch");
    TEST_ASSERT(proc_total_destroyed() - destroyed_before   == 2,
        "cascading: proc_total_destroyed mismatch (leaked Proc?)");
    TEST_ASSERT(thread_total_created()   - t_created_before == 2,
        "cascading: thread_total_created mismatch");
    TEST_ASSERT(thread_total_destroyed() - t_destroyed_before == 2,
        "cascading: thread_total_destroyed mismatch (leaked Thread?)");
}

// proc.orphan_reparent_smoke (R6-A F106 close)
//   boot rforks A; A rforks B (grandchild); A exits WITHOUT waiting for B
//   → A's proc_reparent_children moves B from A->children to kproc->children
//   under proc_table_lock; A goes ZOMBIE; B continues running. Boot reaps
//   A (and eventually B too — boot's wait_pid is on kproc, and B was
//   reparented to kproc, so boot can reap B in a subsequent wait_pid).
//
//   Since 2B-F3 this exercises the kproc FALLBACK leg of the adopter
//   selection (g_init_proc is NULL during the in-kernel test phase —
//   joey is created after test_run_all). The init leg is
//   proc.orphan_reparent_to_init below.
//
// This is the test that the cascading_rfork_stress did NOT exercise:
// proc_reparent_children with NON-EMPTY p->children. Without the
// proc_table_lock at this site, the F75 race would fire — A's reparent
// rewriting B->parent concurrently with B's exits reading B->parent for
// its own wakeup. With the lock, the rewrite is serialized; B sees a
// consistent post-rewrite p->parent (= kproc).
//
// Boot drains all kproc children via repeated wait_pid until no children
// remain. At v1.0 this test is non-leaking IF kproc's adopted orphans
// are reapable by boot — which they are because boot IS kproc's thread.
// (Future scenarios where kproc adopts orphans from a Proc whose parent
// is NOT boot would leak; v1.0 doesn't have such scenarios.)

static void orphan_grandchild_entry(void *arg) {
    (void)arg;
    __atomic_fetch_add(&g_orphan_grandchild_ran, 1, __ATOMIC_RELAXED);
    exits("ok");
}

static void parent_with_orphan_entry(void *arg) {
    (void)arg;
    int gc_pid = rfork(RFPROC, orphan_grandchild_entry, NULL);
    if (gc_pid <= 0) extinction("test: orphan_grandchild rfork failed");
    // Do NOT wait for the grandchild. exits() will reparent it to kproc
    // via proc_reparent_children — exercising the F75 lock-protected
    // path with non-empty p->children.
    exits("ok");
}

void test_proc_orphan_reparent_smoke(void) {
    u64 created_before     = proc_total_created();
    u64 destroyed_before   = proc_total_destroyed();
    u64 t_created_before   = thread_total_created();
    u64 t_destroyed_before = thread_total_destroyed();

    g_orphan_grandchild_ran = 0;

    int child_pid = rfork(RFPROC, parent_with_orphan_entry, NULL);
    TEST_ASSERT(child_pid > 0, "outer rfork failed");

    // Drain all kproc children. The F75 race is exercised at the moment
    // the orphan child enters proc_reparent_children with non-empty
    // p->children. Lock discipline ensures B->parent rewrite is atomic
    // with B's eventual exits-side wakeup. We don't deterministically
    // know the order of reaps (A first or B first depends on scheduler
    // interleaving), only that BOTH must complete.
    int reap_count = 0;
    int reaped_a   = 0;
    while (reap_count < 8) {                  // bounded safety; expect 2
        int status = -1;
        int reaped = wait_pid(&status);
        if (reaped <= 0) break;               // no more children
        reap_count++;
        if (reaped == child_pid) reaped_a = 1;
        TEST_EXPECT_EQ(status, 0,
            "orphan-reparent: reaped Proc had non-zero status");
    }

    TEST_ASSERT(reap_count == 2,
        "orphan-reparent: expected exactly 2 reaps (child + reparented "
        "grandchild); got count != 2 — F75 race may have occurred OR "
        "B never ran (work-stealing didn't pick it up)");
    TEST_ASSERT(reaped_a,
        "orphan-reparent: child (A) was not among the reaps");
    TEST_EXPECT_EQ(g_orphan_grandchild_ran, 1u,
        "orphan-reparent: grandchild did not run (couldn't have exits'd)");

    TEST_ASSERT(proc_total_created()     - created_before     == 2,
        "orphan-reparent: proc_total_created mismatch");
    TEST_ASSERT(proc_total_destroyed()   - destroyed_before   == 2,
        "orphan-reparent: proc_total_destroyed mismatch (LEAK?)");
    TEST_ASSERT(thread_total_created()   - t_created_before   == 2,
        "orphan-reparent: thread_total_created mismatch");
    TEST_ASSERT(thread_total_destroyed() - t_destroyed_before == 2,
        "orphan-reparent: thread_total_destroyed mismatch (Thread leak?)");
}

// =============================================================================
// proc.orphan_diag_uses_cons_path (#126)
//
// The #80 orphan diagnostic is emitted from proc_reparent_children WHILE
// HOLDING g_proc_table_lock -- which proc.c takes irqsave 40 times and plain 0
// times, so it is always IRQ-masked. On the direct uart_* path uart_putc's #67
// bound is 20 ms PER BYTE against a full TX FIFO, and the line is ~90 bytes: a
// stalled host consumer therefore held the GLOBAL process-table lock IRQ-masked
// for ~1.8 s per adoption -- precisely the interrupt-dead stall #67's bound was
// introduced to prevent, reconstituted by iterating it. A per-item bound is not
// a per-operation bound.
//
// WHY THIS ASSERTS ROUTING AND NOT DURATION. The obvious test -- stall the TX
// and require the adoption to finish quickly -- would be VACUOUS here.
// uart_test_tx_stall() gates uart_tx_try_putc ONLY; uart_putc reads the real
// PL011 FR, which under QEMU is essentially never TXFF. So the pre-fix path
// does not spin under that hook at all, and an "elapsed < N ms" assertion would
// pass IDENTICALLY before and after the fix -- an assertion satisfiable by the
// broken system. The discriminator is WHERE THE BYTES GO, and the drain tap
// makes that directly observable: cons_drain_tap fires from the cons emitters
// ONLY, so the pre-fix uart_puts reaches it never. This is the
// cons.sys_puts_uses_shared_console_path (#76) method applied to the other
// caller that had been left behind on the direct path.
//
// It pins BOTH properties the fix delivers: the emit no longer spins under the
// global lock, AND the line reaches the G-4 renderer instead of being
// serial-only (#76). With the drain ARMED it also exercises the emit's wake
// path UNDER g_proc_table_lock -- cons_drain_tap wakes the drain + mgr rendezes
// with the lock held, which is the proc_table_lock -> rendez order this very
// function's child_waiters wake already relies on.
//
// NON-VACUOUS: restore the uart_puts/uart_putdec calls in
// proc_reparent_children and the drain captures nothing -- `have` is 0 and the
// marker assert fails. It fails equally if the diagnostic is simply DELETED,
// which is the "fix" a duration assertion would have waved through.
// =============================================================================

static volatile u32 g_diag_orphan_ran;

static void diag_orphan_grandchild_entry(void *arg) {
    (void)arg;
    __atomic_fetch_add(&g_diag_orphan_ran, 1, __ATOMIC_RELAXED);
    exits("ok");
}

static void diag_orphan_parent_entry(void *arg) {
    (void)arg;
    int gc_pid = rfork(RFPROC, diag_orphan_grandchild_entry, NULL);
    if (gc_pid <= 0) extinction("test: #126 diag orphan grandchild rfork failed");
    // Do NOT wait: exits() reparents the grandchild, which is what emits the
    // #80 line from inside proc_reparent_children, under the lock.
    exits("ok");
}

void test_proc_orphan_diag_uses_cons_path(void) {
    g_diag_orphan_ran = 0;
    cons_test_reset();
    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain arms");

    int child_pid  = rfork(RFPROC, diag_orphan_parent_entry, NULL);
    int reap_count = 0;
    if (child_pid > 0) {
        while (reap_count < 8) {              // bounded safety; expect 2
            int status = -1;
            if (wait_pid(&status) <= 0) break;
            reap_count++;
        }
    }

    // Sample + DISARM before asserting. TEST_ASSERT returns on failure, and a
    // drain left open makes every later drain test fail with a single-open -1
    // instead of its own verdict (the #76 discipline). The count is sampled
    // with the NON-BLOCKING cons_test_drain_count() FIRST: cons_drain_read
    // sleeps on an armed-but-empty drain, so reading first would turn a
    // pre-fix run into a BOOT HANG instead of a failed test -- and a hang
    // reports nothing.
    u32  have = cons_test_drain_count();
    u8   dbuf[256];
    long dn   = (have > 0u) ? cons_drain_read(dbuf, (long)sizeof dbuf) : 0;
    cons_drain_close();
    cons_test_reset();

    TEST_ASSERT(child_pid > 0, "#126: outer rfork failed");
    TEST_ASSERT(reap_count == 2,
                "#126: expected exactly 2 reaps (parent + adopted orphan) -- "
                "no adoption means nothing emitted the line under test");
    TEST_EXPECT_EQ(g_diag_orphan_ran, 1u, "#126: grandchild did not run");

    // THE PROPERTY: the orphan diagnostic reached the drain tap, so it went
    // through the cons_diag_line API (TX ring, non-spinning, tapped, one push) and not uart_puts.
    TEST_ASSERT(have > 0u,
                "#126: the orphan diagnostic never reached the drain tap -- it "
                "is still on the direct uart_* path (or was deleted)");
    TEST_ASSERT(dn > 0, "#126: drain read returned the tapped bytes");

    // Search rather than match at offset 0: the property is "the orphan line
    // reached the tap", NOT "nothing else wrote to the console". Pinning the
    // offset would couple this test to unrelated console traffic and then
    // blame proc_reparent_children for it.
    static const u8 want[] = { 'p','r','o','c',':',' ','o','r','p','h','a','n' };
    bool found = false;
    for (long i = 0; !found && i + (long)sizeof(want) <= dn; i++) {
        u32 k = 0;
        while (k < sizeof(want) && dbuf[i + (long)k] == want[k]) k++;
        found = (k == sizeof(want));
    }
    TEST_ASSERT(found, "#126: drain holds the orphan diagnostic verbatim");
}

// =============================================================================
// 2B-F3: orphan reparent targets init (g_init_proc) when published.
//
// proc.orphan_reparent_to_init
//   boot rforks I (a stand-in init that spins until released, then reaps
//   its adopted orphan via wait_pid and exits); boot points g_init_proc
//   at I via proc_test_set_init. boot rforks A; A rforks B (grandchild,
//   spins until released) and exits WITHOUT waiting for B → B reparents
//   to I (NOT kproc — the pre-2B-F3 target; this assert fails on the
//   reparent-to-kproc code). boot releases B (it exits → ZOMBIE child of
//   I) and releases I, which reaps B — proving an adopted orphan is
//   reaped by init rather than leaking as a permanent zombie. Counters
//   balance 3/3 (no Proc-table leak).
//
//   While g_init_proc points at I, ANY orphaning exit in the system
//   would reparent there — safe because the test phase runs serially
//   (no concurrent orphan producers; console_mgr is a kproc Thread, not
//   a Proc). I's own death auto-clears g_init_proc at the
//   proc_become_zombie_locked chokepoint; the explicit
//   proc_test_set_init(NULL) restore is belt.
//
//   boot's reaps use wait_pid_for(pid) so they never steal I's adoptee —
//   the same by-pid discipline joey's supervisor loop uses against its
//   tracked children.
// =============================================================================

static volatile u32 g_oti_init_go;        // boot sets → init_sim may reap
static volatile u32 g_oti_init_reaped;    // pid init_sim reaped (0 = none yet)
static volatile u32 g_oti_gc_pid;         // grandchild pid, published by A
static volatile u32 g_oti_gc_release;     // boot sets → grandchild exits

static void oti_init_sim_entry(void *arg) {
    (void)arg;
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_oti_init_go,
                                          __ATOMIC_ACQUIRE) != 0u);
    // Sole child by now is the adopted orphan (zombie or about to be:
    // its exits wakes our child_waiters since we became its parent).
    int st = -1;
    int r = wait_pid(&st);
    __atomic_store_n(&g_oti_init_reaped, (u32)(r > 0 ? r : 0),
                     __ATOMIC_RELEASE);
    exits("ok");
}

static void oti_grandchild_entry(void *arg) {
    (void)arg;
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_oti_gc_release,
                                          __ATOMIC_ACQUIRE) != 0u);
    exits("ok");
}

static void oti_parent_entry(void *arg) {
    (void)arg;
    int gc_pid = rfork(RFPROC, oti_grandchild_entry, NULL);
    if (gc_pid <= 0) extinction("test: orphan-to-init grandchild rfork failed");
    __atomic_store_n(&g_oti_gc_pid, (u32)gc_pid, __ATOMIC_RELEASE);
    // Exit with B alive → proc_reparent_children with non-empty children,
    // targeting the published init.
    exits("ok");
}

// OTI_CHECK (audit F2): both 2B-F3 tests publish a stand-in init via
// proc_test_set_init; a bare TEST_ASSERT early-return after that point would
// strand g_init_proc pointing at a never-reaping spinner, so later tests'
// orphans would adopt into it and fail spuriously. OTI_CHECK routes the
// post-publish checks through the fail: epilogue, which restores
// g_init_proc = NULL and releases the gate flags. (A failed run extincts at
// the test-phase gate regardless; this only protects the diagnostic quality of
// the remaining tests in that run.)
#define OTI_CHECK(cond, msg) \
    do { if (!(cond)) { test_fail(msg); goto fail; } } while (0)

// #134: the bounded wait for THESE tests. TEST_YIELD_UNTIL cannot be used here
// -- it fails via TEST_ASSERT, which RETURNS, and these two tests own an
// explicit `fail:` block that restores the test-init pointer and releases the
// gates so the helper thunks exit rather than spin. Returning past it would
// leave proc_test_set_init pointing at a Proc the test is about to drop. So the
// expiry routes through OTI_CHECK and lands on the same cleanup every other
// failure in these tests uses.
#define OTI_YIELD_UNTIL(cond)                                               \
    do {                                                                    \
        struct test_limit _oy_deadline = test_limit(TEST_YIELD_BUDGET_NS);          \
        bool _oy_spun = false, _oy_deep = false;                            \
        TEST_YIELD_BUMP(g_test_yield_calls);                                \
        while (!(cond)) {                                                   \
            if (_oy_spun) _oy_deep = true;                                  \
            _oy_spun = true;                                                \
            OTI_CHECK(test_limit_left(&_oy_deadline),                        \
                "OTI_YIELD_UNTIL budget exhausted waiting for: " #cond);    \
            sched();                                                        \
        }                                                                   \
        if (_oy_spun) TEST_YIELD_BUMP(g_test_yield_spun);                   \
        if (_oy_deep) TEST_YIELD_BUMP(g_test_yield_deep);                   \
    } while (0)

void test_proc_orphan_reparent_to_init(void) {
    u64 created_before   = proc_total_created();
    u64 destroyed_before = proc_total_destroyed();

    g_oti_init_go     = 0;
    g_oti_init_reaped = 0;
    g_oti_gc_pid      = 0;
    g_oti_gc_release  = 0;

    int init_pid = rfork(RFPROC, oti_init_sim_entry, NULL);
    TEST_ASSERT(init_pid > 0, "rfork init_sim failed");
    struct Proc *init_sim = proc_find_by_pid(init_pid);
    OTI_CHECK(init_sim != NULL, "init_sim Proc not found by pid");   // it runs: every check from here on is this one
    proc_test_set_init(init_sim);

    int parent_pid = rfork(RFPROC, oti_parent_entry, NULL);
    OTI_CHECK(parent_pid > 0, "rfork orphaning parent failed");

    int st = -1;
    int r = wait_pid_for(parent_pid, 0, &st);
    OTI_CHECK(r == parent_pid, "reap the orphaning parent by pid");
    OTI_CHECK(st == 0, "orphaning parent exit status");

    // A's ZOMBIE was observed through the proc_table_lock-held reap, so
    // its reparent (same critical section) is visible. B is still ALIVE
    // (spinning on g_oti_gc_release), so the pointer is stable: nothing
    // reaps it until init_sim does, and init_sim is gated on g_oti_init_go.
    u32 gc_pid = __atomic_load_n(&g_oti_gc_pid, __ATOMIC_ACQUIRE);
    OTI_CHECK(gc_pid != 0, "grandchild pid was not published");
    struct Proc *gc = proc_find_by_pid((int)gc_pid);
    OTI_CHECK(gc != NULL, "orphaned grandchild not found post-reparent");
    OTI_CHECK(gc->parent != kproc(),
        "orphan went to kproc despite a published init (pre-2B-F3 target)");
    OTI_CHECK(gc->parent == init_sim,
        "orphan reparented to g_init_proc (ARCH 7.9 step 6)");

    // Release B (exits → ZOMBIE child of init_sim), then let init_sim reap.
    __atomic_store_n(&g_oti_gc_release, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_oti_init_go, 1u, __ATOMIC_RELEASE);

    int ist = -1;
    int ir = wait_pid_for(init_pid, 0, &ist);
    OTI_CHECK(ir == init_pid, "reap init_sim by pid");
    OTI_CHECK(ist == 0, "init_sim exit status");
    OTI_CHECK(__atomic_load_n(&g_oti_init_reaped, __ATOMIC_ACQUIRE) == gc_pid,
        "init_sim reaped the adopted orphan (init reaps adoptees)");

    // init_sim's death auto-cleared g_init_proc (proc_become_zombie_locked
    // chokepoint); assert that, then restore explicitly as belt.
    OTI_CHECK(proc_init_proc() == NULL,
        "g_init_proc not auto-cleared at init death");
    proc_test_set_init(NULL);

    // 3 created (init_sim + A + B); 3 destroyed (A by boot, B by init_sim,
    // init_sim by boot) — adopted orphans do not leak the Proc table.
    TEST_ASSERT(proc_total_created()   - created_before   == 3,
        "orphan-to-init: proc_total_created mismatch");
    TEST_ASSERT(proc_total_destroyed() - destroyed_before == 3,
        "orphan-to-init: proc_total_destroyed mismatch (adopted-orphan LEAK?)");
    return;

fail:
    // Restore the adopter pointer (the load-bearing cleanup: later tests'
    // orphans must fall back to kproc, not a stranded stand-in) and release
    // the gates so the helpers exit rather than spin. Helper zombies may leak
    // until the failed run extincts at the test-phase gate.
    proc_test_set_init(NULL);
    __atomic_store_n(&g_oti_gc_release, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_oti_init_go, 1u, __ATOMIC_RELEASE);
}

// =============================================================================
// proc.orphan_reparent_zombie_to_init
//   The adopted-ALREADY-ZOMBIE leg of proc_reparent_children (the
//   `adopted_zombie` branch + its child_waiters wake), which
//   orphan_reparent_to_init does NOT exercise -- that test adopts the
//   grandchild while ALIVE, so the branch is never taken. Here B exits and
//   ZOMBIES *before* its parent A exits, so A's reparent moves a ZOMBIE to
//   init: the exact path that sets adopted_zombie and fires the adopted-zombie
//   wakeup, and that init must still be able to reap. boot makes the ordering
//   deterministic by polling B to ZOMBIE before releasing A -- no timing
//   dependence.
//
//   init is not BLOCKED in wait_pid at the instant of adoption, where the wakeup
//   is what releases it: that needs init to already hold an alive child. An ear
//   on init's child_waiters stands there instead. A's own exit wakes A's parent,
//   which is the boot thread's Proc and not init, so only the adoption is heard.
// =============================================================================

static volatile u32 g_otz_go;          // boot → init_sim may reap + exit
static volatile u32 g_otz_a_go;        // boot → A may exit (after B has zombied)
static volatile u32 g_otz_b_pid;       // grandchild pid, published by A
static volatile u32 g_otz_init_reaped; // pid init_sim reaped (0 = none)

static void otz_init_sim_entry(void *arg) {
    (void)arg;
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_otz_go,
                                          __ATOMIC_ACQUIRE) != 0u);
    int st = -1;
    int r = wait_pid(&st);   // walks children, finds the adopted ZOMBIE, reaps
    __atomic_store_n(&g_otz_init_reaped, (u32)(r > 0 ? r : 0),
                     __ATOMIC_RELEASE);
    exits("ok");
}

static void otz_grandchild_entry(void *arg) {
    (void)arg;
    exits("ok");             // zombie immediately; child of A, unreaped
}

static void otz_parent_entry(void *arg) {
    (void)arg;
    int b = rfork(RFPROC, otz_grandchild_entry, NULL);
    if (b <= 0) extinction("test: orphan-zombie-to-init grandchild rfork failed");
    __atomic_store_n(&g_otz_b_pid, (u32)b, __ATOMIC_RELEASE);
    // Block until boot has confirmed B is ZOMBIE, then exit → A reparents a
    // ZOMBIE child (adopted_zombie == true, deterministically).
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_otz_a_go,
                                          __ATOMIC_ACQUIRE) != 0u);
    exits("ok");
}

void test_proc_orphan_reparent_zombie_to_init(void) {
    u64 created_before   = proc_total_created();
    u64 destroyed_before = proc_total_destroyed();

    g_otz_go = 0; g_otz_a_go = 0; g_otz_b_pid = 0; g_otz_init_reaped = 0;

    int init_pid = rfork(RFPROC, otz_init_sim_entry, NULL);
    TEST_ASSERT(init_pid > 0, "rfork init_sim failed");
    struct Proc *init_sim = proc_find_by_pid(init_pid);
    OTI_CHECK(init_sim != NULL, "init_sim Proc not found by pid");   // it runs: every check from here on is this one
    proc_test_set_init(init_sim);

    int parent_pid = rfork(RFPROC, otz_parent_entry, NULL);
    OTI_CHECK(parent_pid > 0, "rfork orphaning parent failed");

    // Wait for A to publish B, then poll B to ZOMBIE so A's exit adopts a
    // ZOMBIE (the branch under test). B is a child of A and unreaped here, so
    // the pointer is stable until init_sim reaps it at the very end.
    u32 b_pid = 0;
    OTI_YIELD_UNTIL((b_pid = __atomic_load_n(&g_otz_b_pid,
                                             __ATOMIC_ACQUIRE)) != 0u);
    struct Proc *b = proc_find_by_pid((int)b_pid);
    OTI_CHECK(b != NULL, "grandchild B not found");
    OTI_YIELD_UNTIL(__atomic_load_n(&b->state, __ATOMIC_ACQUIRE)
                        == PROC_STATE_ZOMBIE);

    // B is ZOMBIE; release A. A exits → proc_reparent_children moves the
    // ZOMBIE B to init_sim (the adopted_zombie path).
    struct test_ear ear;
    test_ear_on(&ear, &init_sim->child_waiters);
    __atomic_store_n(&g_otz_a_go, 1u, __ATOMIC_RELEASE);

    int st = -1;
    int r = wait_pid_for(parent_pid, 0, &st);
    // The walk of the list comes after the hold that made A a zombie.
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&ear.pw.ready, __ATOMIC_ACQUIRE));
    const bool told = test_ear_off(&ear);
    OTI_CHECK(r == parent_pid, "reap the orphaning parent by pid");
    OTI_CHECK(told, "the adoption of a zombie told init's waiters");

    // B is now a ZOMBIE child of init_sim, still unreaped (init_sim gated).
    OTI_CHECK(b->parent == init_sim,
        "already-zombie orphan reparented to g_init_proc (adopted_zombie leg)");
    OTI_CHECK((int)__atomic_load_n(&b->state, __ATOMIC_ACQUIRE)
        == (int)PROC_STATE_ZOMBIE, "adopted orphan still ZOMBIE pre-init-reap");

    // Release init_sim; it reaps the adopted zombie and exits.
    __atomic_store_n(&g_otz_go, 1u, __ATOMIC_RELEASE);

    int ist = -1;
    int ir = wait_pid_for(init_pid, 0, &ist);
    OTI_CHECK(ir == init_pid, "reap init_sim by pid");
    OTI_CHECK(__atomic_load_n(&g_otz_init_reaped, __ATOMIC_ACQUIRE) == b_pid,
        "init_sim reaped the adopted ZOMBIE orphan");

    OTI_CHECK(proc_init_proc() == NULL,
        "g_init_proc not auto-cleared at init death");
    proc_test_set_init(NULL);

    // 3 created (init_sim + A + B); 3 destroyed (A by boot, B by init_sim,
    // init_sim by boot) — adopted ZOMBIE orphans do not leak the Proc table.
    TEST_ASSERT(proc_total_created()   - created_before   == 3,
        "orphan-zombie-to-init: proc_total_created mismatch");
    TEST_ASSERT(proc_total_destroyed() - destroyed_before == 3,
        "orphan-zombie-to-init: proc_total_destroyed mismatch (LEAK?)");
    return;

fail:
    // Same cleanup as the alive-adoption test: restore the adopter pointer and
    // release the gates so the helpers exit rather than spin.
    proc_test_set_init(NULL);
    __atomic_store_n(&g_otz_a_go, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_otz_go, 1u, __ATOMIC_RELEASE);
}

#undef OTI_CHECK

// proc.cascading_rfork_stress
//   100 iterations of the cascading_rfork_wait_smoke pattern.
//
// At 100 iterations × 3 levels of lineage × 4 vCPUs work-stealing, the
// odds of hitting the F75 race window (parent in proc_reparent_children
// while child reads p->parent) are non-zero across the run. Without
// the proc-table lock, this test would historically have produced
// occasional UAF panics ("wakeup: corrupted waiter" or "extinction"
// from a freed Rendez). With the lock landed at P3-A, the stress
// completes with all counters balanced — a regression check that any
// future change that omits the lock from a lineage mutator will fail.
//
// Bounded at 100 (not 1000) to keep boot time under the 500 ms budget;
// the cascading path is expensive (3-level wait_pid chains).
void test_proc_cascading_rfork_stress(void) {
    enum { ITERS = 100 };

    u64 created_before     = proc_total_created();
    u64 destroyed_before   = proc_total_destroyed();
    u64 t_created_before   = thread_total_created();
    u64 t_destroyed_before = thread_total_destroyed();

    g_grandchild_ran         = 0;
    g_grandchild_status_seen = 0;

    for (int i = 0; i < ITERS; i++) {
        int child_pid = rfork(RFPROC, child_entry_with_grandchild_wait, NULL);
        TEST_ASSERT(child_pid > 0, "rfork failed mid-stress");
        int child_status = -1;
        int reaped = wait_pid(&child_status);
        TEST_ASSERT(reaped == child_pid,
            "wait_pid returned wrong pid mid-stress");
        TEST_EXPECT_EQ(child_status, 0,
            "child status not 0 mid-stress");
    }

    u32 gc_ran    = __atomic_load_n(&g_grandchild_ran, __ATOMIC_RELAXED);
    u32 gc_status = __atomic_load_n(&g_grandchild_status_seen, __ATOMIC_RELAXED);
    TEST_EXPECT_EQ(gc_ran, (u32)ITERS,
        "grandchild run count mismatch (some iteration's grandchild didn't run)");
    TEST_EXPECT_EQ(gc_status, (u32)ITERS,
        "grandchild status observation count mismatch");

    // Per iteration: 2 procs + 2 threads created/destroyed.
    TEST_ASSERT(proc_total_created()     - created_before     == 2 * ITERS,
        "cascading-stress: proc_total_created mismatch");
    TEST_ASSERT(proc_total_destroyed()   - destroyed_before   == 2 * ITERS,
        "cascading-stress: proc_total_destroyed mismatch (leak?)");
    TEST_ASSERT(thread_total_created()   - t_created_before   == 2 * ITERS,
        "cascading-stress: thread_total_created mismatch");
    TEST_ASSERT(thread_total_destroyed() - t_destroyed_before == 2 * ITERS,
        "cascading-stress: thread_total_destroyed mismatch (leak?)");
}

// =============================================================================
// P5-hostowner-a: console attachment.
// =============================================================================

// rfork'd child entry: record whether this child inherited console-
// attachment. It must NOT — PROC_FLAG_CONSOLE_ATTACHED is conferred
// only by an explicit proc_mark_console_attached, never by rfork
// (specs/corvus.tla: console_attached grows solely via MarkConsole-
// Attached).
static void console_attach_child_entry(void *arg) {
    (void)arg;
    struct Thread *t = current_thread();
    struct Proc *self = t ? t->proc : NULL;
    g_console_child_attached = proc_is_console_attached(self) ? 1u : 0u;
    exits("ok");
}

// rfork'd intermediate entry: mark SELF console-attached, then rfork a
// grandchild. The grandchild (console_attach_child_entry) must NOT
// inherit the bit — proving rfork never propagates console-attachment
// even from a parent that genuinely holds it. A buggy rfork_internal
// that copied parent->proc_flags would fail this case (the kproc-rooted
// case alone would not: kproc is un-attached, so a buggy copy of 0
// still yields 0).
static void console_attach_parent_entry(void *arg) {
    (void)arg;
    struct Thread *t = current_thread();
    struct Proc *self = t ? t->proc : NULL;
    if (!self) extinction("test: console parent has no proc");
    proc_mark_console_attached(self);
    g_console_parent_attached = proc_is_console_attached(self) ? 1u : 0u;

    int gc_pid = rfork(RFPROC, console_attach_child_entry, NULL);
    if (gc_pid <= 0) extinction("test: console grandchild rfork failed");
    int gc_status = -1;
    int reaped = wait_pid(&gc_status);
    if (reaped != gc_pid)
        extinction("test: console parent wait_pid returned wrong pid");
    exits("ok");
}

// proc.console_attached_smoke
//   Verifies the P5-hostowner-a console-attachment mechanism:
//     * proc_is_console_attached(NULL) is false (fail-closed).
//     * A fresh Proc is not console-attached.
//     * proc_mark_console_attached sets the bit; it is idempotent.
//     * A rfork'd child does NOT inherit the bit.
void test_proc_console_attached_smoke(void) {
    // Fail-closed: NULL reads as not-attached.
    TEST_ASSERT(!proc_is_console_attached(NULL),
        "proc_is_console_attached(NULL) must be false (fail-closed)");

    // A fresh Proc is unattached; the mark sets it; the mark is a
    // one-way set — idempotent, never cleared.
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_ASSERT(!proc_is_console_attached(p),
        "a fresh Proc must not be console-attached");
    proc_mark_console_attached(p);
    TEST_ASSERT(proc_is_console_attached(p),
        "proc_mark_console_attached must set the console bit");
    proc_mark_console_attached(p);
    TEST_ASSERT(proc_is_console_attached(p),
        "proc_mark_console_attached must be idempotent (one-way set)");
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    // rfork must NOT propagate the console bit. The child of the
    // current (kproc-context) thread starts un-attached — pinning the
    // spec rule that console_attached grows only via an explicit
    // MarkConsoleAttached, so a future remote-login chain cannot
    // inherit the local-console trust anchor.
    g_console_child_attached = 0xFFu;
    int child_pid = rfork(RFPROC, console_attach_child_entry, NULL);
    TEST_ASSERT(child_pid > 0, "rfork failed");
    int status = -1;
    int reaped = wait_pid(&status);
    TEST_EXPECT_EQ(reaped, child_pid, "wait_pid returned wrong pid");
    TEST_EXPECT_EQ(status, 0, "console-attach child should exit clean");
    TEST_EXPECT_EQ(g_console_child_attached, 0u,
        "a rfork'd child must NOT inherit console-attachment");

    // Non-propagation from a CONSOLE-ATTACHED parent. An intermediate
    // Proc marks ITSELF console-attached, then rforks a grandchild; the
    // grandchild must start un-attached. This is the case that fails
    // against a buggy rfork_internal copying parent->proc_flags — the
    // kproc-rooted case above would not (kproc is un-attached).
    g_console_parent_attached = 0xFFu;
    g_console_child_attached  = 0xFFu;
    int parent_pid = rfork(RFPROC, console_attach_parent_entry, NULL);
    TEST_ASSERT(parent_pid > 0, "rfork (console-attached parent) failed");
    int pstatus = -1;
    int preaped = wait_pid(&pstatus);
    TEST_EXPECT_EQ(preaped, parent_pid,
        "wait_pid returned wrong pid (console parent)");
    TEST_EXPECT_EQ(pstatus, 0, "console-attached parent should exit clean");
    TEST_EXPECT_EQ(g_console_parent_attached, 1u,
        "the intermediate parent must be console-attached after self-mark");
    TEST_EXPECT_EQ(g_console_child_attached, 0u,
        "a grandchild of a console-attached parent must NOT inherit the bit");
}

// =============================================================================
// SYS_EXIT_GROUP / cross-thread shootdown (ARCH §7.9.1, invariant I-24).
// =============================================================================

// proc.group_terminate_smoke
//   Kernel-side contract for proc_group_terminate + el0_return_die_check. The
//   FULL cascade (every peer Thread self-exits at its EL0-return die-check; the
//   last out reaps the Proc) is a userspace-EL0 behavior proven by the
//   stratumd-shutdown E2E (the test.sh de-flake) -- a kernel rfork child runs
//   in the kernel and never hits an EL0-return tail, so it can't exercise that
//   path here. This pins what IS unit-testable:
//     * a NULL Proc is a safe no-op (fail-safe);
//     * group_exit_msg is set-once (CAS; the first caller's msg wins, so the
//       last-Thread-out ZOMBIE status is the first-declared one);
//     * el0_return_die_check no-ops (RETURNS) on a Proc not group-terminating;
//     * terminating one Proc does not flag another (isolation).
void test_proc_group_terminate_smoke(void) {
    // Fail-safe: a NULL Proc is a quiet no-op -- it returns at the magic check
    // BEFORE the p->threads walk, so it needs no g_proc_table_lock.
    proc_group_terminate(NULL, NOTE_SIG_KILL, "fail");

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_ASSERT(p->group_exit_msg == NULL,
        "a fresh Proc must not be group-terminating (KP_ZERO -> NULL)");

    // First group-terminate publishes the msg. Also exercises the empty p->threads
    // cascade walk + smp_resched_others -- safe no-ops here (no peers).
    // #811: proc_group_terminate's contract requires g_proc_table_lock held
    // (the cascade walks p->threads, which races thread_free). p has no threads
    // so the walk is empty, but hold the lock so the test models the contract.
    {
        irq_state_t s = proc_table_lock_acquire();
        proc_group_terminate(p, NOTE_SIG_KILL, "fail");
        proc_table_lock_release(s);
    }
    TEST_ASSERT(p->group_exit_msg != NULL,
        "proc_group_terminate must publish group_exit_msg");
    TEST_EXPECT_EQ((int)p->group_exit_msg[0], (int)'f',
        "group_exit_msg must be the first caller's msg (\"fail\")");

    // Set-once (CAS): a racing second group-terminate does NOT overwrite the
    // first msg -- the last-Thread-out ZOMBIE status stays the first-declared.
    const char *first = p->group_exit_msg;
    {
        irq_state_t s = proc_table_lock_acquire();
        proc_group_terminate(p, 0, "ok");
        proc_table_lock_release(s);
    }
    TEST_ASSERT(p->group_exit_msg == first,
        "proc_group_terminate is set-once (first msg wins; CAS idempotent)");

    // Isolation + el0_return_die_check no-op: the test thread's own Proc is
    // NOT group-terminating, so el0_return_die_check must RETURN here (it must
    // not self-exit the test thread). Asserting the Proc is un-flagged first
    // guards the call from accidentally terminating the harness.
    struct Thread *t = current_thread();
    struct Proc *self = t ? t->proc : NULL;
    TEST_ASSERT(self != NULL && self->group_exit_msg == NULL,
        "terminating p must not flag the test thread's Proc (isolation)");
    // MASKED, because that is the state the function's real callers provide.
    // el0_return_die_check runs on the approach to KERNEL_EXIT, which installs
    // ELR/SPSR and erets under an INHERITED mask (#713); every real call site
    // -- .Lel0_return (both lower-EL vectors), both trampolines -- arrives
    // masked. This test drives it from the boot kthread, which runs UNMASKED,
    // so without this the call happens in a state no shipping path produces.
    //
    // Found by ARCH 8.12's new ASSERT_IRQS_MASKED on its first boot: the
    // assert fired here, in a test, before any interrupt-model change had
    // landed. That is the instrument working -- the tree had no assertion on
    // interrupt state at all until then, so a call in the wrong state was
    // simply invisible.
    {
        irq_state_t s = spin_lock_irqsave(NULL);   // mask-only; no preempt_count
        el0_return_die_check();   // must return -- self is not group-terminating
        spin_unlock_irqrestore(NULL, s);
    }

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// =============================================================================
// P5-corvus-srv: per-Proc identity tag (`stripes`).
// =============================================================================

// rfork'd child entry: record this child's own `stripes` tag. It must
// be non-zero AND differ from the parent's — proc_alloc mints a fresh
// tag for every Proc, so an rfork child's stripes is never the
// parent's (CORVUS-DESIGN.md §6.3; specs/corvus.tla: a Proc's identity
// is per-Proc distinct, never inherited).
static void stripes_child_entry(void *arg) {
    (void)arg;
    struct Thread *t = current_thread();
    struct Proc *self = t ? t->proc : NULL;
    __atomic_store_n(&g_stripes_child, proc_stripes(self), __ATOMIC_RELAXED);
    exits("ok");
}

// Real process table / incarnation lookup; synthetic Procs are unscheduled.
// Changing the image pointer below isolates the refund predicate, not a claim
// of the future private-ring exec integration. Restore it before proc_free.
static const char *sqpoll_ticket_fixture(void) {
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    if (!p || !q) {
        if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }
        if (q) { q->state = PROC_STATE_ZOMBIE; proc_free(q); }
        return "ticket fixture allocation";
    }
    struct ProcSqpollTicket t = {0}, u = {0};
    struct AddrSpace *original = p->as;
    const char *error = NULL;
#define TICKET_CHECK(cond, msg) do { if (!(cond)) { error = msg; goto done; } } while (0)
    p->principal_id = 1000;
    p->thread_budget = 2;
    p->live_threads = 1;
    proc_test_link(p); proc_test_link(q);
    TICKET_CHECK(!proc_sqpoll_ticket_charge(p->stripes, q->as, &t), "ticket wrong image");
    TICKET_CHECK(proc_sqpoll_ticket_charge(p->stripes, original, &t), "ticket admission");
    TICKET_CHECK(!proc_sqpoll_ticket_charge(p->stripes, original, &u), "ticket cap");
    p->live_threads = 0;
    TICKET_CHECK(!proc_sqpoll_ticket_charge(p->stripes, original, &t), "ticket occupied");
    TICKET_CHECK(proc_sqpoll_ticket_charge(p->stripes, original, &u), "ticket second");
    proc_test_unlink(p); p->as = q->as; proc_test_link(p);
    proc_sqpoll_ticket_release(&t);
    TICKET_CHECK(p->loom_sqpoll_count == 1 && !t.stripes, "ticket refund across image change");
    proc_sqpoll_ticket_release(&t);
    TICKET_CHECK(p->loom_sqpoll_count == 1, "ticket duplicate refund");
    proc_test_unlink(p); p->as = original; proc_test_link(p);
    // The second ticket survives actual descriptor destruction. No pointer to
    // that descriptor is retained by the ticket or dereferenced by release.
    proc_test_unlink(p); p->state = PROC_STATE_ZOMBIE; proc_free(p); p = NULL;
    proc_sqpoll_ticket_release(&u);
    TICKET_CHECK(!u.stripes && !q->loom_sqpoll_count, "ticket release after reap");
done:
    proc_sqpoll_ticket_release(&t); proc_sqpoll_ticket_release(&u);
    if (p) { proc_test_unlink(p); p->as = original; p->live_threads = 0; p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    proc_test_unlink(q); q->state = PROC_STATE_ZOMBIE; proc_free(q);
#undef TICKET_CHECK
    return error;
}

// proc.stripes_smoke
//   Verifies the P5-corvus-srv per-Proc identity tag:
//     * proc_stripes(NULL) is 0 — the fail-closed sentinel.
//     * kproc carries a non-zero tag.
//     * proc_alloc mints a fresh, non-zero, mutually-distinct tag per
//       Proc, none aliasing kproc's.
//     * an rfork'd child's tag is non-zero and differs from its
//       parent's — the tag is minted, never inherited.
void test_proc_stripes_smoke(void) {
    const char *ticket_error = sqpoll_ticket_fixture();
    TEST_ASSERT(ticket_error == NULL, ticket_error);
    // Fail-closed: a NULL Proc reads as stripes 0.
    TEST_EXPECT_EQ(proc_stripes(NULL), (u64)0,
        "proc_stripes(NULL) must be 0 (fail-closed sentinel)");

    // kproc carries a real, non-zero tag (0 is reserved).
    u64 kp = proc_stripes(kproc());
    TEST_ASSERT(kp != 0, "kproc must carry a non-zero stripes tag");

    // proc_alloc mints fresh, non-zero, mutually-distinct tags.
    struct Proc *a = proc_alloc();
    TEST_ASSERT(a != NULL, "proc_alloc(a) returned NULL");
    struct Proc *b = proc_alloc();
    TEST_ASSERT(b != NULL, "proc_alloc(b) returned NULL");
    u64 sa = proc_stripes(a);
    u64 sb = proc_stripes(b);
    TEST_ASSERT(sa != 0, "Proc a must carry a non-zero stripes tag");
    TEST_ASSERT(sb != 0, "Proc b must carry a non-zero stripes tag");
    TEST_ASSERT(sa != sb, "distinct Procs must carry distinct stripes tags");
    TEST_ASSERT(sa != kp && sb != kp,
        "a proc_alloc'd Proc must not alias kproc's stripes tag");
    a->state = PROC_STATE_ZOMBIE;
    proc_free(a);
    b->state = PROC_STATE_ZOMBIE;
    proc_free(b);

    // An rfork'd child gets a minted tag, NOT the parent's. The parent
    // is the current (kproc-context) thread; the child's recorded tag
    // must differ from kproc's. The counter is monotonic and the child
    // is created after kproc, so a buggy rfork that copied
    // parent->stripes would yield exactly kp — caught here.
    __atomic_store_n(&g_stripes_child, 0, __ATOMIC_RELAXED);
    int child_pid = rfork(RFPROC, stripes_child_entry, NULL);
    TEST_ASSERT(child_pid > 0, "rfork failed");
    int status = -1;
    int reaped = wait_pid(&status);
    TEST_EXPECT_EQ(reaped, child_pid, "wait_pid returned wrong pid");
    TEST_EXPECT_EQ(status, 0, "stripes child should exit clean");
    u64 child_stripes = __atomic_load_n(&g_stripes_child, __ATOMIC_RELAXED);
    TEST_ASSERT(child_stripes != 0,
        "an rfork'd child must carry a non-zero stripes tag");
    TEST_ASSERT(child_stripes != kp,
        "an rfork'd child's stripes must differ from the parent's "
        "(minted fresh, never inherited)");
}

// =============================================================================
// A-4a legate scope teardown (I-25). Synthetic Procs spliced into the table
// with a chosen legate_scope_id; the teardown walk must group-terminate (set
// group_exit_msg) exactly the matching members, sparing non-members, the
// `except` Proc (the legate root on its own exit), and kproc. Synthetic Procs
// have no running thread, so flagging them is inert -- the flag is the
// unit-testable observable (the death step is the already-tested #809/#811
// EL0-die-check path).
// =============================================================================

static struct Proc *legate_make_linked(u32 scope) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->legate_scope_id = scope;
    proc_test_link(p);
    return p;
}

static void legate_drop_linked(struct Proc *p) {
    if (!p) return;
    proc_test_unlink(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

void test_proc_legate_scope_teardown(void) {
    // A,B share scope 0xA; C is in a different scope 0xB (the control).
    struct Proc *a = legate_make_linked(0xAu);
    struct Proc *b = legate_make_linked(0xAu);
    struct Proc *c = legate_make_linked(0xBu);
    TEST_ASSERT(a && b && c, "alloc + link synthetic Procs");

    proc_test_legate_teardown(0xAu, NULL);

    TEST_ASSERT(a->group_exit_msg != NULL, "scope-0xA member A flagged");
    TEST_ASSERT(b->group_exit_msg != NULL, "scope-0xA member B flagged");
    TEST_EXPECT_EQ(c->group_exit_msg, (const char *)NULL,
        "scope-0xB member C NOT flagged (different scope)");
    TEST_EXPECT_EQ(kproc()->group_exit_msg, (const char *)NULL,
        "kproc NEVER flagged by a legate teardown");

    legate_drop_linked(a);
    legate_drop_linked(b);
    legate_drop_linked(c);
}

void test_proc_legate_teardown_except_and_zero(void) {
    // `except`: the legate root (trigger 1) is spared; the other member dies.
    struct Proc *root = legate_make_linked(0xCu);
    struct Proc *mem  = legate_make_linked(0xCu);
    TEST_ASSERT(root && mem, "alloc + link");

    proc_test_legate_teardown(0xCu, root);   // except = root
    TEST_EXPECT_EQ(root->group_exit_msg, (const char *)NULL,
        "the except (root) Proc is NOT flagged");
    TEST_ASSERT(mem->group_exit_msg != NULL, "the other scope member IS flagged");

    legate_drop_linked(root);
    legate_drop_linked(mem);

    // scope_id == 0 is the not-a-legate sentinel: a teardown for scope 0 (or
    // against a normal scope-0 Proc) must be a TOTAL no-op -- never nuke every
    // ordinary Proc. This guards the catastrophic mis-call.
    struct Proc *normal = legate_make_linked(0u);   // scope_id 0 == normal Proc
    TEST_ASSERT(normal != NULL, "alloc + link normal Proc");

    proc_test_legate_teardown(0u, NULL);            // scope 0 -> no-op
    TEST_EXPECT_EQ(normal->group_exit_msg, (const char *)NULL,
        "scope-0 teardown does NOT flag a normal Proc");
    TEST_EXPECT_EQ(kproc()->group_exit_msg, (const char *)NULL,
        "scope-0 teardown does NOT flag kproc");

    proc_test_legate_teardown(0xDEADu, NULL);       // no member has this scope
    TEST_EXPECT_EQ(normal->group_exit_msg, (const char *)NULL,
        "teardown of an unmatched scope flags nobody");

    legate_drop_linked(normal);
}

// A-4a audit F1 regression: the legate-root scope teardown fires from the SHARED
// zombie chokepoint (proc_become_zombie_locked -> proc_legate_teardown_if_root),
// so a root that dies via a kill / group-terminate path -- not only via exits()
// -- still sweeps its scope. And the GUARD: only a Proc carrying
// PROC_FLAG_LEGATE_ROOT triggers the sweep, so a dying scope MEMBER (scope_id
// set, no ROOT flag) must NOT tear down the whole group. proc_legate_teardown_-
// if_root requires the caller hold g_proc_table_lock (it uses the LOCKED walk),
// mirroring its production call site inside proc_become_zombie_locked.
void test_proc_legate_teardown_from_zombie_chokepoint(void) {
    struct Proc *root = legate_make_linked(0x5Eu);
    struct Proc *mem  = legate_make_linked(0x5Eu);
    TEST_ASSERT(root && mem, "alloc + link root + member (scope 0x5E)");

    // (a) A non-ROOT Proc at the chokepoint is a no-op: a dying MEMBER does not
    //     sweep its scope (pre-F1, the teardown lived only in exits(); the guard
    //     here is what keeps a member death from nuking the group).
    irq_state_t s = proc_table_lock_acquire();
    proc_legate_teardown_if_root(mem);            // mem carries scope but no ROOT flag
    proc_table_lock_release(s);
    TEST_EXPECT_EQ(root->group_exit_msg, (const char *)NULL,
        "a non-root member at the chokepoint does NOT flag the scope");
    TEST_EXPECT_EQ(mem->group_exit_msg, (const char *)NULL,
        "a non-root member at the chokepoint does NOT flag itself");

    // (b) The ROOT at the chokepoint sweeps the scope (member flagged), sparing
    //     itself (except = the dying root, which the zombie transition handles).
    __atomic_fetch_or(&root->proc_flags, PROC_FLAG_LEGATE_ROOT, __ATOMIC_RELEASE);
    s = proc_table_lock_acquire();
    proc_legate_teardown_if_root(root);
    proc_table_lock_release(s);
    TEST_ASSERT(mem->group_exit_msg != NULL,
        "the legate root at the chokepoint flags the scope member");
    TEST_EXPECT_EQ(root->group_exit_msg, (const char *)NULL,
        "the legate root spares itself (except = p)");

    legate_drop_linked(root);
    legate_drop_linked(mem);
}

// =============================================================================
// U-7-pre: SYS_WAIT_PID v2 — wait_pid_for (pid filter + WAIT_WNOHANG)
// =============================================================================
//
// wait_pid_for generalizes wait_pid: select a specific child (want_pid > 0)
// and/or poll without blocking (WAIT_WNOHANG). These tests prosecute the
// selection logic + the WNOHANG sentinel; the teardown path is shared with
// wait_pid and exercised by the rfork/exits tests above.

static volatile u32 g_wpf_release;   // parent sets → the spinner child exits

static void wpf_spinner_thunk(void *arg) {
    (void)arg;
    // Stay alive until the parent releases us, yielding cooperatively so we
    // never starve a peer on an oversubscribed CPU set. This keeps the child
    // reliably ALIVE (not a zombie) at the parent's WNOHANG poll.
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_wpf_release,
                                          __ATOMIC_ACQUIRE) != 0u);
    exits("ok");
}

static void wpf_exiter_thunk(void *arg) {
    (void)arg;
    exits("ok");                     // exits immediately → becomes a zombie
}

// A want_pid that is not a child returns -1 immediately under BOTH blocking
// and WNOHANG modes — it must NOT block waiting for a child that can never
// appear (the `!any_match → -1` path).
void test_proc_wait_pid_for_no_match(void) {
    int st = -42;
    int r1 = wait_pid_for(0x7ffffff0, 0, &st);
    TEST_EXPECT_EQ(r1, -1, "wait_pid_for(absent pid, blocking) returns -1 (no block)");
    int r2 = wait_pid_for(0x7ffffff0, WAIT_WNOHANG, &st);
    TEST_EXPECT_EQ(r2, -1, "wait_pid_for(absent pid, WNOHANG) returns -1");
}

// WAIT_WNOHANG reports a live-but-not-yet-zombie child as 0 (not ready),
// then a blocking wait_pid_for reaps it once released.
void test_proc_wait_pid_for_wnohang_alive_then_reap(void) {
    __atomic_store_n(&g_wpf_release, 0u, __ATOMIC_RELEASE);
    int pid = rfork(RFPROC, wpf_spinner_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork spinner failed");

    int st = -42;
    int r = wait_pid_for(pid, WAIT_WNOHANG, &st);
    TEST_EXPECT_EQ(r, 0, "WNOHANG on a live child returns 0 (not ready)");

    __atomic_store_n(&g_wpf_release, 1u, __ATOMIC_RELEASE);   // let it exit
    int reaped = wait_pid_for(pid, 0, &st);
    TEST_EXPECT_EQ(reaped, pid, "blocking wait_pid_for reaps the released child");
    TEST_EXPECT_EQ(st, 0, "spinner exit status");
}

// The pid filter selects the named child even when ANOTHER child is a ready
// zombie: WNOHANG on the live spinner returns 0 (it IGNORES the exited
// child's zombie), then each child is reaped by its own pid. A reap-any bug
// would return exit_pid from the WNOHANG poll once the exiter zombies — the
// SMP gate amplifies that window.
void test_proc_wait_pid_for_selects_target(void) {
    __atomic_store_n(&g_wpf_release, 0u, __ATOMIC_RELEASE);
    int spin_pid = rfork(RFPROC, wpf_spinner_thunk, NULL);
    TEST_ASSERT(spin_pid > 0, "rfork spinner failed");
    int exit_pid = rfork(RFPROC, wpf_exiter_thunk, NULL);
    TEST_ASSERT(exit_pid > 0, "rfork exiter failed");

    // Drive until the exiter is a ready zombie (its own WNOHANG poll reaps it).
    // Each iteration polls the SPINNER with WNOHANG *first* and asserts 0 —
    // with NO sched() between the two polls. So on the final iteration (the one
    // where the exiter poll reaps it, proving it was a present zombie) the
    // spinner poll ran with that zombie present: a reap-any-WNOHANG bug would
    // return exit_pid there; a correct pid filter returns 0. This makes the
    // "ignore a present zombie" case DETERMINISTIC (audit F4), not best-effort.
    int st = -42;
    int reaped_exit;
    for (;;) {
        int r_spin = wait_pid_for(spin_pid, WAIT_WNOHANG, &st);
        TEST_EXPECT_EQ(r_spin, 0, "WNOHANG selects the live spinner, never the exiter zombie");
        reaped_exit = wait_pid_for(exit_pid, WAIT_WNOHANG, &st);
        if (reaped_exit == exit_pid) break;     // exiter was a zombie this iter → reaped
        TEST_EXPECT_EQ(reaped_exit, 0, "exiter WNOHANG is 0 (alive) or its pid (reaped)");
        sched();                                 // let the exiter make progress to exits()
    }
    TEST_EXPECT_EQ(st, 0, "exiter status");

    __atomic_store_n(&g_wpf_release, 1u, __ATOMIC_RELEASE);
    int reaped_spin = wait_pid_for(spin_pid, 0, &st);
    TEST_EXPECT_EQ(reaped_spin, spin_pid, "reap the spinner by its own pid");
    TEST_EXPECT_EQ(st, 0, "spinner status");
}

// =============================================================================
// #94: the kproc-adopts-an-orphan-ZOMBIE shape, which is the BOOT's shape.
//
// proc.wait_pid_for_skips_adopted_orphan_zombie
//   selects_target above proves the pid filter against two DIRECT children.
//   This builds the arrangement kernel/joey.c actually faces: a target (T,
//   standing in for joey) whose own child (G, standing in for a daemon) is
//   ALREADY a zombie when T exits. G re-parents to kproc -- with no published
//   init, the boot's fallback adopter -- and proc_reparent_children splices it
//   onto the FRONT of kproc->children, i.e. AHEAD of T. wait_pid's scan breaks
//   on the first ZOMBIE it meets, so a reap-any here returns G, not T: the
//   pre-#94 boot lost joey's exit status to an orphan's.
//
//   The two children carry DIFFERENT statuses (T -> 1, G -> 0) so the pid and
//   the status each discriminate independently. Non-vacuity rests on G really
//   being a reapable zombie during the wait, which T establishes itself: it
//   polls G's Proc state and publishes the observation BEFORE exiting, so the
//   flag asserted below describes the state the wait ran against, not a race
//   that resolved afterwards. (Revert-probe: swap the wait_pid_for below for
//   wait_pid and this must FAIL.)
// =============================================================================

static volatile u32 g_wao_gc_pid;         // grandchild pid, published by T
static volatile u32 g_wao_gc_was_zombie;  // T observed G as ZOMBIE before exiting

static void wao_orphan_entry(void *arg) {
    (void)arg;
    exits("ok");                          // status 0 -- the decoy's signature
}

static void wao_target_entry(void *arg) {
    (void)arg;
    int gc = rfork(RFPROC, wao_orphan_entry, NULL);
    if (gc <= 0) extinction("test: #94 orphan rfork failed");
    __atomic_store_n(&g_wao_gc_pid, (u32)gc, __ATOMIC_RELEASE);

    // Wait for the REAL condition (G is a ZOMBIE), never a yield count -- a
    // yield-and-hope would leave G ALIVE on a slow schedule, which a reap-any
    // also skips, i.e. the test would pass vacuously. Bounded so a G that
    // never runs fails the flag assert below instead of hanging the boot.
    struct Proc *g = proc_find_by_pid(gc);
    if (g) {
        for (u32 i = 0; i < 1000000u; i++) {
            if (__atomic_load_n(&g->state, __ATOMIC_ACQUIRE) == PROC_STATE_ZOMBIE) {
                __atomic_store_n(&g_wao_gc_was_zombie, 1u, __ATOMIC_RELEASE);
                break;
            }
            sched();
        }
    }
    exits("boom");                        // non-"ok" -> status 1
}

void test_proc_wait_pid_for_skips_adopted_orphan_zombie(void) {
    u64 created_before   = proc_total_created();
    u64 destroyed_before = proc_total_destroyed();

    g_wao_gc_pid        = 0;
    g_wao_gc_was_zombie = 0;

    int t_pid = rfork(RFPROC, wao_target_entry, NULL);
    TEST_ASSERT(t_pid > 0, "rfork the wait target failed");

    // THE assertion. Pre-#94 (wait_pid) this returns the orphan's pid + 0.
    int st = -42;
    int reaped = wait_pid_for(t_pid, 0, &st);
    TEST_EXPECT_EQ(reaped, t_pid,
        "wait_pid_for names the target, not the adopted orphan ahead of it");
    TEST_EXPECT_EQ(st, 1, "the target's OWN status survived (not the orphan's 0)");

    // The decoy was real, and was real DURING the wait: T published the
    // observation before it exited, so it precedes the wait's return.
    TEST_EXPECT_EQ(__atomic_load_n(&g_wao_gc_was_zombie, __ATOMIC_ACQUIRE), 1u,
        "the orphan was a ZOMBIE before the target exited (else vacuous)");

    u32 gc_pid = __atomic_load_n(&g_wao_gc_pid, __ATOMIC_ACQUIRE);
    TEST_ASSERT(gc_pid != 0, "orphan pid was not published");
    struct Proc *gc = proc_find_by_pid((int)gc_pid);
    TEST_ASSERT(gc != NULL, "orphan not found post-reparent (reaped by the wait?)");
    TEST_ASSERT(gc->parent == kproc(),
        "orphan adopted by kproc (the boot's fallback: no published init)");

    int gst = -42;
    int reaped_gc = wait_pid_for((int)gc_pid, 0, &gst);
    TEST_EXPECT_EQ(reaped_gc, (int)gc_pid, "reap the adopted orphan by its own pid");
    TEST_EXPECT_EQ(gst, 0, "the orphan's status, distinct from the target's");

    TEST_ASSERT(proc_total_created()   - created_before   == 2,
        "#94: proc_total_created mismatch");
    TEST_ASSERT(proc_total_destroyed() - destroyed_before == 2,
        "#94: proc_total_destroyed mismatch (LEAK?)");
}

// =============================================================================
// PTY-1e: the wait extension — pgrp selectors + WUNTRACED/WCONTINUED reports
// =============================================================================

static volatile u32 g_wpf_grouped;   // the group-minting spinner signals ready

static void wpf_group_spinner_thunk(void *arg) {
    (void)arg;
    // Mint our own process group (self-target; same session as kproc; not a
    // session leader), announce, then spin until released.
    struct Proc *self = current_thread()->proc;
    if (proc_setpgid(self, 0, 0) != 0) exits("setpgid failed");
    __atomic_store_n(&g_wpf_grouped, 1u, __ATOMIC_RELEASE);
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_wpf_release,
                                          __ATOMIC_ACQUIRE) != 0u);
    exits("ok");
}

static void wpf_failer_thunk(void *arg) {
    (void)arg;
    exits("boom");                   // non-"ok" -> exit_status 1
}

// The POSIX group selectors: want_pid == 0 matches a child in the CALLER's
// group; want_pid < -1 matches the named group; a group nobody occupies
// answers -1 (the ECHILD shape); a child that setpgid-minted its own group
// is reachable ONLY through its group's selector once it leaves ours.
void test_proc_wait_pid_for_pgrp_selectors(void) {
    __atomic_store_n(&g_wpf_release, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wpf_grouped, 0u, __ATOMIC_RELEASE);

    int plain_pid = rfork(RFPROC, wpf_spinner_thunk, NULL);
    TEST_ASSERT(plain_pid > 0, "rfork plain spinner failed");
    int grp_pid = rfork(RFPROC, wpf_group_spinner_thunk, NULL);
    TEST_ASSERT(grp_pid > 0, "rfork group spinner failed");
    // the child has minted its own group
    TEST_YIELD_UNTIL(__atomic_load_n(&g_wpf_grouped, __ATOMIC_ACQUIRE) != 0u);

    int st = -42;
    // want 0 = the caller's (kproc's) group: the plain spinner inherited
    // pgid 0 and is alive-matched (0 under WNOHANG, never -1).
    TEST_EXPECT_EQ(wait_pid_for(0, WAIT_WNOHANG, &st), 0,
        "want 0 matches an alive child in the caller's group");
    // The group child LEFT pgid 0; its own group matches it alive.
    TEST_EXPECT_EQ(wait_pid_for(-grp_pid, WAIT_WNOHANG, &st), 0,
        "want -G matches the alive child that minted group G");
    TEST_EXPECT_EQ(wait_pid_for(-9999, WAIT_WNOHANG, &st), -1,
        "an unoccupied group answers -1 (no matching child)");
    TEST_EXPECT_EQ(wait_pid_for(-9999, 0, &st), -1,
        "the blocking form does not block on an unoccupied group");

    __atomic_store_n(&g_wpf_release, 1u, __ATOMIC_RELEASE);
    TEST_EXPECT_EQ(wait_pid_for(-grp_pid, 0, &st), grp_pid,
        "the group selector reaps the released group child");
    TEST_EXPECT_EQ(st, 0, "group child status");
    TEST_EXPECT_EQ(wait_pid_for(plain_pid, 0, &st), plain_pid,
        "reap the plain spinner");
}

// Report-is-not-reap (R2-F6): a WAIT_UNTRACED/WAIT_CONTINUED wait REPORTS a
// latched ALIVE child (pid + packed status) without any teardown, consumes
// the latch exactly once, and a plain wait neither sees nor consumes a
// latch. The latches are set directly here (the PTY-1f stop/cont paths are
// the production setters); the packed-exited arm + raw compatibility use a
// real failing child.
void test_proc_wait_pid_for_report_not_reap(void) {
    struct Proc *c = proc_alloc();
    TEST_ASSERT(c != NULL, "proc_alloc");
    proc_test_link(c);
    int cpid = c->pid;
    int st = -42;

    // Stop report: pid + WAIT_STATUS_STOPPED; the child is NOT reaped
    // (still ALIVE + still matched: the second poll answers 0, where a
    // reaped child would answer -1 no-match).
    c->stop_report = NOTE_SIG_TSTP;
    TEST_EXPECT_EQ(wait_pid_for(cpid, WAIT_UNTRACED | WAIT_WNOHANG, &st),
        cpid, "the stop latch reports the child's pid");
    TEST_EXPECT_EQ(st, WAIT_STATUS_STOPPED, "packed stopped status");
    TEST_ASSERT(WAIT_IF_STOPPED(st) && !WAIT_IF_EXITED(st) &&
                !WAIT_IF_CONTINUED(st), "stopped decodes as stopped only");
    TEST_ASSERT(c->state == PROC_STATE_ALIVE, "the report did not reap");
    TEST_ASSERT(!c->stop_report, "the report consumed the latch");
    TEST_EXPECT_EQ(wait_pid_for(cpid, WAIT_UNTRACED | WAIT_WNOHANG, &st), 0,
        "a consumed latch reports nothing further");

    // A plain wait neither sees nor consumes a latch.
    c->stop_report = NOTE_SIG_TSTP;
    TEST_EXPECT_EQ(wait_pid_for(cpid, WAIT_WNOHANG, &st), 0,
        "a plain wait does not see the stop latch");
    TEST_ASSERT(c->stop_report,
        "a plain wait did not consume the latch");

    // Precedence: continue outranks stop; each consumed independently.
    c->cont_report_pending = true;
    TEST_EXPECT_EQ(wait_pid_for(cpid,
        WAIT_UNTRACED | WAIT_CONTINUED | WAIT_WNOHANG, &st), cpid,
        "both latched: the continue reports first");
    TEST_EXPECT_EQ(st, WAIT_STATUS_CONTINUED, "packed continued status");
    TEST_ASSERT(WAIT_IF_CONTINUED(st) && !WAIT_IF_STOPPED(st),
        "continued decodes as continued only");
    TEST_EXPECT_EQ(wait_pid_for(cpid,
        WAIT_UNTRACED | WAIT_CONTINUED | WAIT_WNOHANG, &st), cpid,
        "then the still-latched stop reports");
    TEST_EXPECT_EQ(st, WAIT_STATUS_STOPPED, "the second report is the stop");

    // The group selector composes with reports.
    c->stop_report = NOTE_SIG_TTIN;
    TEST_EXPECT_EQ(wait_pid_for(-(int)c->pgid,
        WAIT_UNTRACED | WAIT_WNOHANG, &st), cpid,
        "the pgrp selector reaches a latched child");
    TEST_EXPECT_EQ(st, 0x7f | (21 << 8), "a read from the background is reported as SIGTTIN");
    TEST_ASSERT(WAIT_IF_STOPPED(st) && WAIT_STOPSIG(st) == 21 && st != WAIT_STATUS_STOPPED,
        "and decodes as a stop, not as the suspend key's");

    // A dying child reports neither latch (DEBUG-FS-DESIGN 5g): it is not
    // stopped, and its zombie reports the death. The latches stay set, and the
    // same child with the death unpublished -- one variable away -- reports.
    c->stop_report = NOTE_SIG_TSTP;
    c->cont_report_pending = true;
    __atomic_store_n(&c->group_exit_msg, "killed", __ATOMIC_RELEASE);
    int  dying_r = wait_pid_for(cpid,
        WAIT_UNTRACED | WAIT_CONTINUED | WAIT_WNOHANG, &st);
    bool dying_left = c->stop_report && c->cont_report_pending;
    __atomic_store_n(&c->group_exit_msg, NULL, __ATOMIC_RELEASE);
    int  live_st = -42;
    int  live_r  = wait_pid_for(cpid,
        WAIT_UNTRACED | WAIT_CONTINUED | WAIT_WNOHANG, &live_st);
    c->stop_report = 0;
    legate_drop_linked(c);
    TEST_EXPECT_EQ(dying_r, 0,
        "a dying child reports neither its stop nor its continue");
    TEST_ASSERT(dying_left, "the dying child's latches were left, not consumed");
    TEST_EXPECT_EQ(live_r, cpid, "the same child alive reports its continue");
    TEST_EXPECT_EQ(live_st, WAIT_STATUS_CONTINUED,
        "the live child's first report is the continue");

    // Packed-exited vs raw: a failing child (exit_status 1) reads 0x100
    // under a PTY-1e flag and raw 1 without one.
    int f1 = rfork(RFPROC, wpf_failer_thunk, NULL);
    TEST_ASSERT(f1 > 0, "rfork failer 1");
    TEST_EXPECT_EQ(wait_pid_for(f1, WAIT_UNTRACED, &st), f1,
        "reap the failer under WAIT_UNTRACED");
    TEST_EXPECT_EQ(st, WAIT_STATUS_EXITED(1), "packed exited status (0x100)");
    TEST_ASSERT(WAIT_IF_EXITED(st) && WAIT_EXITSTATUS(st) == 1,
        "exited decodes: code 1");
    int f2 = rfork(RFPROC, wpf_failer_thunk, NULL);
    TEST_ASSERT(f2 > 0, "rfork failer 2");
    TEST_EXPECT_EQ(wait_pid_for(f2, 0, &st), f2, "reap the failer plainly");
    TEST_EXPECT_EQ(st, 1, "a plain wait keeps the raw exit status");
}

// PTY-4: SYS_WAIT_PID must ADMIT the WAIT_UNTRACED/WAIT_CONTINUED flags.
// PTY-1e added them to the wait_pid_for CORE (exercised by the tests above,
// which call the core directly) + the pgrp selectors -- but the SYSCALL
// HANDLER's accepted-flag mask still rejected any bit outside WAIT_WNOHANG,
// so a `waitpid(pid, WUNTRACED)` from EL0 returned a spurious -1 and the
// whole job-control stop/continue-report path was unreachable from userspace
// (the PTY-4 shell's fg wait). This drives syscall_dispatch (the EL0 entry
// path the direct-core tests bypass) and fails on the pre-fix mask.
void test_proc_wait_pid_syscall_untraced_flag(void) {
    struct Proc *c = proc_alloc();
    TEST_ASSERT(c != NULL, "proc_alloc");
    proc_test_link(c);
    int cpid = c->pid;
    c->stop_report = NOTE_SIG_TSTP;

    // SYS_WAIT_PID(want_pid=cpid, flags=WAIT_UNTRACED, status_out=0). The
    // handler admits the flag, runs the core, and REPORTS the stop latch
    // (returns cpid, no reap). Pre-fix the flag mask rejected WAIT_UNTRACED
    // -> the handler returned -1 before ever reaching the core.
    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[8] = SYS_WAIT_PID;
    ctx.regs[0] = (u64)(s64)cpid;
    ctx.regs[1] = (u64)WAIT_UNTRACED;
    ctx.regs[2] = 0;               // status_out NULL: the handler skips the copy
    TEST_SYSCALL_DISPATCH(&ctx);
    TEST_EXPECT_EQ((s64)ctx.regs[0], (s64)cpid,
        "SYS_WAIT_PID admits WAIT_UNTRACED + reports the stop latch (pre-fix: -1)");
    TEST_ASSERT(c->state == PROC_STATE_ALIVE, "the report did not reap");
    TEST_ASSERT(!c->stop_report, "the report consumed the latch");

    // A garbage flag bit is still rejected (the mask stayed tight).
    c->stop_report = NOTE_SIG_TSTP;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[8] = SYS_WAIT_PID;
    ctx.regs[0] = (u64)(s64)cpid;
    ctx.regs[1] = 0x40u;           // outside {WNOHANG, UNTRACED, CONTINUED, PACKED}
    ctx.regs[2] = 0;
    TEST_SYSCALL_DISPATCH(&ctx);
    TEST_EXPECT_EQ((s64)ctx.regs[0], (s64)-1,
        "an unknown flag bit is still rejected");

    c->stop_report = 0;
    legate_drop_linked(c);
}

// =============================================================================
// gcpark-b: a death by note reads as signalled in the packed word
// =============================================================================

static void wpf_abort_thunk(void *arg) {
    (void)arg;
    exits_note(NOTE_NAME_SNARE_ABORT);
}

static void wpf_interrupt_thunk(void *arg) {
    (void)arg;
    exits_note(NOTE_NAME_INTERRUPT);
}

static void wpf_killed_thunk(void *arg) {
    (void)arg;
    exits_signalled(NOTE_SIG_KILL, "killed");
}

static void wpf_code_thunk(void *arg) {
    (void)arg;
    exits_code(42, "forty-two");
}

// The packed word tells an exit from a death by note; the raw word keeps the
// status 1 every native caller has always read. Each packed flag yields it.
// Every child is reaped before the first assert, which returns.
static const struct { void (*thunk)(void *); int flags; } g_wps_cases[] = {
    { wpf_abort_thunk,     WAIT_PACKED    },
    { wpf_abort_thunk,     0              },
    { wpf_interrupt_thunk, WAIT_UNTRACED  },
    { wpf_killed_thunk,    WAIT_CONTINUED },
    { wpf_failer_thunk,    WAIT_PACKED    },
    { wpf_code_thunk,      WAIT_PACKED    },
};
#define WPS_N ((int)(sizeof g_wps_cases / sizeof g_wps_cases[0]))

void test_proc_wait_packed_signalled(void) {
    int got[WPS_N];
    int reaped = 0;
    for (int i = 0; i < WPS_N; i++) {
        got[i] = -42;
        int pid = rfork(RFPROC, g_wps_cases[i].thunk, NULL);
        if (pid > 0 && wait_pid_for(pid, g_wps_cases[i].flags, &got[i]) == pid)
            reaped++;
    }
    TEST_EXPECT_EQ(reaped, WPS_N, "every child forked and was reaped by its own pid");

    TEST_EXPECT_EQ(got[0], WAIT_STATUS_SIGNALED(NOTE_SIG_ABRT),
        "WAIT_PACKED: snare:abort reads signalled SIGABRT (6)");
    TEST_ASSERT(WAIT_IF_SIGNALED(got[0]) && WAIT_TERMSIG(got[0]) == 6 &&
                !WAIT_IF_EXITED(got[0]) && !WAIT_IF_STOPPED(got[0]) &&
                !WAIT_IF_CONTINUED(got[0]), "signalled decodes as signalled only");
    TEST_EXPECT_EQ(got[1], 1, "a raw wait reads a death by note as 1");
    TEST_EXPECT_EQ(got[2], WAIT_STATUS_SIGNALED(NOTE_SIG_INT),
        "WAIT_UNTRACED packs too: an uncaught interrupt reads SIGINT (2)");
    TEST_EXPECT_EQ(got[3], WAIT_STATUS_SIGNALED(NOTE_SIG_KILL),
        "WAIT_CONTINUED packs too: a kill reads SIGKILL (9)");
    // One variable away: an exit with the same raw status packs as an exit.
    TEST_EXPECT_EQ(got[4], WAIT_STATUS_EXITED(1), "an exit(1) packs as exited (0x100)");
    TEST_ASSERT(WAIT_IF_EXITED(got[4]) && !WAIT_IF_SIGNALED(got[4]),
        "exited decodes as exited only");
    TEST_EXPECT_EQ(got[5], WAIT_STATUS_EXITED(42), "exits_code(42) packs its byte (0x2a00)");
}

// A child that claims its own group's termination twice: the first claim's
// code AND signal decide the reap, whatever the second says.
static volatile u32 g_wgc_order;

static void wgc_twice_thunk(void *arg) {
    (void)arg;
    struct Proc *p = current_thread()->proc;
    irq_state_t s = proc_table_lock_acquire();
    switch (__atomic_load_n(&g_wgc_order, __ATOMIC_ACQUIRE)) {
    case 0:  proc_group_terminate_code(p, 7, "seven"); proc_group_kill(p); break;
    case 1:  proc_group_kill(p); proc_group_terminate_code(p, 7, "seven"); break;
    default: proc_group_terminate(p, NOTE_SIG_HUP, NOTE_NAME_TTY_HUP);
             proc_group_kill(p); break;
    }
    proc_table_lock_release(s);
    thread_exit_self();
}

static int wgc_run(u32 order) {
    __atomic_store_n(&g_wgc_order, order, __ATOMIC_RELEASE);
    int pid = rfork(RFPROC, wgc_twice_thunk, NULL);
    if (pid <= 0) return -2;
    int st = -42;
    return wait_pid_for(pid, WAIT_PACKED, &st) == pid ? st : -3;
}

void test_proc_group_claim_decides_signal(void) {
    TEST_EXPECT_EQ(wgc_run(0), WAIT_STATUS_EXITED(7),
        "exit_group(7) then kill: the exit's claim stands (0x700, no signal)");
    TEST_EXPECT_EQ(wgc_run(1), WAIT_STATUS_SIGNALED(NOTE_SIG_KILL),
        "kill then exit_group(7): the kill's claim stands (SIGKILL)");
    TEST_EXPECT_EQ(wgc_run(2), WAIT_STATUS_SIGNALED(NOTE_SIG_HUP),
        "hangup then kill: the hangup's claim stands (SIGHUP)");
}

// SYS_WAIT_PID admits WAIT_PACKED (pre-fix: -1, the handler's mask), and the
// flag asks for the packed word only: a stop latch is neither reported nor
// consumed.
void test_proc_wait_pid_syscall_packed_flag(void) {
    struct Proc *c = proc_alloc();
    TEST_ASSERT(c != NULL, "proc_alloc");
    proc_test_link(c);
    int cpid = c->pid;
    c->stop_report = NOTE_SIG_TSTP;

    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[8] = SYS_WAIT_PID;
    ctx.regs[0] = (u64)(s64)cpid;
    ctx.regs[1] = (u64)(WAIT_PACKED | WAIT_WNOHANG);
    ctx.regs[2] = 0;
    TEST_SYSCALL_DISPATCH(&ctx);
    s64  r      = (s64)ctx.regs[0];
    bool latch  = c->stop_report;
    bool alive  = c->state == PROC_STATE_ALIVE;

    // The next bit up is still refused.
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[8] = SYS_WAIT_PID;
    ctx.regs[0] = (u64)(s64)cpid;
    ctx.regs[1] = (u64)(WAIT_PACKED << 1);
    ctx.regs[2] = 0;
    TEST_SYSCALL_DISPATCH(&ctx);
    s64 r_bad = (s64)ctx.regs[0];

    c->stop_report = 0;
    legate_drop_linked(c);
    TEST_EXPECT_EQ(r, (s64)0,
        "SYS_WAIT_PID admits WAIT_PACKED: an alive child under WNOHANG answers 0 (pre-fix: -1)");
    TEST_ASSERT(latch, "WAIT_PACKED did not consume the stop latch");
    TEST_ASSERT(alive, "the wait did not reap");
    TEST_EXPECT_EQ(r_bad, (s64)-1, "the bit above WAIT_PACKED is refused");
}

// =============================================================================
// PTY-1f: the job-control stop -- the second stop owner (specs/pty_stop.tla)
// =============================================================================

// The sole thread of a live, single-threaded child. Read under the child's
// threads_lock and kept past it: the thread exits only once the caller
// releases it, and the resume path of its last switch-out then frees it (ARCH
// 7.3.2), so a caller must not touch the pointer after the release.
static struct Thread *js_sole_thread(struct Proc *c) {
    irq_state_t s = proc_threads_lock(c);
    struct Thread *t = c->threads;
    proc_threads_unlock(c, s);
    return t;
}

// Count queued notes named `name` in p's queue (under q->lock).
static u32 js_note_count(struct Proc *p, const char *name) {
    struct NoteQueue *q = p->notes;
    u32 found = 0;
    spin_lock(&q->lock);
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        const char *a = q->ring[idx].name, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a == *b) found++;
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    spin_unlock(&q->lock);
    return found;
}

// The stopOwners algebra (pty_stop.tla StopCompatI39 / BUGGY_DOUBLE_STOP):
// job + debug are INDEPENDENT owners on one park -- each resume clears ONLY
// its own flag, and the park predicate (proc_stop_requested) holds until
// BOTH clear. A resume that cleared the other owner's flag is exactly the
// BUGGY_DOUBLE_STOP counterexample (a tty:cont running a debugger-stopped
// thread); this is its deterministic regression.
void test_proc_job_stop_owner_algebra(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    // Join the boot session (sid 0) so kproc -- p's proc_test_link parent,
    // same session, another group -- ANCHORS p's group: a proc_alloc default
    // (sid = pid, a one-proc session) is ORPHANED and the TSTP fan would
    // correctly DISCARD the stop (proc.job_stop_orphan_rule proves that arm).
    p->sid  = 0;
    p->pgid = (u32)p->pid;
    // BSS-zeroed static (a whole-struct assignment would emit a memset the
    // freestanding kernel does not link); only magic needs a value.
    static struct Thread alg_th;
    alg_th.magic = THREAD_MAGIC;
    alg_th.note_mask = 0;
    alg_th.next_in_proc = NULL;
    alg_th.rendez_blocked_on = NULL;
    p->threads = &alg_th;                 // unmasked -> the stop can land
    proc_test_link(p);

    // job, then debug, on top of each other. Each kicks the other CPUs once: a thread of p
    // that runs there meets its stop now and not at the tick.
    (void)smp_resched_asked_for_test();
    TEST_EXPECT_EQ(proc_job_stop_pgrp(p->pgid), 1, "the TSTP fan stops p");
    TEST_EXPECT_EQ(smp_resched_asked_for_test(), 1u, "and kicks the other CPUs once for the group");
    TEST_EXPECT_EQ((int)p->job_stop_req, 1, "job owner set");
    TEST_ASSERT(proc_stop_requested(p), "the park predicate holds (job)");
    proc_debug_stop_deliver(p);
    TEST_EXPECT_EQ(smp_resched_asked_for_test(), 1u, "a debugger's stop kicks the other CPUs");
    TEST_EXPECT_EQ((int)p->debug_stop_req, 1, "debug owner set");

    // The debugger resumes: ONLY debug clears; the park predicate still
    // holds on the job owner (the woken thread would re-park).
    proc_debug_resume(p);
    TEST_EXPECT_EQ((int)p->debug_stop_req, 0, "debug resume cleared debug");
    TEST_EXPECT_EQ((int)p->job_stop_req, 1,
        "debug resume did NOT clear the job owner (StopCompatI39 twin)");
    TEST_ASSERT(proc_stop_requested(p), "still parked on the job owner");

    // The job resume: ONLY job clears; both now clear -> proceed.
    TEST_EXPECT_EQ(proc_job_cont_pgrp(p->pgid), 1, "the cont fan visits p");
    TEST_EXPECT_EQ((int)p->job_stop_req, 0, "job cleared");
    TEST_ASSERT(!proc_stop_requested(p), "both owners clear -> runnable");

    // The mirror order: a job resume must never clear a debug stop
    // (BUGGY_DOUBLE_STOP itself).
    proc_debug_stop_deliver(p);
    TEST_EXPECT_EQ(proc_job_stop_pgrp(p->pgid), 1, "stop the job owner again");
    TEST_EXPECT_EQ(proc_job_cont_pgrp(p->pgid), 1, "job resume");
    TEST_EXPECT_EQ((int)p->job_stop_req, 0, "job cleared");
    TEST_EXPECT_EQ((int)p->debug_stop_req, 1,
        "the job resume did NOT clear the debug owner (BUGGY_DOUBLE_STOP)");
    TEST_ASSERT(proc_stop_requested(p), "still parked on the debug owner");
    proc_debug_resume(p);
    TEST_ASSERT(!proc_stop_requested(p), "the debug resume completes the clear");

    p->threads = NULL;
    legate_drop_linked(p);
}

// A stop and a continue each tell whoever waits for the child, and a continue also whoever
// waits in the child itself: a held spawn there asks again. The live test below cannot see one
// that is lost, since its parent finds the report when it comes to look.
void test_proc_job_steps_tell_the_waiters(void) {
    struct Proc *par = proc_alloc(), *m = proc_alloc();
    TEST_ASSERT(par != NULL && m != NULL, "proc_alloc");
    m->sid  = (u32)par->pid;              // the parent anchors its group, as above
    m->pgid = (u32)m->pid;
    static struct Thread th;              // zeroed, as above
    th.magic = THREAD_MAGIC;
    m->threads = &th;
    proc_test_link(par);
    proc_test_link_child(par, m);

    struct test_ear outside, inside;
    test_ear_on(&outside, &par->child_waiters);
    const int  stopped   = proc_job_stop_pgrp(m->pgid);
    const bool stop_told = test_ear_off(&outside);
    test_ear_on(&outside, &par->child_waiters);
    test_ear_on(&inside, &m->child_waiters);
    const int  went_on   = proc_job_cont_pgrp(m->pgid);
    const bool cont_told = test_ear_off(&outside), own_told = test_ear_off(&inside);
    const bool reported  = m->cont_report_pending;

    m->threads = NULL;
    legate_drop_linked(m);
    legate_drop_linked(par);
    TEST_EXPECT_EQ(stopped, 1, "the member is stopped");
    TEST_ASSERT(stop_told, "the stop tells the parent's waiters");
    TEST_EXPECT_EQ(went_on, 1, "the member goes on");
    TEST_ASSERT(reported, "its continue is there to be reported");
    TEST_ASSERT(cont_told, "the continue tells the parent's waiters");
    TEST_ASSERT(own_told, "and those that wait in the member");
}

// The live end-to-end: a REAL child blocked in a tsleep gets job-stopped
// (the deliver cascade wakes it -> the sleep detour parks it on its own
// debug_rendez -- the 8c-2 machinery driven by the JOB owner), the parent's
// WAIT_UNTRACED wait reports it (report-is-not-reap), SYS_TTY_CONT's fan
// resumes it (WAIT_CONTINUED reports), and the released child runs to a
// clean exit -- the resume-liveness proof.
static struct Proc *volatile g_js_sleeper_proc;
static volatile u32 g_js_release;

static int js_release_cond(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_js_release, __ATOMIC_ACQUIRE) != 0u;
}

static void js_sleeper_thunk(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    if (proc_setpgid(self, 0, 0) != 0) exits("setpgid failed");
    __atomic_store_n(&g_js_sleeper_proc, self, __ATOMIC_RELEASE);
    // Block in short-deadline tsleeps until released. A job stop lands while
    // we sleep here: the deliver cascade wakes the rendez, the tsleep loop
    // re-checks the cond, observes the stop, and DETOUR-parks on our
    // debug_rendez until the cont (the syscall-preserving 8c-2 park).
    struct Rendez r;
    rendez_init(&r);
    while (!js_release_cond(NULL)) {
        if (tsleep(&r, js_release_cond, NULL,
                   timer_now_ns() + 50ull * 1000 * 1000) == TSLEEP_INTR)
            exits("killed");
    }
    exits("ok");
}

void test_proc_job_stop_park_report_cont_live(void) {
    __atomic_store_n(&g_js_release, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_js_sleeper_proc, (struct Proc *)NULL, __ATOMIC_RELEASE);

    int pid = rfork(RFPROC, js_sleeper_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork sleeper failed");
    struct Proc *c;
    // the child minted its group + published
    TEST_YIELD_UNTIL((c = __atomic_load_n(&g_js_sleeper_proc,
                                          __ATOMIC_ACQUIRE)) != NULL);

    TEST_EXPECT_EQ(proc_job_stop_pgrp((u32)pid), 1, "job-stop the child's group");
    TEST_EXPECT_EQ((int)c->job_stop_req, 1, "the child is job-stopped");

    // The child's (only) thread must land parked on its OWN debug_rendez --
    // the sleep-detour park driven by the job owner. Bounded poll;
    // rendez_blocked_on is read under its wait_lock.
    struct Thread *th = js_sole_thread(c);
    TEST_ASSERT(th != NULL, "the child has a thread");
    bool parked = false;
    for (int i = 0; i < 2000000 && !parked; i++) {
        irq_state_t ws = spin_lock_irqsave(&th->wait_lock);
        parked = (th->rendez_blocked_on == &th->debug_rendez);
        spin_unlock_irqrestore(&th->wait_lock, ws);
        if (!parked) sched();
    }
    TEST_ASSERT(parked, "the job-stopped sleeper detour-parked on debug_rendez");

    // The PTY-1e report edge, live: WAIT_UNTRACED reports the stop without
    // reaping; the latch consumes exactly once.
    int st = -42;
    TEST_EXPECT_EQ(wait_pid_for(pid, WAIT_UNTRACED | WAIT_WNOHANG, &st), pid,
        "WAIT_UNTRACED reports the live stop");
    TEST_EXPECT_EQ(st, WAIT_STATUS_STOPPED, "packed stopped status");
    TEST_EXPECT_EQ(wait_pid_for(pid, WAIT_UNTRACED | WAIT_WNOHANG, &st), 0,
        "the consumed stop reports nothing further");

    // The cont fan: resume + report + the park actually lifts.
    TEST_EXPECT_EQ(proc_job_cont_pgrp((u32)pid), 1, "cont the group");
    TEST_EXPECT_EQ((int)c->job_stop_req, 0, "the job owner cleared");
    TEST_EXPECT_EQ(wait_pid_for(pid, WAIT_CONTINUED | WAIT_WNOHANG, &st), pid,
        "WAIT_CONTINUED reports the resume");
    TEST_EXPECT_EQ(st, WAIT_STATUS_CONTINUED, "packed continued status");

    // Liveness: the resumed child runs to a clean exit when released.
    __atomic_store_n(&g_js_release, 1u, __ATOMIC_RELEASE);
    TEST_EXPECT_EQ(wait_pid_for(pid, 0, &st), pid, "reap the resumed child");
    TEST_EXPECT_EQ(st, 0, "the child exited cleanly after the stop/cont cycle");
}

// #19: the stop -> cont -> RE-STOP cycle (the fg-then-^Z-again shape). The
// kernel half traced sound statically -- the stop_one idempotence gate
// (job_stop_req != 0 -> skip) is cleared by the resume, and the catchability
// gate reads live state -- but the observed no-stop_one-on-the-2nd-^Z report
// (later diagnosed as the sleep-1-deadline repro artifact) left the cycle
// unpinned. Deterministic regression: after a full stop/report/cont/report
// round, a SECOND TSTP fan must stop the group again (fresh park, fresh
// latch, fresh report), and a second cont must release it to a clean exit.
void test_proc_job_stop_recycle(void) {
    __atomic_store_n(&g_js_release, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_js_sleeper_proc, (struct Proc *)NULL, __ATOMIC_RELEASE);

    int pid = rfork(RFPROC, js_sleeper_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork sleeper failed");
    struct Proc *c;
    TEST_YIELD_UNTIL((c = __atomic_load_n(&g_js_sleeper_proc,
                                          __ATOMIC_ACQUIRE)) != NULL);

    struct Thread *th = js_sole_thread(c);
    TEST_ASSERT(th != NULL, "the child has a thread");
    int st = -42;

    for (int cycle = 0; cycle < 2; cycle++) {
        // Stop: the fan stops the (sole) member; the report latches.
        TEST_EXPECT_EQ(proc_job_stop_pgrp((u32)pid), 1,
            cycle == 0 ? "cycle 1: the TSTP fan stops the group"
                       : "cycle 2: a second TSTP after a resume stops AGAIN");
        TEST_EXPECT_EQ((int)c->job_stop_req, 1, "job owner set");
        bool parked = false;
        for (int i = 0; i < 2000000 && !parked; i++) {
            irq_state_t ws = spin_lock_irqsave(&th->wait_lock);
            parked = (th->rendez_blocked_on == &th->debug_rendez);
            spin_unlock_irqrestore(&th->wait_lock, ws);
            if (!parked) sched();
        }
        TEST_ASSERT(parked, "the stopped sleeper detour-parked");
        TEST_EXPECT_EQ(wait_pid_for(pid, WAIT_UNTRACED | WAIT_WNOHANG, &st),
                       pid, "WAIT_UNTRACED reports this cycle's stop");
        TEST_EXPECT_EQ(st, WAIT_STATUS_STOPPED, "packed stopped status");

        // Cont: resume + report; the park actually LIFTS before the next
        // cycle's stop (the fg-then-run-then-^Z shape -- the re-stop must
        // land on a genuinely running sleeper, not a still-parked one).
        TEST_EXPECT_EQ(proc_job_cont_pgrp((u32)pid), 1, "cont the group");
        TEST_EXPECT_EQ((int)c->job_stop_req, 0, "the job owner cleared");
        TEST_EXPECT_EQ(wait_pid_for(pid, WAIT_CONTINUED | WAIT_WNOHANG, &st),
                       pid, "WAIT_CONTINUED reports this cycle's resume");
        bool unparked = false;
        for (int i = 0; i < 2000000 && !unparked; i++) {
            irq_state_t ws = spin_lock_irqsave(&th->wait_lock);
            unparked = (th->rendez_blocked_on != &th->debug_rendez);
            spin_unlock_irqrestore(&th->wait_lock, ws);
            if (!unparked) sched();
        }
        TEST_ASSERT(unparked, "the resumed sleeper left the detour park");
    }

    __atomic_store_n(&g_js_release, 1u, __ATOMIC_RELEASE);
    TEST_EXPECT_EQ(wait_pid_for(pid, 0, &st), pid, "reap the resumed child");
    TEST_EXPECT_EQ(st, 0, "clean exit after two stop/cont cycles");
}

// PTY-4e #19 ROOT FIX: a job stop must PRESERVE a torpor-timed wait, never
// complete it. The stop cascade formerly fabricated a completed wait (awoken=1) --
// immaterial for a dying Proc, but a STOPPED one survives: the fabricated
// TORPOR_OK rode back to EL0 at resume, so a time::sleep-based job (e.g.
// /bin/sleep) "finished" the moment fg resumed it, fg returned Done, and a
// second ^Z found no job (the live re-stop hang). The fix
// wakes WITHOUT completing: the woken
// waiter's tsleep re-loop takes the 8c-2 stop detour, parks, and on resume
// re-registers with its original deadline. This test pins the whole shape:
// a child blocked in a 60 s torpor wait is stopped (parks, wait intact),
// resumed (re-sleeps, wait STILL intact -- the pre-fix code flips done to 2
// right here), and completes only on a REAL torpor wake.
static struct Proc *volatile g_tsp_proc;
static volatile u32 g_tsp_done;
static volatile s64 g_tsp_rc;
static volatile u64 g_tsp_vaddr;

static void tsp_sleeper_thunk(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    if (proc_setpgid(self, 0, 0) != 0) exits("setpgid failed");
    s64 va = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    if (va <= 0) exits("burrow_attach failed");
    __atomic_store_n(&g_tsp_vaddr, (u64)va, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tsp_proc, self, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tsp_done, 1u, __ATOMIC_RELEASE);
    // Demand-zero page: value 0 == expected 0 -> registers + sleeps 60 s.
    g_tsp_rc = sys_torpor_wait_for_proc(self, (u64)va, 0,
                                        60ll * 1000000ll);
    __atomic_store_n(&g_tsp_done, 2u, __ATOMIC_RELEASE);
    exits("ok");
}

void test_proc_job_stop_preserves_torpor_wait(void) {
    __atomic_store_n(&g_tsp_done, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tsp_proc, (struct Proc *)NULL, __ATOMIC_RELEASE);
    g_tsp_rc = (s64)-999;
    g_tsp_vaddr = 0;

    int pid = rfork(RFPROC, tsp_sleeper_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork torpor sleeper failed");
    struct Proc *c;
    TEST_YIELD_UNTIL((c = __atomic_load_n(&g_tsp_proc,
                                          __ATOMIC_ACQUIRE)) != NULL);
    struct Thread *th = js_sole_thread(c);
    TEST_ASSERT(th != NULL, "the child has a thread");

    // Stop: the fan wakes the torpor waiter (non-completing) -> the tsleep
    // re-loop detour-parks it on its own debug_rendez.
    TEST_EXPECT_EQ(proc_job_stop_pgrp((u32)pid), 1,
        "the TSTP fan stops the torpor sleeper's group");
    bool parked = false;
    for (int i = 0; i < 2000000 && !parked; i++) {
        irq_state_t ws = spin_lock_irqsave(&th->wait_lock);
        parked = (th->rendez_blocked_on == &th->debug_rendez);
        spin_unlock_irqrestore(&th->wait_lock, ws);
        if (!parked) sched();
    }
    TEST_ASSERT(parked, "the stopped torpor sleeper detour-parked");
    TEST_EXPECT_EQ(g_tsp_done, 1u, "the wait did not complete under the stop");

    // Cont: the resumed sleeper must RE-SLEEP its torpor wait (the wait is
    // preserved), never complete it. Pre-fix, the fabricated TORPOR_OK
    // completes the wait right here (done flips to 2) -- fail fast on that.
    TEST_EXPECT_EQ(proc_job_cont_pgrp((u32)pid), 1, "cont the group");
    bool resettled = false;
    for (int i = 0; i < 2000000 && !resettled; i++) {
        if (__atomic_load_n(&g_tsp_done, __ATOMIC_ACQUIRE) == 2u)
            break;   // the wait completed spuriously -- the pre-fix failure
        irq_state_t ws = spin_lock_irqsave(&th->wait_lock);
        struct Rendez *r = th->rendez_blocked_on;
        resettled = (r != NULL && r != &th->debug_rendez);
        spin_unlock_irqrestore(&th->wait_lock, ws);
        if (!resettled) sched();
    }
    TEST_ASSERT(resettled, "the resumed sleeper re-entered its torpor wait");
    TEST_EXPECT_EQ(g_tsp_done, 1u,
        "the torpor wait SURVIVED stop+cont (no fabricated completion)");

    // A REAL wake completes the preserved wait with TORPOR_OK.
    TEST_EXPECT_EQ(sys_torpor_wake_for_proc(c, g_tsp_vaddr, 1), (s64)1,
        "the real wake finds the preserved waiter");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_tsp_done, __ATOMIC_ACQUIRE) >= 2u);
    TEST_EXPECT_EQ(g_tsp_rc, (s64)TORPOR_OK,
        "the preserved wait completed via the real wake");

    int st = -42;
    TEST_EXPECT_EQ(wait_pid_for(pid, 0, &st), pid, "reap the sleeper");
    TEST_EXPECT_EQ(st, 0, "clean exit after stop/cont/wake");
}

// A death reaches a futex waiter that is asleep.
void test_proc_group_death_wakes_a_torpor_waiter(void) {
    __atomic_store_n(&g_tsp_done, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tsp_proc, (struct Proc *)NULL, __ATOMIC_RELEASE);
    g_tsp_rc = (s64)-999;

    int pid = rfork(RFPROC, tsp_sleeper_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork torpor sleeper failed");
    struct Proc *c;
    TEST_YIELD_UNTIL((c = __atomic_load_n(&g_tsp_proc,
                                          __ATOMIC_ACQUIRE)) != NULL);
    struct Thread *th = js_sole_thread(c);
    TEST_ASSERT(th != NULL, "the child has a thread");

    bool asleep = false;
    for (int i = 0; i < 2000000 && !asleep; i++) {
        irq_state_t ws = spin_lock_irqsave(&th->wait_lock);
        asleep = th->rendez_blocked_on != NULL;
        spin_unlock_irqrestore(&th->wait_lock, ws);
        if (!asleep) sched();
    }
    TEST_ASSERT(asleep, "the child sleeps in its torpor wait");
    TEST_EXPECT_EQ(g_tsp_done, 1u, "CONTROL: the wait has not returned");

    {
        irq_state_t s = proc_table_lock_acquire();
        proc_group_terminate(c, NOTE_SIG_KILL, "fail");
        proc_table_lock_release(s);
    }
    TEST_YIELD_UNTIL(__atomic_load_n(&g_tsp_done, __ATOMIC_ACQUIRE) >= 2u);
    TEST_EXPECT_EQ(g_tsp_rc, (s64)TORPOR_OK, "the death unwound the wait");

    int st = -42;
    TEST_EXPECT_EQ(wait_pid_for(pid, 0, &st), pid, "reap the sleeper");
}

// A death published before the wait reaches its sleep: tsleep's register-then-observe
// is what keeps the waiter out of it.
static void tdb_thunk(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    s64 va = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    if (va <= 0) exits("burrow_attach failed");
    {
        irq_state_t s = proc_table_lock_acquire();
        proc_group_terminate(self, NOTE_SIG_KILL, "fail");
        proc_table_lock_release(s);
    }
    __atomic_store_n(&g_tsp_done, 1u, __ATOMIC_RELEASE);
    // A resident demand-zero word equal to what is expected, so this registers. What
    // tells is the time: sleeping through the death takes the 60 s deadline against the
    // caller's 2 s budget. TORPOR_OK alone proves nothing, as the earlier gates answer it.
    g_tsp_rc = sys_torpor_wait_for_proc(self, (u64)va, 0, 60ll * 1000000ll);
    __atomic_store_n(&g_tsp_done, 2u, __ATOMIC_RELEASE);
    exits("ok");
}

void test_proc_group_death_before_a_torpor_wait(void) {
    __atomic_store_n(&g_tsp_done, 0u, __ATOMIC_RELEASE);
    g_tsp_rc = (s64)-999;
    int pid = rfork(RFPROC, tdb_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork failed");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_tsp_done, __ATOMIC_ACQUIRE) >= 2u);
    TEST_EXPECT_EQ(g_tsp_rc, (s64)TORPOR_OK, "the wait did not sleep through the death");
    int st = -42;
    TEST_EXPECT_EQ(wait_pid_for(pid, 0, &st), pid, "reap the waiter");
}

// The POSIX orphan rules, both halves (2.4.3):
//   (a) the TSTP-side stop-suppression -- an uncaught susp on an ORPHANED
//       group (no ALIVE same-session out-of-group parent of any member) is
//       DISCARDED; anchoring the group makes the same susp stop it; and
//   (b) the death-side fan -- the death of the ANCHOR delivers tty:hup then
//       tty:cont to a newly-orphaned group with job-stopped members
//       (resuming them + arming the uncaught-hup terminate latch), while a
//       group the dying Proc never anchored (different session) is left
//       untouched.
static struct Proc *volatile g_js_anchor_proc;
static volatile u32 g_js_anchor_release;

static void js_anchor_thunk(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    if (proc_setpgid(self, 0, 0) != 0) exits("setpgid failed");
    __atomic_store_n(&g_js_anchor_proc, self, __ATOMIC_RELEASE);
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_js_anchor_release,
                                          __ATOMIC_ACQUIRE) != 0u);
    exits("ok");
}

// #243: exec must RESET the disposition table in place, never free it.
//
// Why this asserts on a pointer rather than on behaviour: the semantic half of
// the fix is INVISIBLE. viv_sigtab_note_ignored/_handler are NULL-safe and
// report "nothing ignored, no handler" for a NULL table, which is exactly what
// they report for an all-default one -- so a freed-and-NULLed table and a reset
// table are behaviourally identical. The ONLY difference is whether the pointer
// another CPU is holding stays valid. notes_post's SIG_IGN hook and
// notes_proc_has_live_handler both load ->sigtab with a bare acquire and no lock
// exec holds, and notes_post targets ANOTHER Proc on every call, so freeing here
// is a use-after-free. That is what this pins.
void test_proc_exec_reset_dispositions(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");

    struct viv_sigtab *tab =
        (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    TEST_ASSERT(tab != NULL, "kzalloc sigtab");

    // Seed BOTH non-default kinds the accessors distinguish: an explicit
    // SIG_IGN and a real handler address -- with ALL FOUR fields non-zero on
    // the handler rows and the LAST entry seeded too (main#243 F5): the seeds
    // used to leave flags/mask zero and stop at entry 9 of 14, so a reset that
    // zeroed handler+restorer only, or iterated 0..9, passed the every-byte
    // assertion below.
    struct viv_ksigaction ign = { .handler = VIV_SIG_IGN, .flags = 0,
                                  .restorer = 0, .mask = 0 };
    struct viv_ksigaction hnd = { .handler = 0x400000, .flags = 0x14000000ull,
                                  .restorer = 0x400100, .mask = 0x2ull };
    struct viv_ksigaction lst = { .handler = 0x400200, .flags = 0x10000000ull,
                                  .restorer = 0x400300, .mask = 0x4ull };
    _Static_assert(VIV_SIGNOTE_TTY_TTIN + 1u == VIV_SIGNOTE_COUNT,
                   "the last-entry seed must sit at COUNT-1");
    TEST_ASSERT(viv_sigtab_set(tab, VIV_SIGNOTE_INTERRUPT, &ign), "seed IGN");
    TEST_ASSERT(viv_sigtab_set(tab, VIV_SIGNOTE_TTY_HUP, &hnd), "seed handler");
    TEST_ASSERT(viv_sigtab_set(tab, VIV_SIGNOTE_TTY_TTIN, &lst), "seed COUNT-1");
    p->sigtab     = tab;
    p->handler_va = 0x400000ull;

    // Non-vacuity: prove the pre-state is genuinely non-default, so the
    // post-conditions below cannot pass against a table that was already clean.
    struct viv_ksigaction got;
    TEST_ASSERT(viv_sigtab_note_ignored(tab, VIV_SIGNOTE_INTERRUPT),
                "pre: interrupt really is ignored");
    TEST_ASSERT(viv_sigtab_note_handler(tab, VIV_SIGNOTE_TTY_HUP, &got),
                "pre: tty_hup really has a handler");
    TEST_ASSERT(got.flags == 0x14000000ull && got.restorer == 0x400100ull &&
                got.mask == 0x2ull,
                "pre: the accessor hands back the fields installed WITH the "
                "handler (the install publishes handler last)");
    TEST_ASSERT(viv_sigtab_note_handler(tab, VIV_SIGNOTE_TTY_TTIN, &got),
                "pre: the last entry really has a handler");

    // Driven through the exec path's extracted note-side helper (see
    // test_proc_exec_drops_image_note_state for why the helper and not
    // proc_exec_replace). A NATIVE Proc: the Plan 9 rule, everything clears --
    // the phenotype arm (SIG_IGN rows + mask survive) is a different claim
    // with its own test.
    static struct Thread rd_th;         // BSS-zeroed
    rd_th.magic = THREAD_MAGIC;
    rd_th.proc  = p;
    rd_th.clear_child_tid = 0x7000A000ull;      // main#243 F8: an OLD-image VA
    TEST_ASSERT(rd_th.clear_child_tid != 0, "pre: set_tid_address slot armed");
    proc_exec_drop_image_state_for_test(p, &rd_th, p->phenotype);
    rd_th.proc  = NULL;                 // the static outlives proc_free
    TEST_ASSERT(rd_th.clear_child_tid == 0,
                "exec must forget the old image's set_tid_address slot (F8)");

    // The memory-safety assertion -- the point of the test. Revert-probed:
    // restoring the old `kfree(p->sigtab); p->sigtab = NULL;` fails HERE.
    TEST_ASSERT(p->sigtab == tab,
                "exec must reset the sigtab IN PLACE -- freeing it is a UAF "
                "against notes_post's lockless cross-Proc reader");

    // ...and the POSIX half: every disposition is back to default.
    TEST_ASSERT(!viv_sigtab_note_ignored(tab, VIV_SIGNOTE_INTERRUPT),
                "exec must clear an explicit SIG_IGN");
    TEST_ASSERT(!viv_sigtab_note_handler(tab, VIV_SIGNOTE_TTY_HUP, &got),
                "exec must clear a registered handler");
    TEST_ASSERT(p->handler_va == 0ull, "exec must clear handler_va");

    // The two assertions above probe act[1].handler and act[9].handler and
    // nothing else -- 2 of 14 entries, 1 of 4 fields. A regression that zeroed
    // only each entry's `handler`, or that stopped iterating at entry 9, passes
    // both. The fix's stated ground is that a reset table is indistinguishable
    // from a fresh kzalloc'd one, so assert THAT directly. Non-vacuous: the
    // seed above sets .restorer, which no accessor-level assertion reaches.
    const u8 *raw = (const u8 *)tab;
    for (u32 i = 0; i < (u32)sizeof(struct viv_sigtab); i++)
        TEST_ASSERT(raw[i] == 0u,
                    "reset must zero EVERY byte of the table, not just the "
                    "fields the accessors happen to gate on");

    // Reap frees the table -- the one point where freeing IS sound, because
    // every thread is reaped and the Proc is off the table, so no cross-Proc
    // reader can still resolve it.
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

void test_proc_job_stop_orphan_rule(void) {
    // Each leg records, releases its fixture, then asserts: a failing assert
    // returns, and a fixture left linked holds every later drain of kproc's
    // children (m's static thread even hides it from the runner's release).
    // ---- (a) the TSTP discard vs the anchored stop ----
    struct Proc *m = proc_alloc();
    TEST_ASSERT(m != NULL, "proc_alloc m");
    m->sid  = 0x5F01u;                    // a fabricated session no table Proc shares
    m->pgid = (u32)m->pid;
    static struct Thread orph_th;         // BSS-zeroed (see alg_th)
    orph_th.magic = THREAD_MAGIC;
    orph_th.note_mask = 0;
    orph_th.next_in_proc = NULL;
    orph_th.rendez_blocked_on = NULL;
    m->threads = &orph_th;
    proc_test_link(m);                    // parent kproc (sid 0) -> NO anchor

    int orph_stopped = proc_job_stop_pgrp(m->pgid);
    int orph_req     = (int)m->job_stop_req;
    u32 orph_notes   = js_note_count(m, NOTE_NAME_TTY_SUSP);

    // Anchor the group: re-home m under a same-session out-of-group parent.
    struct Proc *anchor = proc_alloc();
    int anch_stopped = -9, anch_req = -9;
    if (anchor) {
        anchor->sid  = 0x5F01u;
        anchor->pgid = (u32)anchor->pid;
        proc_test_link(anchor);
        proc_test_unlink(m);
        proc_test_link_child(anchor, m);
        anch_stopped = proc_job_stop_pgrp(m->pgid);
        anch_req     = (int)m->job_stop_req;
    }
    (void)proc_job_cont_pgrp(m->pgid);    // resume for a clean teardown
    m->threads = NULL;
    legate_drop_linked(m);                // unlinks from `anchor` (its parent)
    legate_drop_linked(anchor);

    TEST_EXPECT_EQ(orph_stopped, 0,
        "an uncaught susp on an ORPHANED group is discarded (no member affected)");
    TEST_EXPECT_EQ(orph_req, 0, "discarded: no stop");
    TEST_EXPECT_EQ(orph_notes, 0u, "discarded: no note either");
    TEST_ASSERT(anchor != NULL, "proc_alloc anchor");
    TEST_EXPECT_EQ(anch_stopped, 1,
        "the same susp on the now-ANCHORED group stops the member");
    TEST_EXPECT_EQ(anch_req, 1, "anchored: stopped");

    // ---- (b) the death-side hup+cont fan ----
    __atomic_store_n(&g_js_anchor_release, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_js_anchor_proc, (struct Proc *)NULL, __ATOMIC_RELEASE);
    int dpid = rfork(RFPROC, js_anchor_thunk, NULL);
    TEST_ASSERT(dpid > 0, "rfork anchor failed");
    struct Proc *d;
    // d minted its own group G = dpid
    TEST_YIELD_UNTIL((d = __atomic_load_n(&g_js_anchor_proc,
                                          __ATOMIC_ACQUIRE)) != NULL);

    struct Proc *c       = proc_alloc();
    struct Proc *c2      = proc_alloc();
    struct Proc *c_run   = proc_alloc();
    struct Proc *b_dying = proc_alloc();
    struct Proc *a_run   = proc_alloc();
    bool made = c && c2 && c_run && b_dying && a_run;
    if (made) {
        // c: d's child, its own group in d's session (sid 0), job-stopped.
        // d anchors c's group (same session, group G != c's group).
        c->sid  = d->sid;
        c->pgid = (u32)c->pid;
        __atomic_store_n(&c->job_stop_req, 1u, __ATOMIC_RELEASE);
        c->stop_report = NOTE_SIG_TSTP;
        proc_test_link_child(d, c);

        // c2: also d's child + job-stopped, but a DIFFERENT session -- d never
        // anchored its group, so d's death must NOT signal it (the
        // newly-orphaned qualification; a spurious hup here could kill).
        c2->sid  = 0x5F02u;
        c2->pgid = (u32)c2->pid;
        __atomic_store_n(&c2->job_stop_req, 1u, __ATOMIC_RELEASE);
        proc_test_link_child(d, c2);

        // A running member of c's group, and a second group of d's session
        // whose one stopped member is dying: a dying Proc takes no stop and
        // will never need a cont (DEBUG-FS-DESIGN 5g), so its group has no
        // stopped member and gets no hup+cont -- else its running member dies
        // of a hup POSIX never sends. c_run is the control one variable away:
        // its group's stopped member is alive, so it is hupped.
        c_run->sid  = d->sid;
        c_run->pgid = c->pgid;
        proc_test_link_child(d, c_run);
        b_dying->sid  = d->sid;
        b_dying->pgid = (u32)b_dying->pid;
        __atomic_store_n(&b_dying->job_stop_req, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&b_dying->group_exit_msg, "killed", __ATOMIC_RELEASE);
        proc_test_link_child(d, b_dying);
        a_run->sid  = d->sid;
        a_run->pgid = b_dying->pgid;
        proc_test_link_child(d, a_run);
    }

    // The anchor dies: proc_become_zombie_locked runs the orphan rule
    // (before reparenting c/c2 to kproc), then the reap completes.
    __atomic_store_n(&g_js_anchor_release, 1u, __ATOMIC_RELEASE);
    int st = -42;
    int reaped = wait_pid_for(dpid, 0, &st);

    int  c_req = -9, c2_req = -9;
    u32  c_hup = 9u, c_cont = 9u, c2_hup = 9u, c_run_hup = 9u, a_run_hup = 9u;
    bool c_latched = false;
    if (made) {
        c_req     = (int)c->job_stop_req;
        c_hup     = js_note_count(c, NOTE_NAME_TTY_HUP);
        c_cont    = js_note_count(c, NOTE_NAME_TTY_CONT);
        c_latched = (__atomic_load_n(&c->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_HUP_TERMINATE_PENDING) != 0;
        c2_req    = (int)c2->job_stop_req;
        c2_hup    = js_note_count(c2, NOTE_NAME_TTY_HUP);
        c_run_hup = js_note_count(c_run, NOTE_NAME_TTY_HUP);
        a_run_hup = js_note_count(a_run, NOTE_NAME_TTY_HUP);
    }

    // d's death reparented c/c2 to kproc; the parent-aware unlink cleans up.
    legate_drop_linked(c);
    legate_drop_linked(c2);
    legate_drop_linked(c_run);
    legate_drop_linked(b_dying);
    legate_drop_linked(a_run);

    TEST_ASSERT(made, "proc_alloc c/c2/c_run/b_dying/a_run");
    TEST_EXPECT_EQ(reaped, dpid, "reap the dying anchor");
    TEST_EXPECT_EQ(st, 0, "the anchor exited cleanly");
    TEST_EXPECT_EQ(c_req, 0,
        "the newly-orphaned stopped group was RESUMED (the F8 residual)");
    TEST_EXPECT_EQ(c_hup, 1u, "...with the orphan hup");
    TEST_EXPECT_EQ(c_cont, 1u, "...then the orphan cont");
    TEST_ASSERT(c_latched, "the uncaught orphan hup armed the terminate latch");
    TEST_EXPECT_EQ(c2_req, 1,
        "a group the dying Proc never anchored keeps its stop");
    TEST_EXPECT_EQ(c2_hup, 0u, "...and got no spurious hup");
    TEST_EXPECT_EQ(c_run_hup, 1u,
        "a running member of a group with a live stopped member is hupped");
    TEST_EXPECT_EQ(a_run_hup, 0u,
        "a group whose only stopped member is dying has no stopped member: "
        "its running member got no hup");
}

static bool dts_is_stopped(const char *s) {
    const char *w = "STOPPED";
    while (*s && *s == *w) { s++; w++; }
    return *s == '\0' && *w == '\0';
}

// A dying Proc takes no new stop (DEBUG-FS-DESIGN 5g; pty_stop.tla's StopJob and
// StopDebug are guarded ~gflag): neither deliver sets its owner's flag, the job
// stop latches no report for the parent, and /ctl/procs does not show it
// STOPPED even with a flag a stop made before the kill left set. Each leg pairs
// it with a live Proc one variable (group_exit_msg) apart, so a deliver that
// refused every Proc would fail too.
void test_proc_dying_takes_no_stop(void) {
    struct Proc *live  = proc_alloc();
    struct Proc *dying = proc_alloc();
    TEST_ASSERT(live != NULL && dying != NULL, "proc_alloc live/dying");
    proc_test_link(live);
    proc_test_link(dying);
    __atomic_store_n(&dying->group_exit_msg, "killed", __ATOMIC_RELEASE);

    irq_state_t s = proc_table_lock_acquire();
    (void)smp_resched_asked_for_test();
    bool live_job  = proc_job_stop_proc(live);
    const u32 live_kicks = smp_resched_asked_for_test();
    bool dying_job = proc_job_stop_proc(dying);
    const u32 dying_kicks = smp_resched_asked_for_test();
    bool live_dbg  = proc_debug_stop_deliver(live);
    bool dying_dbg = proc_debug_stop_deliver(dying);
    proc_table_lock_release(s);
    u32  live_jreq  = __atomic_load_n(&live->job_stop_req, __ATOMIC_ACQUIRE);
    u32  dying_jreq = __atomic_load_n(&dying->job_stop_req, __ATOMIC_ACQUIRE);
    bool live_rep   = live->stop_report;
    bool dying_rep  = dying->stop_report;
    u32  live_dreq  = __atomic_load_n(&live->debug_stop_req, __ATOMIC_ACQUIRE);
    u32  dying_dreq = __atomic_load_n(&dying->debug_stop_req, __ATOMIC_ACQUIRE);

    // A stop made before the kill leaves the job flag set: the column must
    // still not call the dying Proc STOPPED.
    __atomic_store_n(&dying->job_stop_req, 1u, __ATOMIC_RELEASE);
    bool live_col  = dts_is_stopped(proc_state_word(live));
    bool dying_col = dts_is_stopped(proc_state_word(dying));

    s = proc_table_lock_acquire();
    proc_debug_resume(live);
    proc_job_cont_proc(live);
    proc_job_cont_proc(dying);
    proc_table_lock_release(s);
    legate_drop_linked(live);
    legate_drop_linked(dying);

    TEST_ASSERT(live_job, "a live Proc takes the job stop");
    TEST_EXPECT_EQ(live_kicks, 1u, "and the other CPUs are kicked, where a thread of it may run");
    TEST_EXPECT_EQ(dying_kicks, 0u, "for a stop that was not taken they are not");
    TEST_EXPECT_EQ((int)live_jreq, 1, "the live Proc's job flag is set");
    TEST_ASSERT(live_rep, "the live Proc's parent gets its stop report");
    TEST_ASSERT(!dying_job, "a dying Proc takes no job stop");
    TEST_EXPECT_EQ((int)dying_jreq, 0, "the dying Proc's job flag stays clear");
    TEST_ASSERT(!dying_rep, "the dying Proc's parent gets no stop report");
    TEST_ASSERT(live_dbg, "a live Proc takes the debug stop");
    TEST_EXPECT_EQ((int)live_dreq, 1, "the live Proc's debug flag is set");
    TEST_ASSERT(!dying_dbg, "a dying Proc takes no debug stop");
    TEST_EXPECT_EQ((int)dying_dreq, 0, "the dying Proc's debug flag stays clear");
    TEST_ASSERT(live_col, "/ctl/procs shows the job-stopped live Proc STOPPED");
    TEST_ASSERT(!dying_col, "/ctl/procs does not show a dying Proc STOPPED");
}

// #247: a successful exec must drop every note-side thing that names the OLD
// image -- including the in-handler LATCH, which the reset missed.
//
// Why the latch and not just the dispositions: notes_deliver_at_el0_return
// returns early on `t->in_handler`, and that gate sits ABOVE both the phenotype
// and handler_va branches. A thread that execs from inside a note handler
// therefore carries the latch into the new image, and the new image never
// receives another note -- `kill` excepted, since the kill peek is checked
// above the gate. execve is async-signal-safe and "catch the hangup, re-exec
// myself" is the standard supervisor idiom, so this is an ordinary shape.
//
// Driven through the extracted helper rather than proc_exec_replace: that
// function demands current_thread()->proc == p and performs a real TTBR0 swap,
// neither of which a unit test can honestly supply.
void test_proc_exec_drops_image_note_state(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    proc_test_link(p);

    static struct Thread th;            // BSS-zeroed
    th.magic = THREAD_MAGIC;
    th.proc  = p;

    // ARM every field the reset is supposed to drop -- and assert here that it
    // IS armed. This block is not ceremony: every post-condition below is of
    // the form "and now it is zero", which a fixture that never set it
    // satisfies perfectly. The precondition is what makes the zero a
    // measurement instead of a starting value.
    // NOTE_BIT_* are bit INDICES, not masks (NOTE_BIT_INTERRUPT is 0u) -- the
    // shift is required. Assigning the bare constant sets the mask to ZERO,
    // which the precondition below caught on this test's first run: the
    // post-condition "note_mask == 0" would otherwise have passed against a
    // mask that was never armed.
    p->handler_va  = 0x1000u;
    th.note_mask   = (1u << NOTE_BIT_INTERRUPT) | (1u << NOTE_BIT_TTY);
    th.in_handler  = true;
    // The sigtab needs a REAL allocation. Round-2 F3: this line was missing,
    // so `p->sigtab` was NULL from KP_ZERO both before and after the helper --
    // the post-condition below asserted a value that was never armed, and
    // deleting the sigtab reset from proc_exec_drop_image_state left the whole
    // suite GREEN. Executed, not argued: the sabotage was run and passed.
    // (kzalloc, not kmalloc -- it must be a real heap block because proc_free
    // releases it at teardown; the test_notes.c linux_sigign_discard fixture is
    // the pattern.)
    //
    // #254: a kzalloc'd table is ALL-DEFAULT, so "reads as default afterwards"
    // is satisfied by a table nothing ever wrote -- the same hole F3 found one
    // field over. ARM TWO ROWS, one per encoding: SIG_IGN (handler == 1) and a
    // real handler address, since viv_sigtab_note_handler discriminates on
    // exactly that boundary and a reset that cleared only one would pass a
    // single-row check.
    p->sigtab = (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    struct viv_sigtab *tab_before = p->sigtab;
    struct viv_ksigaction ign  = { .handler = VIV_SIG_IGN, .flags = 0,
                                   .restorer = 0, .mask = 0 };
    struct viv_ksigaction hand = { .handler = 0x4000u, .flags = 0,
                                   .restorer = 0, .mask = 0 };
    (void)viv_sigtab_set(p->sigtab, VIV_SIGNOTE_PIPE, &ign);
    (void)viv_sigtab_set(p->sigtab, VIV_SIGNOTE_TTY_WINCH, &hand);

    TEST_ASSERT(p->handler_va != 0,  "precondition: a handler is registered");
    TEST_ASSERT(th.note_mask != 0,   "precondition: the note mask is non-empty");
    TEST_ASSERT(th.in_handler,       "precondition: the thread is MID-HANDLER");
    TEST_ASSERT(p->sigtab != NULL,   "precondition: a Linux sigtab is installed");
    TEST_ASSERT(viv_sigtab_note_ignored(p->sigtab, VIV_SIGNOTE_PIPE),
                "precondition: the sigtab carries a SIG_IGN row");
    struct viv_ksigaction probe;
    TEST_ASSERT(viv_sigtab_note_handler(p->sigtab, VIV_SIGNOTE_TTY_WINCH, &probe),
                "precondition: the sigtab carries a real HANDLER row");

    proc_exec_drop_image_state_for_test(p, &th, p->phenotype);

    TEST_ASSERT(p->handler_va == 0,
                "exec dropped the handler entry point (an address in the old "
                "image)");
    // #254, the memory-safety half -- and the ONLY assertion that separates the
    // fix from the bug. There is NO behavioural test to write here: the
    // accessors are NULL-safe and answer "nothing ignored, no handler" for a
    // NULL table, which is EXACTLY what they answer for an all-default one. So
    // freed-and-NULLed and reset-in-place are indistinguishable at every
    // observable surface, including the ^Z fan. What differs is only whether a
    // pointer another CPU is holding stays valid -- so assert on the object.
    TEST_ASSERT(p->sigtab == tab_before,
                "#254: exec reset the disposition table IN PLACE -- the object "
                "SURVIVES. Cross-Proc readers (notes_post's SIG_IGN hook, the "
                "^Z fan's gate) hold this pointer with no lock, so freeing it "
                "here was a use-after-free READ");
    TEST_ASSERT(!viv_sigtab_note_ignored(p->sigtab, VIV_SIGNOTE_PIPE),
                "exec cleared the SIG_IGN row (the POSIX half of the reset)");
    TEST_ASSERT(!viv_sigtab_note_handler(p->sigtab, VIV_SIGNOTE_TTY_WINCH, &probe),
                "exec cleared the HANDLER row -- an address in the old image");
    TEST_ASSERT(th.note_mask == 0, "exec dropped the note mask");
    TEST_ASSERT(!th.in_handler,
                "#247: exec dropped the in-handler LATCH -- without this the "
                "new image is deaf to every note but kill");

    th.proc = NULL;                     // the static outlives proc_free
    proc_test_unlink(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// =============================================================================
// IM-2: the rfork-vs-teardown straggler close (specs/imperium.tla Fork vs
// BUGGY_STRAGGLER; IMPERIUM-DESIGN.md 11.4 G5; I-25 STRENGTHENED). A parent
// whose group_exit_msg is set -- by the legate sweep, a kill, an exit_group --
// cannot publish a child: rfork_internal re-checks the flag under the
// g_proc_table_lock hold that links the child, fails, and rolls the built
// child (Proc + its never-readied Thread) back. Driven through the REAL rfork
// from a real child Proc: the test thread flags it under the table lock exactly
// as the sweep would (proc_group_terminate), then releases it to fork. The
// unflagged twin is the positive control one variable away, and both report
// their thread / child counts so the rollback's completeness is measured, not
// assumed. (The child is a kernel-entry Proc, so the flag never kills it at an
// EL0 tail; it exits on its own.)
// =============================================================================

enum { STRAG_CLEAN = 1, STRAG_FLAGGED = 2 };
static struct Proc *volatile g_strag_child_proc;
static volatile int          g_strag_phase;   // 0 -> 1 (child up) -> 2 (go) -> 3 (done)
static volatile int          g_strag_rc;
static volatile unsigned     g_strag_threads_after;
static volatile unsigned     g_strag_kids_after;

static void strag_grandchild(void *arg) {
    (void)arg;
    exits("ok");
}

static void strag_child(void *arg) {
    (void)arg;
    struct Thread *t = current_thread();
    if (!t || !t->proc) extinction("strag_child: no proc");
    struct Proc *p = t->proc;
    __atomic_store_n(&g_strag_child_proc, p, __ATOMIC_RELEASE);
    __atomic_store_n(&g_strag_phase, 1, __ATOMIC_RELEASE);
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_strag_phase, __ATOMIC_ACQUIRE) == 2);
    int rc = rfork(RFPROC, strag_grandchild, NULL);
    if (rc > 0) {
        int st = -1;
        (void)wait_pid(&st);
    }
    g_strag_rc            = rc;
    g_strag_threads_after = __atomic_load_n(&p->thread_count, __ATOMIC_ACQUIRE);
    g_strag_kids_after    = __atomic_load_n(&p->child_count, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_strag_phase, 3, __ATOMIC_RELEASE);
    exits("ok");
}

static void strag_run(int role) {
    __atomic_store_n(&g_strag_child_proc, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_strag_phase, 0, __ATOMIC_RELEASE);
    g_strag_rc = -99; g_strag_threads_after = 99u; g_strag_kids_after = 99u;

    int pid = rfork(RFPROC, strag_child, NULL);
    TEST_ASSERT(pid > 0, "strag child rfork");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_strag_phase, __ATOMIC_ACQUIRE) == 1);

    if (role == STRAG_FLAGGED) {
        struct Proc *cp = __atomic_load_n(&g_strag_child_proc, __ATOMIC_ACQUIRE);
        TEST_ASSERT(cp != NULL, "child published its Proc");
        irq_state_t s = proc_table_lock_acquire();
        proc_group_terminate(cp, NOTE_SIG_KILL, "im2 straggler test");   // what the sweep does
        proc_table_lock_release(s);
    }
    __atomic_store_n(&g_strag_phase, 2, __ATOMIC_RELEASE);
    TEST_YIELD_UNTIL(__atomic_load_n(&g_strag_phase, __ATOMIC_ACQUIRE) == 3);

    int status = -42;
    int reaped = wait_pid(&status);
    TEST_EXPECT_EQ(reaped, pid, "reaped the strag child");
}

void test_proc_rfork_refused_while_terminating(void) {
    // Positive control first: an unflagged parent forks, reaps, reports.
    strag_run(STRAG_CLEAN);
    TEST_ASSERT(g_strag_rc > 0, "clean parent: rfork succeeds");
    TEST_EXPECT_EQ((int)g_strag_threads_after, 1, "clean parent: one thread after");
    TEST_EXPECT_EQ((int)g_strag_kids_after, 0, "clean parent: grandchild reaped");

    // The straggler close: the SAME parent shape, flagged under the table lock
    // before it forks -> the rfork fails, and nothing of the built child
    // survives (its Thread unlinked, its Proc never published).
    strag_run(STRAG_FLAGGED);
    TEST_EXPECT_EQ(g_strag_rc, -1, "terminating parent: rfork REFUSED");
    TEST_EXPECT_EQ((int)g_strag_threads_after, 1,
                   "terminating parent: the rolled-back child's thread is gone");
    TEST_EXPECT_EQ((int)g_strag_kids_after, 0,
                   "terminating parent: no child was published");
}

// =============================================================================
// The table walks spend no stack per tree level. Nothing bounds the tree's
// depth -- PROC_CHILD_MAX caps a parent's children, not its descendants -- so an
// EL0 chain a few hundred deep carried a recursive walk past the 16 KiB kernel
// stack into its guard, from any /proc lookup. This chain is thousands deep: a
// walker spending even 16 bytes a level faults on it.
// =============================================================================

#define WALK_CHAIN_DEPTH 2048

struct walk_chain_seen {
    int first_pid, last_pid;   // the chain's two ends
    int first_at, last_at;     // the visit index of each, -1 until seen
    int visits;
};

static int walk_chain_cb(struct Proc *p, void *arg) {
    struct walk_chain_seen *s = arg;
    if (p->pid == s->first_pid) s->first_at = s->visits;
    if (p->pid == s->last_pid)  s->last_at  = s->visits;
    s->visits++;
    return 0;
}

void test_proc_walk_deep_chain(void) {
    // In test scratch: WALK_CHAIN_DEPTH pointers are a whole kernel stack.
    struct Proc **chain = test_scratch(WALK_CHAIN_DEPTH * sizeof(struct Proc *));
    TEST_ASSERT(chain != NULL, "the chain's pointer array");
    int built = 0;
    struct Proc *parent = kproc();
    while (built < WALK_CHAIN_DEPTH) {
        struct Proc *p = proc_alloc();
        if (!p) break;
        proc_test_link_child(parent, p);
        chain[built++] = p;
        parent = p;
    }

    struct walk_chain_seen s = { -1, -1, -1, -1, 0 };
    bool found_deepest = false;
    if (built == WALK_CHAIN_DEPTH) {
        s.first_pid = chain[0]->pid;
        s.last_pid  = chain[built - 1]->pid;
        (void)proc_for_each(walk_chain_cb, &s);
        found_deepest = proc_find_by_pid(s.last_pid) == chain[built - 1];
    }

    // Deepest first: proc_free refuses a Proc that still has children.
    for (int i = built - 1; i >= 0; i--) {
        proc_test_unlink(chain[i]);
        chain[i]->state = PROC_STATE_ZOMBIE;
        proc_free(chain[i]);
        chain[i] = NULL;
    }

    TEST_EXPECT_EQ(built, WALK_CHAIN_DEPTH, "the whole chain was allocated");
    TEST_ASSERT(s.first_at >= 0 && s.last_at >= 0,
                "proc_for_each reached both ends of the chain");
    TEST_EXPECT_EQ(s.last_at - s.first_at, WALK_CHAIN_DEPTH - 1,
                   "pre-order visits the chain's links one after another");
    TEST_ASSERT(found_deepest, "proc_find_by_pid finds the deepest link");
}

// A small branched tree pins the order and the early exit. A parent's list
// takes each new child at its FRONT, so linking B then C under A gives A's
// children as C, B, and the pre-order is A C E B D.
enum { WALK_A, WALK_B, WALK_C, WALK_D, WALK_E, WALK_NODES };

struct walk_order {
    int pids[WALK_NODES];
    int seq[WALK_NODES + 1];   // node indices in visit order (one spare slot)
    int n;
    int stop_at;               // the node whose visit returns 7; -1 for none
};

static int walk_order_cb(struct Proc *p, void *arg) {
    struct walk_order *w = arg;
    for (int i = 0; i < WALK_NODES; i++) {
        if (p->pid != w->pids[i]) continue;
        if (w->n <= WALK_NODES) w->seq[w->n++] = i;
        return i == w->stop_at ? 7 : 0;
    }
    return 0;
}

void test_proc_walk_preorder_and_early_exit(void) {
    struct Proc *t[WALK_NODES] = { 0 };
    int made = 0;
    while (made < WALK_NODES && (t[made] = proc_alloc()) != NULL) made++;

    struct walk_order full = { .stop_at = -1 };
    struct walk_order cut  = { .stop_at = WALK_E };
    int full_rv = -1, cut_rv = -1;
    if (made == WALK_NODES) {
        proc_test_link_child(kproc(), t[WALK_A]);
        proc_test_link_child(t[WALK_A], t[WALK_B]);
        proc_test_link_child(t[WALK_A], t[WALK_C]);
        proc_test_link_child(t[WALK_B], t[WALK_D]);
        proc_test_link_child(t[WALK_C], t[WALK_E]);
        for (int i = 0; i < WALK_NODES; i++) full.pids[i] = cut.pids[i] = t[i]->pid;
        full_rv = proc_for_each(walk_order_cb, &full);
        cut_rv  = proc_for_each(walk_order_cb, &cut);
        // Leaves first, so no Proc is unlinked while it still has children.
        static const int unlink_order[WALK_NODES] = { WALK_D, WALK_E, WALK_B, WALK_C, WALK_A };
        for (int k = 0; k < WALK_NODES; k++) proc_test_unlink(t[unlink_order[k]]);
    }
    for (int i = 0; i < made; i++) {
        t[i]->state = PROC_STATE_ZOMBIE;
        proc_free(t[i]);
    }

    TEST_EXPECT_EQ(made, WALK_NODES, "the tree was allocated");
    TEST_EXPECT_EQ(full_rv, 0, "a walk no callback stops returns 0");
    TEST_EXPECT_EQ(full.n, WALK_NODES, "the walk visits each node once");
    static const int want[WALK_NODES] = { WALK_A, WALK_C, WALK_E, WALK_B, WALK_D };
    for (int k = 0; k < WALK_NODES; k++)
        TEST_EXPECT_EQ(full.seq[k], want[k], "pre-order is A C E B D");
    TEST_EXPECT_EQ(cut_rv, 7, "the stopping callback's value is what the walk returns");
    TEST_EXPECT_EQ(cut.n, 3, "the walk stops at E: A, C, E, and neither B nor D");
}

// ARCH 7.9.1 part B: only a kill that finds the Proc already terminating forces
// its final close. The first kill, an exit_group, and every termination that is
// not a kill (a hangup, EXITKILL, a legate scope's end: the string wrapper)
// leave the close orderly. A confined Proc's is forced by the first of either, and by
// neither its own exit nor a hangup. Threadless Procs: the bare calls are sound because
// the peer walk and its wakes have nothing to reach.
void test_proc_kill_forces_final_close(void) {
    struct Proc *a = proc_alloc();
    struct Proc *b = proc_alloc();
    struct Proc *c = proc_alloc();
    TEST_ASSERT(a && b && c, "proc_alloc x3");

    (void)smp_resched_asked_for_test();
    proc_group_kill(a);
    const u32 kicks = smp_resched_asked_for_test();
    bool a_first  = (__atomic_load_n(&a->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;
    const char *a_msg = __atomic_load_n(&a->group_exit_msg, __ATOMIC_ACQUIRE);
    proc_group_kill(a);
    bool a_second = (__atomic_load_n(&a->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;

    proc_group_terminate_code(b, 0, "ok");           // an exit_group(0)
    proc_group_terminate(b, NOTE_SIG_HUP, "hangup");
    bool b_other  = (__atomic_load_n(&b->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;
    proc_group_kill(b);
    bool b_kill   = (__atomic_load_n(&b->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;
    int  b_code   = b->group_exit_code;

    proc_group_terminate(c, NOTE_SIG_KILL, "killed");
    proc_group_terminate(c, NOTE_SIG_KILL, "killed");
    bool c_wrap   = (__atomic_load_n(&c->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;

    // An exits() close sets no group_exit_msg: the final-close mark is what
    // makes its first kill find it terminating. The control is a hangup.
    struct Proc *d = proc_alloc();
    struct Proc *e = proc_alloc();
    TEST_ASSERT(d && e, "proc_alloc x2");
    __atomic_or_fetch(&d->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    __atomic_or_fetch(&e->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    proc_group_kill(d);
    bool d_closing = (__atomic_load_n(&d->proc_flags, __ATOMIC_ACQUIRE) &
                      PROC_FLAG_EXIT_CLOSE_FORCED) != 0;
    proc_group_terminate(e, NOTE_SIG_HUP, "hangup");
    bool e_hangup  = (__atomic_load_n(&e->proc_flags, __ATOMIC_ACQUIRE) &
                      PROC_FLAG_EXIT_CLOSE_FORCED) != 0;

    struct Proc *f = proc_alloc();
    struct Proc *g = proc_alloc();
    TEST_ASSERT(f && g, "proc_alloc x2");
    f->territory = territory_alloc();
    g->territory = territory_alloc();
    TEST_ASSERT(f->territory && g->territory, "territory_alloc x2");
    proc_confine(f);
    proc_confine(g);
    proc_group_terminate_code(f, 0, "ok");
    proc_group_terminate(f, NOTE_SIG_HUP, "hangup");
    bool f_exit   = (__atomic_load_n(&f->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;
    proc_group_terminate(f, NOTE_SIG_KILL, "launcher exited");
    bool f_ended  = (__atomic_load_n(&f->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;
    int  f_code   = f->group_exit_code;
    proc_group_kill(g);
    bool g_first  = (__atomic_load_n(&g->proc_flags, __ATOMIC_ACQUIRE) &
                     PROC_FLAG_EXIT_CLOSE_FORCED) != 0;

    a->state = b->state = c->state = d->state = e->state = PROC_STATE_ZOMBIE;
    f->state = g->state = PROC_STATE_ZOMBIE;
    proc_free(a);
    proc_free(b);
    proc_free(c);
    proc_free(d);
    proc_free(e);
    proc_free(f);
    proc_free(g);

    TEST_EXPECT_EQ(kicks, 1u, "a kill kicks the other CPUs, where a thread of its Proc may run");
    TEST_ASSERT(a_msg && a_msg[0] == 'k', "a kill terminates as \"killed\"");
    TEST_ASSERT(!a_first, "the first kill leaves the final close orderly");
    TEST_ASSERT(a_second, "a kill that finds it terminating forces it");
    TEST_ASSERT(!b_other, "a hangup after an exit does not force it");
    TEST_ASSERT(b_kill, "a kill after an exit forces it");
    TEST_ASSERT(!f_exit, "a confined Proc's own exit is orderly, a hangup after it too");
    TEST_ASSERT(f_ended && f_code == 0, "its launcher's end forces it, and the exit's code stands");
    TEST_ASSERT(g_first, "so does its first kill");
    TEST_EXPECT_EQ(b_code, 0, "and the exit's code stands");
    TEST_ASSERT(!c_wrap, "a second termination through the wrapper never forces");
    TEST_ASSERT(d_closing, "a first kill that finds the final close under way forces it");
    TEST_ASSERT(!e_hangup, "a hangup that finds it does not");
}

// The threads of a Proc build an image one at a time: who waits for the turn has it when it is
// given back, and nothing else would tell it.
static volatile u32  g_turn_step;
static volatile bool g_turn_exited;

static void turn_entry(void) {
    g_turn_step = 1u;
    if (proc_exec_turn_take(kproc()) == 0) {
        g_turn_step = 2u;
        proc_exec_turn_give(kproc());
    }
    test_kthread_park_terminal(&g_turn_exited);
}

void test_proc_exec_turn_is_handed_on(void) {
    TEST_EXPECT_EQ(proc_exec_turn_take(kproc()), 0, "the turn is free");
    g_turn_step   = 0u;
    g_turn_exited = false;
    struct Thread *t = test_kthread_create(turn_entry);
    if (!t) proc_exec_turn_give(kproc());
    TEST_ASSERT(t != NULL, "a second thread");
    ready(t);
    TEST_YIELD_UNTIL_SOFT(g_turn_step == 1u && !poll_waiter_list_empty(&kproc()->exec_waiters) &&
                          __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING);
    const bool waits = g_turn_step == 1u && !poll_waiter_list_empty(&kproc()->exec_waiters) &&
                       __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
    proc_exec_turn_give(kproc());
    TEST_YIELD_UNTIL_SOFT(g_turn_exited);
    const bool had = g_turn_exited && g_turn_step == 2u;
    if (!g_turn_exited) poll_waiter_list_wake(&kproc()->exec_waiters);
    if (!test_kthread_join_free(t, &g_turn_exited)) return;
    TEST_ASSERT(waits, "it sleeps while the turn is taken");
    TEST_ASSERT(had, "given back, the turn is its own");
}

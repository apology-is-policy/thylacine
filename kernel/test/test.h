// In-kernel test harness — minimal at v1.0.
//
// Lives at kernel/test/. Each test is a void(void) function registered
// in g_tests[]. test_run_all walks the array, runs each, prints
// PASS/FAIL per test. The harness is freestanding-friendly (no
// constructors, no linker sections), trades a tiny bit of manual
// registration for predictable behavior in the kernel environment.
//
// Tests cover **stable leaf APIs only**: pure functions, DTB-parser
// surfaces, allocator smoke flows. Internal-data-structure invariants
// (buddy free-list shape, SLUB partial-list discipline) are tested
// implicitly via the smoke flows; explicit invariant tests would need
// rewriting as those subsystems evolve, so we defer them. Phase 2's
// process / handle / BURROW surfaces will get their own tests when the
// APIs stabilize.
//
// Per CLAUDE.md "test what is stable" guidance + the user's directive
// to avoid premature rewriting.
//
// Future evolution (P1-I and beyond):
//   - Host-side test target (compile leaf modules with -fsanitize).
//   - 10000-iteration alloc/free leak check.
//   - TLA+ specs gate-tied per ARCH §25.2.

#ifndef THYLACINE_KERNEL_TEST_H
#define THYLACINE_KERNEL_TEST_H

#include <thylacine/types.h>
#include <thylacine/spinlock.h>   // ARCH 8.12: TEST_SYSCALL_DISPATCH's mask-only bracket
#include "test_registry.h"         // every registered test, declared once
#include "../../arch/arm64/timer.h" // timer_now_ns, for TEST_YIELD_UNTIL

struct test_case {
    const char *name;       // human-readable identifier
    void (*fn)(void);       // test body; calls TEST_ASSERT / TEST_FAIL
    bool failed;            // set by the harness if the test fails
    const char *fail_msg;
};

// Sentinel-terminated array of all tests. Defined in kernel/test/test.c.
// New tests are added by extending the array (no constructors needed).
extern struct test_case g_tests[];

// Select an unused synthetic SPI, excluding MSI, active claims and firmware
// interrupt properties. UINT32_MAX means this topology has no test vector.
u32 test_irq_choose_spi(void);

// Run every test in g_tests[]. Reports per-test PASS/FAIL on UART.
// Sets each test_case's failed / fail_msg fields for post-run inspection.
void test_run_all(void);

// True iff every test in g_tests[] passed. Use after test_run_all to
// gate the boot path — boot_main calls this and extinctions if false.
bool test_all_passed(void);

// Number of tests that ran + count of passes / failures.
unsigned test_total(void);
unsigned test_passed(void);
unsigned test_failed(void);

// Called from inside a test_case's fn to report a failure. Sets
// the current test's failed flag and stashes the message; caller
// should `return` immediately afterward (the TEST_ASSERT macro does
// this for you).
void test_fail(const char *msg);

// Called from inside a test_case's fn to record a non-fatal warning.
// Logs a [SOFT-WARN] line and bumps the soft-warn counter; does NOT
// fail the test. Use via TEST_SOFT_WARN, never directly to soften a
// correctness check.
void test_soft_warn(const char *msg);

// Count of soft-warns recorded during the last test_run_all. Surfaced
// in the boot summary so host throttling is visible without failing CI.
unsigned test_soft_warns(void);

// A skipped test is neither passed nor failed: it logs a [skip] line and the
// boot summary counts it. There is deliberately no bare skip call -- a test
// skips only through a helper that first proves the configuration permits the
// absence (test_requires and its wrappers, test_image_lookup), and
// tools/test.sh refuses a [skip] line of any other shape, and a skip of
// anything its own configuration attaches. A test must never return early on
// a configuration it does not have without one of these.

// Count of tests skipped during the last test_run_all.
unsigned test_skipped(void);

// Look up a file in the boot ramfs that ships whenever `key` does. Returns 0
// with the blob. A miss returns -1 after FAILING the test when the image
// carries `key` -- a stale ramfs would otherwise pass by skipping -- and after
// skipping it when the image carries neither.
int test_image_lookup(const char *path, const char *key, const void **blob, size_t *size);

// A probe binary: ships whenever the image carries userspace (bin/joey). A
// userspace-less image fails the suite anyway
// (test_devramfs_live_bin_holds_the_programs); the skip keeps that one cause
// from reading as a failure per probe.
int test_probe_lookup(const char *path, const void **blob, size_t *size);

// A heap buffer the runner owns, at least 16-byte aligned, so a large test
// buffer costs the kernel image nothing (every static counts against its
// window, ARCH 6.2). Valid until the test returns; the runner frees it once no
// child is left to read it, and otherwise holds it for good. Hand it to a forked
// child only, never to a kernel thread that can outlive the test. NULL, with the
// test failed, when the heap refuses or the test already holds
// TEST_SCRATCH_MAX.
#define TEST_SCRATCH_MAX 8u
void *test_scratch(size_t n);

// What a scripted 9P server answers to Tversion, Tattach and Twalk (every walked name
// is a file with P9_QTPOLL, the first at path 0x10), and a reply that is a header
// alone. The frame's length, or -1. Bodies in test_dev9p.c.
int test_p9_handshake_reply(const u8 *req, size_t req_len, u8 type, u16 tag,
                            u8 *resp, size_t resp_cap);
int test_p9_header_reply(u8 *resp, size_t cap, u8 type, u16 tag);

// A zeroed heap block for a fixture a kernel thread may still reach after its
// test returns (the case test_scratch bars): kept for the life of the kernel,
// as a static would be, at no cost to the image. `slot` is the file's pointer:
// the first call publishes a block there, every later call returns it. Never
// NULL: the heap refusing a fixture is an extinction, since no test that
// shares it could run.
void *test_fixture(void **slot, size_t n);

// test_probe_lookup, then a copy into test scratch: a ramfs file's bytes are
// only 4-byte aligned, and the ELF loader wants more. -1 as test_probe_lookup;
// -2 when the binary is present but could not be staged (the test is failed).
int test_probe_stage(const char *path, const void **blob, size_t *size);

// What a test needs from the machine, named by the bootargs word the launcher
// (tools/run-vm.sh) adds once per instance it attached: thylacine.virtio-<kind>
// per virtio-mmio device, thylacine.virtio-pci-<kind> per virtio PCI function,
// thylacine.smp for more than one CPU, thylacine.msi for an MSI controller it
// knows the machine has. `nth` is the instance the test needs (0 = the first).
// Returns true when that instance is present. Absent and declared: FAILS the
// test. Absent and undeclared: a counted skip, since this configuration lacks
// it. Present and undeclared: FAILS the test when `exact` (the launcher
// declares every instance of that kind, so it attached what it did not
// declare); a kind the launcher can leave undeclared passes exact = false.
bool test_requires(bool present, const char *token, u32 nth, bool exact, const char *absent);

// What QEMU's virt machine always has and another board may lack: a PCI bridge,
// virtio-mmio slots, a clock chip. Returns true when `present`. Absent on virt:
// FAILS the test, for the kernel missed it there. Absent on any other board: a
// counted skip. A test that holds for virt alone passes test_on_virt().
bool test_board_has(bool present, const char *what);
bool test_on_virt(void);

// The virtio-mmio device a test drives (test_requires, exact). QEMU's virt
// machine always has 32 slots and an empty one reads DeviceID 0, so only the
// launcher knows what it attached. Returns the device, or NULL.
struct virtio_mmio_dev;
struct virtio_mmio_dev *test_virtio_device(u32 device_id, const char *token);

// Has a strong source seeded the kernel CSPRNG? An unseeded pool FAILS the
// test: the boot refuses userspace on one before the suite runs (vote 18), so
// reaching here unseeded means a seeding bug or a refusal that moved.
bool test_strong_entropy(void);

// Convenience macros. TEST_ASSERT short-circuits the current test on
// failure (returns from the test_case's fn). TEST_EXPECT_EQ is a
// thin wrapper that stringifies operands for a more useful message.
#define TEST_ASSERT(cond, msg)                                  \
    do {                                                        \
        if (!(cond)) {                                          \
            test_fail(msg);                                     \
            return;                                             \
        }                                                       \
    } while (0)

#define TEST_EXPECT_EQ(a, b, msg) TEST_ASSERT((a) == (b), msg)
#define TEST_EXPECT_NE(a, b, msg) TEST_ASSERT((a) != (b), msg)

// TEST_SOFT_WARN: a host-fragility budget that must NOT fail the boot. On a
// false cond it logs a [SOFT-WARN] line and CONTINUES (the test still passes).
// Use ONLY for host-timing budgets (e.g. a QEMU-emulation latency ceiling)
// where a miss means "the host was throttled," not "the kernel is broken" --
// a hard TEST_ASSERT there extincts the boot (boot_main gates on
// test_all_passed) and thereby MASKS any real fault that would surface later
// in the SAME boot (the #860 class lived in the post-test production bringup;
// SMP-REVIEW-FINDINGS section 7d). NEVER use it to soften a correctness check.
#define TEST_SOFT_WARN(cond, msg)         \
    do {                                  \
        if (!(cond)) test_soft_warn(msg); \
    } while (0)

// Terminal park + reap for in-kernel test kthreads (#108/#109). A helper
// kthread that has finished its work cannot exits()/thread_exit_self (those
// extinct from kproc) and must not bare-return (the trampoline WFE-spins).
//
//   test_kthread_park_terminal: the kthread parks TERMINALLY -- it transitions
//   to THREAD_EXITING (never re-enqueued -> never RUNNABLE -> never work-stolen
//   -> never busy-spins a CPU; replaces the leak-prone `for (;;) sched()`),
//   publishes *exited (RELEASE), then sched()s away permanently. Never returns.
//   `*exited` must be reset to false before the kthread is run.
//
//   test_kthread_join_free: the joiner waits until *exited is published
//   (ACQUIRE pairs with the park's RELEASE -> thread_free's not-RUNNING gate is
//   guaranteed), then reclaims t (its on_cpu spin covers the switch-away). It
//   answers false, freeing nothing, when the wait expires: t may still be
//   running, so its caller must free nothing t uses.
//
// Bodies in kernel/test/test.c.
struct Thread;
void test_kthread_park_terminal(volatile bool *exited);
__attribute__((warn_unused_result))
bool test_kthread_join_free(struct Thread *t, volatile bool *exited);
// Frees a kernel thread a test readied: claimed off its run tree first, or
// exited, or never readied. One that is running, or asleep without having
// exited, is not freed: false, the test failed, and the sweep judges it.
bool test_kthread_claim_free(struct Thread *t);
// The pool with room for `pages` more at the most, until test_pool_back: false when another thread moved
// one of its counts meanwhile, or what is charged to it is not what it was, since what others gave back
// or took was room or took some, and the test does it again.
#define TEST_POOL_TRIES 100u
void test_pool_leave(u32 pages);
__attribute__((warn_unused_result))
bool test_pool_back(void);
// The same for a test that has others move them: how often they did.
u32 test_pool_back_moves(void);
// The pool's charges by a test's own steps: what is charged at its first call, and after that only what
// the thread that made it adds and takes, a park included, and each that said pool_own_helps. What
// others do to the pool meanwhile is not in it, so a test compares with this and not with
// capacity_pool_charged(). The pages of a thread made meanwhile come back with it, whoever frees it.
// test_pool_leave and test_pool_back start it anew.
u32 test_pool_own(void);
// What the whole pool has left at this moment, whoever has the rest: what a test parks to fill it. Asked
// right before that, behind test_pool_own(): the pool is full where that is as much more.
u32 test_pool_room(void);
// The ledger's share and the pool, read while both held still; false when they never agreed.
bool test_ledger_settled(u64 *ledger, u32 *pool);
// The calling thread works for the test, from here on.
void pool_own_helps(void);
// The same for a thread that some of its tests count and others do not.
void pool_own_helps_who_counts(void);
// Every block of 2 to the `least` pages and more there is, outside the pool, and all of them back.
struct page;
struct page *test_hoard(unsigned least);
void test_hoard_back(struct page *all);
// Does a long syscall give its CPU away? test_beside_start, called inside it by a
// thread that exits when its test is over, marks the caller as in a syscall, queues
// a kernel thread on its CPU, pins both there and asks for the CPU, as the tick would
// when the caller's slice is up. Nothing preempts a syscall and no peer may take a
// pinned thread, so test_beside_ran turns true only when the caller has yielded.
// test_beside_end joins the thread; false if it never ran. test_beside_does, before the
// start, says what the thread does once it has run; it may offer the CPU itself.
void test_beside_does(void (*does)(void));
bool test_beside_start(void);
bool test_beside_ran(void);
bool test_beside_end(void);
// The join for a caller whose next steps free what t uses: on expiry the
// caller returns, and the runner's sweep is left with t.
#define TEST_KTHREAD_JOIN(t, exited)                                        \
    do { if (!test_kthread_join_free((t), (exited))) return; } while (0)

// A kernel thread for a test: a thread of kproc, which never dies, so nothing
// can kill it. Each create enters it on the runner's list, which it leaves when
// it is freed by any path (thread_release's test hook, test_kthread_forget in
// thread.h). After every test the runner's sweep takes each one left that has
// exited or never ran off the list, and off every run tree, reddening its
// test; it frees none, since a fixture may still hold one and free it later.
// It stops the suite at one still running or asleep. Every kproc thread under
// kernel/test is made here (tools/check-test-dying-slots.py, at build time).
struct Proc;
struct Thread *test_kthread_create(void (*entry)(void));
struct Thread *test_kthread_create_with_arg(void (*entry)(void *), void *arg);
struct Thread *test_kthread_create_for(struct Proc *owner, void (*entry)(void *),
                                       void *arg);
// For a thread that only thread_switch enters, before the first switch into it (or
// by the thread, on arrival): no tick preempts it. A tick that did would put it on a
// run tree. A peer may take it from there, and with it the test's own pinned thread
// at the switch home; and thread_free refuses a thread a tree has held.
void test_thread_direct(struct Thread *t);
// The calling thread as a thread of `p`, until test_back. A switch installs the
// root of the Proc its thread is in, and nothing installs a kernel thread's own
// again, so one in between would leave the runner on the page tables of a Proc its
// test goes on to free. Interrupts stay masked, so no tick makes one, and nothing
// called in between may sleep.
struct test_lent { struct Proc *own; irq_state_t irq; };
struct test_lent test_lend(struct Proc *p);
void test_back(struct test_lent l);
u32 test_kthreads_listed(void);
// The runner's check (test_run_all, after test_dying_sweep). Returns the test
// that started a thread still running or asleep, with *why saying which, and
// touches no thread then; NULL to go on. *swept names a test whose thread it
// took off the list. Either out pointer may be NULL.
const char *test_kthread_sweep(const char **why, const char **swept);
// Before that sweep, when a kernel thread is still live: every listed thread
// queued and never run comes off its run tree, then each suite's ender lets its
// threads' waits go (test_registry.h). Returns how many it found never run.
u32 test_kthreads_end(void);

// The same pair for a thread of a user Proc (not kproc). The resume path of its
// last switch-out frees it (ARCH 7.3.2), so the joiner never touches the
// Thread: it waits for *exited, then for `tid` (read before the thread was
// readied) to leave p's list. Each park extincts in the other's kind of Proc,
// so a mismatched pair fails at once rather than freeing a thread twice.
struct Proc;
void test_thread_park_terminal(volatile bool *exited);
void test_thread_join_reaped(struct Proc *p, int tid, volatile bool *exited);
// The joined thread is p's last: wait for *exited, then for p to hold none.
void test_thread_join_last(struct Proc *p, volatile bool *exited);
// Under p->threads_lock: is `tid` still on p's list? And does p hold no thread
// at all (every one freed), the precondition of a fixture's proc_free?
bool test_proc_holds_tid(struct Proc *p, int tid);
bool test_proc_threads_freed(struct Proc *p);
// Free a fixture Proc only once it holds no thread. A join that timed out leaks
// it, so the test reports its own FAIL instead of proc_free's extinction ending
// the suite.
void test_proc_free_drained(struct Proc *p);

// A file of a 9P session over `cn` with no server behind it: only the handshake is answered,
// from a script. The transport and the client are the caller's to end, the client when *ready.
struct p9_client;
struct p9_srvconn_transport;
struct Spoor;
struct SrvConn;
struct Spoor *test_srv_file(struct SrvConn *cn, struct p9_client *cl,
                            struct p9_srvconn_transport *tr, bool *ready);

// Only a test rewrites a Proc's account: SHARED-MEMORY-ACCOUNTING.md section 4 keeps it for
// the Proc's life. Takes a reference of its own, and only on a Proc that holds nothing yet.
struct MemoryAccount;
void test_proc_adopt(struct Proc *p, struct MemoryAccount *a);
// The same with a new account that only p refers to, so that what p's claims cost can be
// read on it. False when there is no memory for one.
bool test_proc_own_account(struct Proc *p);
// The pages that the claims on p's account cost.
u64 test_proc_retains(struct Proc *p);
// A buffer that somebody pays for: a driver's, or a surface where the devices of a board have memory of
// their own, for a driver's costs nobody anything there (mm/devmem.h). Nor is anybody told a surface's
// address there, so that `maps` says whether SYS_DMA_MAP did it.
struct KObj_DMA;
struct KObj_DMA *test_paid_buffer(u64 size);
bool test_paid_buffer_maps(struct Proc *p, s64 h, u64 at, u32 prot);

// Everything the retention claims have out, and the refunds nobody had paid for. The suite
// runs alone, so what differs across one test is that test's. An account costs the root a
// page of CLASS_META until its last reference goes, which is how `accounts` counts them.
struct test_retained { u64 units, members, holds, unpaired, accounts; };
struct test_retained test_retained_now(void);

// `call` gives memory of `length` bytes that is there, `undo` ends it. With a page budget of
// exactly what it costs p's space, every page has its leaf; with fewer, down to none for its
// page tables, it answers -T_E_NOMEM and nothing has changed. NULL, or what is not so.
struct Proc;
const char *test_comes_with_its_leaves(struct Proc *p, s64 (*call)(void *), void (*undo)(void *, u64),
                                       void *arg, u64 length, bool write);
// A page that p attaches and keeps: what it attaches next lies beside it and finds the page
// tables there, so that a count which follows is of memory alone.
bool test_tables_first(struct Proc *p);
// The last-level entry for `vaddr`, 0 without a table for it.
u64 test_user_leaf(paddr_t pgtable_root, u64 vaddr);
bool test_retained_same(const struct test_retained *was);

// A user-Proc fixture thread is freed at its last switch-out (ARCH 7.3.2), so
// once readied it is read by tid under its Proc's threads_lock, never through
// the pointer its create returned. present is false once it has been freed.
struct Rendez;
struct Thread;
struct test_thread_view {
    bool           present;
    int            state;            // enum thread_state
    struct Rendez *blocked_on;
    bool           on_debug_rendez;  // blocked_on is its own debug_rendez
    u64            nsched;           // dispatch count: moves at a switch-in only
    u64            sleep_deadline;   // of its last sleep that had one, in counter units
};
struct test_thread_view test_thread_view(struct Proc *p, int tid);
bool test_thread_sleeping(struct Proc *p, int tid);   // present and SLEEPING
// The caller holds p->threads_lock: p's thread tid, or NULL once it is freed.
struct Thread *test_thread_by_tid_locked(struct Proc *p, int tid);
// Wake what tid sleeps on -- its rendez_blocked_on, read under its wait_lock
// inside p->threads_lock (the death cascade's order) -- or, with `debug`, its
// own debug_rendez. A freed thread has nothing to wake.
void test_thread_wake(struct Proc *p, int tid, bool debug);

// A thread of a fresh Proc -- not kproc, which never dies -- for tests of what
// a dying thread does. test_dying_kill kills it the way the group-terminate
// cascade kills each peer (group_exit_msg, then a wake of the Rendez it sleeps
// on, read under its wait_lock), without the cascade's broadcast IPI, which
// would wake the idle secondaries (test_rendez_death_interrupts_sleep). A
// reap that times out frees nothing: the thread may still be running.
// A slot has static storage (tools/check-test-dying-slots.py, at build time):
// test_dying_start enters it on the runner's list for the rest of the boot, and
// after every test the runner's sweep ends and reaps any thread still in it
// (test_dying_sweep). Bodies in kernel/test/test.c.
struct test_dying {
    struct Proc   *proc;       // NULL until started, and again once reaped
    const char    *owner;      // the test that started it, for the sweep's report
    int            tid;        // the thread, read by tid (test_thread_view)
    void         (*fn)(void *arg);
    void          *arg;
    volatile bool  done;       // fn returned (RELEASE)
    volatile bool  exited;     // parked terminally (RELEASE)
    u32            kstack;     // its kernel-stack depth when fn returned
};
bool test_dying_start(struct test_dying *d, void (*fn)(void *arg), void *arg,
                      bool dead_now);
bool test_dying_parked(const struct test_dying *d);
// The slot's thread, read under its Proc's threads lock: it is freed at its last
// switch-out, so a test never keeps a pointer to it. test_dying_is compares t
// with it (t is never read); both are false/empty once it is gone.
bool test_dying_is(const struct test_dying *d, const struct Thread *t);
struct test_thread_view test_dying_view(const struct test_dying *d);
bool test_dying_done(const struct test_dying *d);
void test_dying_kill(struct test_dying *d);
void test_dying_reap(struct test_dying *d);
// The runner's sweep (test_run_all calls it after every test): ends and reaps
// every thread a test left unreaped, waiting softly. Returns the test that
// started one it could not end and reap, or one no suite claims, with *why
// saying which; NULL to go on. *swept names a test that left a claimed thread
// the sweep did reap. Either out pointer may be NULL.
const char *test_dying_sweep(const char **why, const char **swept);

// A thread of a fresh Proc blocked in a kernel wait that a Linux call on
// signal(7)'s list reaches, and a caught interrupt posted to its Proc (ARCH
// 8.8.3). The thread runs `call` with note_interruptible set, as the vivarium
// dispatcher sets it for a listed call. test_caught_run posts once the call
// blocks -- or before the thread starts, with `pre_post` -- and reports what
// the note did. A wait that opted in returns at once (`on_post`). One that
// rode the note out ran and slept again (`rode_out`), and `release` ends it;
// it runs only when the call has not returned. `prep`, when set, runs once the
// call blocks and before the post, to move it into the wait under test.
//
// A Linux Proc catches the interrupt with a handler. The native control is
// self-managing, so the same post arms the same caught latch and only the
// phenotype differs. The post's walk wakes a wait that unwinds; a wait that
// holds (every native wait) it never wakes, so test_caught_run wakes that one
// itself after the post, and `rode_out` still shows it re-read the note. Use a fresh Proc per leg: a claim lasts until the call's
// EL0 tail, which a kernel thread never reaches. Bodies in kernel/test/test.c.
struct test_caught_leg {
    bool parked;     // the call blocked (with pre_post: with the note pending)
    bool prepped;    // `prep` moved it, or there was none
    bool posted;     // the interrupt queued and armed the caught latch
    bool on_post;    // the call returned with no release
    bool rode_out;   // the thread ran after the post and slept again
    bool joined;     // the call returned and its thread was reclaimed
    bool stranded;   // it never returned and is left asleep: keep what it uses
    long rc;         // what the call returned
    u64  until;      // when the wait it parked in ends by itself, in counter units; 0 never
};
struct Proc *test_caught_proc(bool linux_pheno);
// A territory for it, with the caller's root. proc_free drops both.
bool test_caught_root(struct Proc *p);
// Pages of `p` for a call that names its caller's memory, 0 without room. A thread
// of `p` makes the call: uaccess moves bytes with the caller's rights, for which
// kernel memory faults, and a fault at a kernel address ends the kernel. _in has
// them present before anything is counted; it runs on that thread too.
u64  test_user_pages(struct Proc *p, u64 len);
bool test_user_pages_in(u64 va, u64 len);
void test_caught_proc_free(struct Proc *p, const struct test_caught_leg *leg);
bool test_caught_post(struct Proc *p);
struct test_caught_leg test_caught_run(struct Proc *p, long (*call)(void *arg),
                                       bool (*prep)(void *arg),
                                       void (*release)(void *arg), void *arg,
                                       bool pre_post);

// The free count with every CPU's magazine returned to the buddy. phys_free_pages reads
// the buddy and then the sets, so a page that a peer moves between them meanwhile is
// counted twice or not at all: an exact round trip is over this one.
u64 test_free_pages_settled(void);

// TEST_YIELD_UNTIL(cond) — wait for a PEER-THREAD observable, bounded.
//
// The thread_create / ready / sched pattern assumes one sched() runs the peer
// to its next block. That stops being true under SMP: select_target_cpu can
// place the woken peer on ANOTHER CPU, so it is RUNNABLE but not yet dispatched
// when we resume, and an assert on its progress counter reads the pre-wake
// value. Two independent witnesses, both 1-in-10, both with the peer proven
// woken: srvconn.teardown_wakes_blocked on ubsan-smp8 (2026-07-20, runnable-dump
// showed it RUNNABLE on cpu=4) and srvconn.role_park_second_reader on
// default-smp4 (2026-07-28, state=2 == THREAD_RUNNABLE on cpu=1). The wake was
// delivered in both; only the observation was early. I-9 was never at issue.
//
// Spinning on the OBSERVABLE does not weaken the test: a genuinely LOST wake
// never satisfies `cond`, so the budget expires and the test fails.
//
// The budget is WALL-CLOCK, not an iteration count. An iteration count is the
// wrong unit here — when the run tree is empty sched() returns immediately, so
// a bounded spin can burn its whole budget in microseconds while the peer is
// still legitimately running on another CPU, converting a healthy test into a
// spurious failure. Time is what we are actually waiting on.
//
// Exhaustion FAILS, naming the condition, rather than falling through to the
// downstream assert. Falling through is how a WRONG observable stays invisible:
// the wait does nothing, the downstream assert passes on its own, and the site
// is silently racy again with no signal that the guard never guarded.
//
// `sched()` is declared by the includer (every user already calls it directly);
// timer_now_ns comes from arch/arm64/timer.h, included above.

// It is long, for it measures nothing: it ends a test whose event does not come. The thread that is
// waited for can stand as well as the waiter: on macOS one access to memory that the host had taken
// away has held a CPU for 11.5 s, and the waiter looks on meanwhile. What was slow is said all the
// same: the runner prints TOOK for a test of two seconds and more.
#define TEST_YIELD_BUDGET_NS (30ull * 1000ull * 1000ull * 1000ull)

// The timeout of a call that something else has to end: later than any wait for it gives up, so a
// call that only its timeout ends is not taken for one that was woken.
#define TEST_FAR_NS (2ull * TEST_YIELD_BUDGET_NS)
#define TEST_FAR_MS ((int)(TEST_FAR_NS / 1000000ull))

// What the TEST_YIELD_UNTIL forms wait: TEST_YIELD_BUDGET_NS, which the runner sets again before each
// test. One that lets a wait run out on purpose sets it lower for that.
extern u64 g_test_yield_budget_ns;

// What such a test sets, for the wait that nothing will end: more time shows no more.
#define TEST_RUNS_OUT_NS (100ull * 1000ull * 1000ull)

// A limit on a wait, in time the waiter ran. A CPU of a guest can stop for seconds while the counter
// goes on (docs/MAC-RUNNER.md, "A vCPU that macOS holds"): a limit read off the counter is then over
// at the first look behind the stop, before the thread that is waited for has had a CPU. So the time
// since the look before counts for TEST_LOOK_MAX_NS at most. A condition that never comes true still
// ends the wait.
#define TEST_LOOK_MAX_NS (20ull * 1000ull * 1000ull)
// Every interrupt that this CPU sends to have another one look (sched_call_cpus) stops it from
// here on, as a host may do there, until *until is set; two seconds at most, and that was in
// vain. NULL ends it.
void test_stop_at_calls(const volatile u32 *until);
u32  test_stops(bool in_vain);

struct test_limit { u64 last_ns, left_ns; };
static inline struct test_limit test_limit(u64 ns) {
    return (struct test_limit){ timer_now_ns(), ns };
}
static inline bool test_limit_left(struct test_limit *l) {
    const u64 now = timer_now_ns(), since = now - l->last_ns;
    const u64 took = since < TEST_LOOK_MAX_NS ? since : TEST_LOOK_MAX_NS;
    l->last_ns = now;
    l->left_ns = took < l->left_ns ? l->left_ns - took : 0;
    return l->left_ns != 0;
}

// Positive control for the waits themselves. Exhaustion is loud, but the
// OPPOSITE failure is silent: a condition already true on entry exits at once,
// so the guard is a no-op and the site is racy again with nothing to show for
// it. That is indistinguishable from a healthy run by any pass/fail signal, so
// the suite reports how many waits ACTUALLY had to wait. A spun count of zero
// means every guard here is inert -- the conversion measuring itself rather
// than being taken on faith.
// Atomic because TEST_YIELD_UNTIL_PROC (below) runs these increments in a CHILD
// PROC concurrently with the boot thread's own waits. Relaxed: they are counters
// with no ordering duty, read only after the run loop ends.
extern unsigned g_test_yield_calls;   // TEST_YIELD_UNTIL* invocations
extern unsigned g_test_yield_spun;    // ...of those, ones that actually waited
extern unsigned g_test_yield_deep;    // ...of those, ones needing >1 yield
#define TEST_YIELD_BUMP(c) __atomic_fetch_add(&(c), 1u, __ATOMIC_RELAXED)
//
// `deep` is the sharp one. The loop tests the condition BEFORE its first
// sched(), so `spun` counts anything that took even one yield -- which is
// exactly what the bare sched() it replaced already did. Only a wait that
// needed a SECOND yield did work the old single sched() structurally could
// not, i.e. observed the peer-not-yet-dispatched window this change exists to
// close. A persistent deep==0 across SMP configs would say the race is not
// being exercised here, not that it is absent.

#define TEST_YIELD_UNTIL(cond)                                              \
    do {                                                                    \
        struct test_limit _yu_limit = test_limit(g_test_yield_budget_ns);   \
        bool _yu_spun = false, _yu_deep = false;                            \
        TEST_YIELD_BUMP(g_test_yield_calls);                                \
        while (!(cond)) {                                                   \
            if (_yu_spun) _yu_deep = true;                                  \
            _yu_spun = true;                                                \
            TEST_ASSERT(test_limit_left(&_yu_limit),                        \
                "TEST_YIELD_UNTIL budget exhausted waiting for: " #cond);   \
            sched();                                                        \
        }                                                                   \
        if (_yu_spun) TEST_YIELD_BUMP(g_test_yield_spun);                   \
        if (_yu_deep) TEST_YIELD_BUMP(g_test_yield_deep);                   \
    } while (0)

// TEST_YIELD_UNTIL_SOFT — same bounded wait, but falls through on exhaustion
// instead of failing, leaving the caller's own assert to report.
//
// Use ONLY where the wait sits inside a section that owns GLOBAL state needing
// cleanup — a held console TX role, a stalled UART, an armed echo capture. The
// loud form fails via TEST_ASSERT, which RETURNS from the test function, so an
// early return there skips the release and strands that state for the rest of
// the boot: a held role parks every later console writer, and a stalled UART
// silences the console entirely. A rare spurious FAIL is worth catching; a dead
// console that swallows the rest of the suite is not.
//
// This is NOT the soft option for ordinary sites. Everywhere else the loud form
// is required, because a silent fall-through is precisely how a wrong observable
// hides: the wait does nothing and the downstream assert passes on its own.
#define TEST_YIELD_UNTIL_SOFT(cond)                                         \
    do {                                                                    \
        struct test_limit _yus_limit = test_limit(g_test_yield_budget_ns);  \
        bool _yus_spun = false, _yus_deep = false;                          \
        TEST_YIELD_BUMP(g_test_yield_calls);                                \
        while (!(cond) && test_limit_left(&_yus_limit)) {                   \
            if (_yus_spun) _yus_deep = true;                                 \
            _yus_spun = true;                                               \
            sched();                                                        \
        }                                                                   \
        if (_yus_spun) TEST_YIELD_BUMP(g_test_yield_spun);                  \
        if (_yus_deep) TEST_YIELD_BUMP(g_test_yield_deep);                  \
    } while (0)

// TEST_YIELD_UNTIL_PROC — the same bounded wait, for a wait that runs inside a
// CHILD PROC's entry thunk rather than on the test thread. (#134)
//
// TEST_ASSERT IS WRONG HERE, in two independent ways, and both are worse than
// the unbounded spin it would replace:
//
//   1. It expands to `test_fail(msg); return;`. Returning from a Proc entry
//      thunk lands on thread_trampoline's `1: wfe / b 1b` (context.S) -- an
//      entry that returns without exits() is a kernel-thread bug and the
//      trampoline halts it FOREVER. The thunk's Proc then never exits, so the
//      parent's wait_pid never returns either. That converts one stuck
//      handshake into two permanently parked threads: strictly worse than the
//      sched() spin, which at least keeps yielding.
//
//   2. test_fail writes current_test->failed / ->fail_msg. Those belong to the
//      RUNNER, on the boot thread. A child Proc writing them races the runner,
//      and a child that expires after the runner has moved on reddens whatever
//      test is running THEN -- an innocent one. That is exactly the #136-F2
//      shape (a diagnostic reaching into state it does not own), which we just
//      finished removing from the console backstop.
//
// So the thunk form terminates its own Proc instead: it records the condition
// in a global the RUNNER reads (the only safe cross-Proc channel here) and
// exits() with a distinguishable status. No hang, no foreign write, and the
// condition that never came true is named.
//
// THE RUNNER DOES NOT ATTRIBUTE IT TO A TEST. That was tried and measured: a
// sabotaged wait failed its test, which returned early and so never released
// its OWN spinner thunks, which expired 2 s later while the runner was two
// tests further on -- blaming `current_test` reddened an innocent bystander,
// the #136-F2 shape. So the expiry names its condition (which identifies the
// owner exactly, for a human) and fails the SUITE via test_all_passed. A wrong
// accusation is worse than none: the genuine failure is already red on its own.
extern volatile unsigned    g_test_proc_wait_timeouts;
extern const char *volatile g_test_proc_wait_what;

#define TEST_YIELD_UNTIL_PROC(cond)                                         \
    do {                                                                    \
        struct test_limit _yp_limit = test_limit(g_test_yield_budget_ns);   \
        bool _yp_spun = false, _yp_deep = false;                            \
        TEST_YIELD_BUMP(g_test_yield_calls);                                \
        while (!(cond)) {                                                   \
            if (_yp_spun) _yp_deep = true;                                  \
            _yp_spun = true;                                                \
            if (!test_limit_left(&_yp_limit)) {                             \
                __atomic_store_n(&g_test_proc_wait_what,                    \
                                 "" #cond, __ATOMIC_RELEASE);               \
                __atomic_fetch_add(&g_test_proc_wait_timeouts, 1u,          \
                                   __ATOMIC_ACQ_REL);                       \
                exits("test-wait-timeout");                                 \
            }                                                               \
            sched();                                                        \
        }                                                                   \
        if (_yp_spun) TEST_YIELD_BUMP(g_test_yield_spun);                   \
        if (_yp_deep) TEST_YIELD_BUMP(g_test_yield_deep);                   \
    } while (0)

// TEST_SYSCALL_DISPATCH -- drive syscall_dispatch in the state its contract
// assumes.
//
// Twenty tests call syscall_dispatch directly, with a synthetic
// exception_context and no SVC. Its contract is the state the SVC vector
// provides: IRQ-MASKED. Since ARCH 8.12 that matters twice over -- the wrapper
// unmasks for the body and re-masks UNCONDITIONALLY (the re-mask must precede
// the KERNEL_EXIT eret window, which inherits its mask; #713), so a test
// calling it from the UNMASKED boot kthread would return with interrupts
// masked and silently corrupt the harness thread's state from then on.
//
// spin_lock_irqsave(NULL) is the sanctioned mask-only form: it touches no
// preempt_count, so it cannot trip #360's or #361's assertions.
//
// Found by ARCH 8.12's ASSERT_IRQS_MASKED, which fired here on its first boot.
// Before that assert this tree had NO assertion on interrupt state anywhere,
// so a call in the wrong interrupt state was invisible rather than merely
// unreviewed.
#define TEST_SYSCALL_DISPATCH(ctxp) do {                                    \
        irq_state_t _tsd = spin_lock_irqsave(NULL);                         \
        syscall_dispatch(ctxp);                                             \
        spin_unlock_irqrestore(NULL, _tsd);                                 \
    } while (0)

// test_9p_client.c's canned 9P2000.L responder: the one source of the reply
// byte layouts, which the SrvConn device-gone tests stage handshakes through.
int canonical_responder(void *ctx, const u8 *req, size_t req_len,
                                 u8 *resp, size_t resp_cap);

#endif // THYLACINE_KERNEL_TEST_H

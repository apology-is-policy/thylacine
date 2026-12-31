// Process descriptor management (P2-A) + rfork/exits/wait lifecycle (P2-D).
//
// Per ARCHITECTURE.md §7.2 + §7.4 + §7.9. P2-A established the bare
// kproc + proc_alloc/proc_free + monotonic PID assignment. P2-D adds
// the multi-process lifecycle: rfork creates a new Proc with one
// initial Thread; exits transitions Proc to ZOMBIE; wait_pid reaps
// zombie children.
//
// rfork takes RFPROC or RFPROC|RFMEM (ARCH 7.4). A thread is not an rfork:
// see SYS_THREAD_SPAWN and vivarium's clone arms.
//
// Bootstrap order (kernel/main.c calls in this order):
//   1. slub_init      — kmem_cache_create can allocate now
//   2. proc_init      — kproc (PID 0) appears
//   3. thread_init    — kthread (TID 0) appears, parented to kproc

#include <thylacine/allowance.h>
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/cons.h>        // #126: cons_diag_* -- the non-spinning diagnostic emit
#include <thylacine/devcap.h>
#include <thylacine/devsrv.h>
#include <thylacine/env.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/fid_payer.h>
#include <thylacine/handle.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/notes.h>
#include <thylacine/page.h>
#include <thylacine/pci_handle.h>
#include <thylacine/pci_irq.h>  // audit F8: quiesce a PCI-transport driver at death
#include <thylacine/path.h>        // VIVARIUM V-4a-0: Proc.exe_path (#66 Path)
#include <thylacine/poll.h>        // child_waiters multi-waiter reap (#344)
#include <thylacine/territory.h>
#include <thylacine/proc.h>
#include <thylacine/perm.h>
#include <thylacine/pts.h>
#include <thylacine/dtb.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/seat.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/syscall.h>     // IM-1: SYS_CONSOLE_EPISODE_ARM / _END (the op ABI)
#include <thylacine/thread.h>
#include <thylacine/torpor.h>
#include <thylacine/types.h>
#include <thylacine/virtio.h>
#include <thylacine/visibility.h>
#include <thylacine/vivarium.h>  // viv_sigtab_reset -- exec resets dispositions in place
#include <thylacine/srvconn.h>
#include <thylacine/vma.h>
#include <thylacine/voucher.h>
#include <thylacine/weft.h>

#include "../arch/arm64/mmu.h"
#include "../arch/arm64/hwdebug.h" // 8a-2b: hwdebug_free (per-Proc bp table teardown)
#include "../arch/arm64/exception.h" // 8a-2b-2: struct exception_context -- arm SPSR.SS in the resume frame
#include "../arch/arm64/timer.h"   // timer_now_ns (A-4a legate valid_until expiry)
#include "../arch/arm64/uaccess.h"
#include "../arch/arm64/uart.h"
#include "../mm/devmem.h"
#include "../mm/phys.h"           // B-1a': capacity_pool_pages (the default budget)
#include "../mm/slub.h"
#include <thylacine/addrspace.h>

static struct kmem_cache *g_proc_cache;
static struct Proc       *g_kproc;
// 2B-F3: init (joey, the first user Proc) -- the orphan-adopter per ARCH
// section 7.9 step 6 ("children re-parented to PID 1 (init)"). NULL until
// joey_thunk publishes it (proc_publish_init); proc_reparent_children
// falls back to kproc while NULL (early boot / in-kernel tests). Written
// ONLY under g_proc_table_lock (publish; the clear in proc_become_zombie_
// locked when init itself dies -- so it never dangles past init's ZOMBIE
// transition, and a post-init-death reparent falls back to kproc instead
// of chaining onto a reapable zombie). Lock-held readers use plain loads;
// the lock-free accessor proc_init_proc() pairs acquire with the
// store-release.
static struct Proc       *g_init_proc;

// How the machine is to end, once somebody has asked (docs/POWER-DESIGN.md).
// Leaves SESSIONS_OPEN once and never returns. Written under g_proc_table_lock.
static enum sessions_end  g_sessions_end;
// The one id space Procs and threads draw from (proc_id_alloc): the next id
// to hand out. A refused draw leaves it where it is, and it never moves past
// PROC_ID_LAST + 1.
static u64                g_next_id;
static bool               g_init_id_taken;
static u64                g_proc_created;
static u64                g_proc_destroyed;

// P5-corvus-srv: monotonic source of per-Proc `stripes` identity tags.
// A u64 — incremented once per Proc creation, it cannot wrap in any
// physically realizable runtime (unlike the pid, which must fit an int and
// so ends at PROC_ID_LAST). Value 0 is never handed out: stripes == 0
// is the reserved fail-closed sentinel. proc_init seeds it to 1.
static u64                g_next_stripes;

// A-4a: monotonic source of legate scope ids (legate_scope_alloc). Like
// g_next_stripes, value 0 is never handed out (0 == not-a-legate). A scope id
// is the teardown-walk match key, so it MUST be unique per legate -- kernel-
// allocated here, never derived from any caller-supplied value. u32 to match
// the struct Proc field; a wrap (after ~4 billion legates) skips 0.
static u32                g_next_legate_scope;

// P3-A (R5-H F75 close): global proc-table lock guarding the Proc-
// lineage state machine on SMP.
//
// PROTECTS:
//   * Each Proc's children list head + per-child sibling chain.
//   * Each Proc's `parent` pointer.
//   * Each Proc's `state` transitions ALIVE → ZOMBIE.
//   * Each Proc's `exit_msg` / `exit_status` mutations.
//   * The companion Thread's transition to THREAD_EXITING in `exits()`.
//
// LOCK ORDER:
//
//   An event under proc_table_lock that wakes a child_waiters (a child's
//   death, an adopted zombie, an exec's vfork release, a stop, a continue,
//   a birth-hold change) does not walk the list there: the lock is IRQSAVE,
//   so the walk would keep the CPU masked for as many hooks as the list
//   holds, however poll_waiter_list_wake batches it. It OWES the walk
//   (proc_wake_or_owe chains the list's child_owed on the holder's
//   table_owed) and proc_table_lock_release walks it. Order: proc_table_lock
//   → list for the walk's begin; list → rendez for the walk, unlocked.
//
//   The walk used to run under the lock to defeat a self-audit-found race:
//   between exits's release of proc_table_lock and its wake, the parent
//   could be reaped + freed by the grandparent's wait_pid (which takes
//   proc_table_lock AFTER our release, blocking us not at all). The owed
//   walk's bookmark defeats it now (specs/poll_owed.tla): the release lists
//   it at the head of the list while still holding the lock, the reap
//   (proc_unlink_child, under the lock) cancels the Proc's owed walks, and
//   proc_free waits for every bookmark to leave its lists.
//
//   #344 (the multi-waiter lift). wait_pid_for no longer sleeps on a
//   single-waiter `child_done` Rendez with a `wait_pid_cond` that walks
//   the children list locklessly. Instead each waiting Thread registers
//   its OWN stack `poll_waiter` on `child_waiters` and parks on its OWN
//   private rendez whose cond reads ONLY `pw->ready` (a flag) — it
//   touches NO lineage state. This DISSOLVES the deadlock hazard the old
//   design fought, on three grounds:
//
//     (1) Acyclic by construction. The register (poll_waiter_list_-
//         register) and the owed walk's begin (poll_owed_begin) both run
//         UNDER proc_table_lock and take the list lock nested inside it:
//         proc_table_lock → list. The rendez lock is taken strictly
//         INSIDE the list-locked walk (list → rendez) and, separately,
//         by a parked Thread's own sleep cond-check (rendez only). NO
//         path takes the rendez lock then acquires proc_table_lock, so
//         proc_table_lock → list → rendez has no cycle. The old
//         `wait_pid_cond reads children under r->lock` — the one path
//         that risked an r->lock → proc_table_lock inversion — is gone.
//
//     (2) The authoritative scan is always locked. The "a matching
//         zombie is reapable" decision is wait_pid_for's re-scan of
//         p->children UNDER proc_table_lock at the top of every loop
//         iteration (never locklessly). So the old observations about a
//         lockless cond walk tolerating mid-insert / stale-state races
//         are MOOT: the scan is fully synchronized with every concurrent
//         exits / rfork / reparent (all hold proc_table_lock), including
//         the multi-writer orphan-adopter list (R6-A F105 / 2B-F3) —
//         there is no lockless reader left to race it.
//
//     (3) No lost death-wake (I-9 register-then-observe, the poll.c
//         discipline). The no-zombie scan AND the poll_waiter_list_-
//         register run in ONE proc_table_lock critical section. A child
//         that becomes ZOMBIE *after* that section must take proc_table_-
//         lock (after our release), so the walk it owes begins behind our
//         already-registered waiter, sets pw->ready + wakes — the parked
//         Thread re-scans
//         and reaps. A child that became ZOMBIE *before* our scan is seen
//         by the scan directly. `pw->ready` is only the wake RELAY; the
//         re-scan is the readiness truth, so a spurious/non-matching wake
//         simply re-scans and re-parks. The set-ready (under list lock)
//         is made visible to the cond-check (under rendez lock) by the
//         wake's intervening wakeup(rendez), exactly as in poll.c.
//
//   Multi-thread Procs (P6-pouch-threads) are now first-class here: ANY
//   number of a Proc's Threads may wait_pid_for concurrently — each parks
//   on its own rendez, the wake fans out to all, and exactly one reaps
//   each zombie (a loser re-scans and either waits again or returns -1 =
//   no matching child). This RETIRES the RW-2 2B-F1/F2 `wait_active`
//   guard that had to refuse the 2nd concurrent waiter (-1) — the very
//   refusal that broke multi-threaded Go's parallel `go build` (#342).
//
// CASCADING-EXITS RACE (R5-H F75):
//   Without this lock, parent A's `proc_reparent_children` walk could
//   rewrite child B's `parent` pointer concurrently with B's `exits()`
//   reading the same field at `proc_wake_or_owe(&p->parent->child_-
//   owed)`. If B holds the stale (pre-reparent) pointer in a register
//   and A's subsequent ZOMBIE + parent-wake chain causes A to be reaped +
//   freed before B's wake line fires, B accesses freed-A → UAF on the
//   wait list. This lock serializes A's mutation with B's read; the owed
//   walk's bookmark, listed before the lock drops and awaited by
//   proc_free, additionally prevents the reaped-between-release-and-wake
//   variant.
//
// SPIN_LOCK_IRQSAVE used uniformly: at v1.0 P3-A, no IRQ handler
// modifies Proc lineage state, but the discipline future-proofs against
// notes/signals (Phase 5+) that may surface from IRQ context.
static spin_lock_t g_proc_table_lock = SPIN_LOCK_INIT;
// The lock's holder, written by the holder alone, inside the lock: a thread
// that reads itself here holds it (proc_wake_or_owe). Only
// proc_table_lock_acquire / _release take and drop the lock, so this stays
// true; NULL for a holder with no thread (early boot).
static struct Thread *g_proc_table_holder;

VISIBLE_IF_KERNEL_TESTS
u32 proc_default_page_budget(void);

// Initialize a freshly-allocated Proc descriptor. Caller has already
// passed KP_ZERO to kmem_cache_alloc, so all fields are zero/NULL on
// entry; this only sets the non-zero-default values.
static void proc_init_fields(struct Proc *p, int pid) {
    p->magic = PROC_MAGIC;
    // rfork_internal overwrites it with the parent's; a Proc with neither is the boot
    // account's, never a null sponsor.
    p->account = account_root();
    account_ref(p->account);
    spin_lock_init(&p->srv_post_lock);
    p->pid   = pid;
    // PTY-1a: a parentless Proc is its own session + group leader (sid =
    // pgid = pid). rfork_internal overwrites both with the parent's (a
    // child JOINS its parent's session + group, POSIX fork semantics);
    // proc_alloc re-stamps beside its real pid assignment.
    p->sid   = (u32)pid;
    p->pgid  = (u32)pid;
    p->state = PROC_STATE_ALIVE;
    // CL-5: seed the anon budget to the default (B-1a': the user pool). This is
    // the ONE chokepoint every Proc passes through (proc_alloc for user Procs,
    // proc_init for kproc), which matters because KP_ZERO would otherwise leave
    // it 0 -- and a 0 budget refuses EVERY charge, i.e. a Proc that cannot
    // fault in a single anon page. rfork_internal overwrites it with the
    // parent's.
    p->page_budget = proc_default_page_budget();
    p->thread_budget = proc_default_thread_budget();   // likewise; 0 would admit no thread
    // M8: the same chokepoint, for the same reason -- KP_ZERO's 0 is the widest
    // creation mask. rfork_internal overwrites it with the parent's.
    p->umask = PROC_UMASK_DEFAULT;
    poll_waiter_list_init(&p->child_waiters);   // #344: multi-waiter child-reap
    poll_owed_init(&p->child_owed, &p->child_waiters);
    poll_waiter_list_init(&p->exec_waiters);
    // P3-Bcb: pgtable_root + context_id left at 0 by KP_ZERO. proc_alloc
    // (post-phys_init) installs a real pgtable_root and leaves context_id 0
    // for the rolling allocator to stamp at first switch; proc_init (kproc,
    // pre-phys_init) leaves both at 0 — kproc never enters EL0 and never
    // needs a user-half page table or a non-kernel ASID.
    // parent / children / sibling / exit_status / exit_msg / threads /
    // territory all left NULL/0 via KP_ZERO; caller (proc_init for kproc;
    // rfork for child Procs) wires linkage explicitly.
}

void proc_init(void) {
    if (g_proc_cache) extinction("proc_init called twice");
    if (!kpgrp())     extinction("proc_init before territory_init "
                                 "(kproc needs a territory at allocation)");

    g_proc_cache = kmem_cache_create("proc",
                                     sizeof(struct Proc),
                                     8,
                                     0);
    if (!g_proc_cache) {
        extinction("kmem_cache_create(proc) returned NULL");
    }

    g_kproc = kmem_cache_alloc(g_proc_cache, KP_ZERO);
    if (!g_kproc) extinction("kmem_cache_alloc(kproc) failed");
    proc_init_fields(g_kproc, 0);
    g_kproc->territory = kpgrp();

    // P4-Ib: kproc gets the full capability mask. It's the root of
    // trust: kernel-internal test code (running in kproc context) can
    // create hw handles for testing; rfork'd children inherit CAP_NONE
    // and must be granted caps via a future Phase 5+ capability syscall
    // before they can create hw handles. Maps to specs/handles.tla
    // ProcRoot starting with full caps.
    g_kproc->caps = CAP_ALL;

    // A-1a: kproc is the SYSTEM identity (the boot/kernel-proc principal).
    // It holds caps via the boot chain (CAP_ALL above), NOT via identity
    // (I-22 — identity confers no authority). Every rfork child inherits
    // this until /sbin/login stamps a real user identity, so the whole
    // boot chain (kproc -> joey -> corvus/stratumd) runs as SYSTEM.
    // supp_gid_count stays 0 (KP_ZERO). docs/IDENTITY-DESIGN.md §9.1.
    g_kproc->principal_id = PRINCIPAL_SYSTEM;
    g_kproc->primary_gid  = GID_SYSTEM;

    // prowl-1: name the kernel proc (the boot chain never execs, so it carries
    // no resolved Spoor path -- stamp the literal so /proc/0 + /ctl/procs read
    // "kproc" rather than the empty-name "?").
    proc_set_name(g_kproc, "kproc", 5);

    // P2-Fc: kproc gets its own handle table. Failures here panic —
    // boot can't continue without kproc.
    g_kproc->handles = handle_table_alloc();
    if (!g_kproc->handles) extinction("handle_table_alloc(kproc) failed");

    // R5-H F79: atomic counter — boot-time bump is single-CPU but the
    // load side (proc_total_created) may be observed from secondary CPUs
    // post-bring-up; using atomic ops uniformly avoids torn-read hazards.
    __atomic_fetch_add(&g_proc_created, 1u, __ATOMIC_RELAXED);
    // 0 is kproc's and its boot thread's; 1 waits for init (rfork_init).
    __atomic_store_n(&g_next_id, (u64)PROC_ID_INIT + 1u, __ATOMIC_RELAXED);

    // P5-corvus-srv: seed the stripes counter at 1 (0 is the reserved
    // fail-closed sentinel) and stamp kproc with the first tag. kproc
    // never opens /srv, but a real non-zero `stripes` keeps the tag
    // total over every Proc — no zero-stripes special case to reason
    // about. Drawn from the same counter rfork's children draw from.
    g_next_stripes = 1u;
    g_kproc->stripes = __atomic_fetch_add(&g_next_stripes, 1u, __ATOMIC_RELAXED);
}

struct Proc *kproc(void) {
    return g_kproc;
}

// VIVARIUM V-4a-0: record `path` as `p`'s executable name (the /proc/<pid>/exe
// source). See the proc.h contract. Ref-new-BEFORE-unref-old is load-bearing
// for the self-assignment case (proc_set_exe_path(p, p->exe_path), which the
// rfork inherit reaches whenever a child re-execs the parent's own binary):
// unref-first would drop the last ref and then ref freed storage.
//
// V-4c-3 F1: the swap runs under g_proc_table_lock because there is a CROSS-PROC
// READER. devproc's format_exe dereferences p->exe_path (->len, ->s[i]) from
// inside a proc_for_each callback -- i.e. holding this lock -- and this function
// is reached at the exec tail (exec.c) on a Proc that rfork_internal has ALREADY
// published into the table, whose thunk runs IRQ-enabled and preemptible. So the
// two genuinely run concurrently on different CPUs, and an unlocked swap here
// lets path_unref(old) drop the last ref and kfree the very Path the reader is
// mid-copy out of -- freed slab bytes into an EL0-readable file (I-13).
//
// The original justification enumerated only WRITERS ("its own rfork, and its
// proc_free") and was silent on the reader the same commit introduced. A lock
// the writer never takes cannot serialize anything; writer-writer exclusion is
// not the property this field needed.
//
// Reader-side ref-taking does NOT close it on its own: `path = p->exe_path;
// path_ref(path);` still races between the load and the ref, so the writer has
// to be serialized regardless -- which then makes the reader's plain load safe
// for the whole callback, since it holds this lock across it. Non-sleeping under
// the lock: path_unref is an atomic decrement plus at most a kfree, and the
// g_proc_table_lock -> slab order is the one devproc's own walks already use.
// No caller holds the lock already (exec's tail takes none; the rfork inherit
// runs before proc_link_child publishes the child), so this cannot recurse.
void proc_set_exe_path(struct Proc *p, struct Path *path) {
    if (!p) return;
    irq_state_t s = proc_table_lock_acquire();
    struct Path *old = p->exe_path;
    path_ref(path);        // NULL-safe
    p->exe_path = path;
    path_unref(old);       // NULL-safe
    proc_table_lock_release(s);
}

// 2B-F3: publish `p` as init (the orphan-adopter). Called once per boot
// from joey_thunk, in the child's own context before exec -- the same
// stamp-in-own-context pattern as the console-attach bit. Single-publish
// is a v1.0 invariant: joey never exits on success, and a failed joey
// extincts the boot, so no re-publish path exists.
void proc_publish_init(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC)
        extinction("proc_publish_init: NULL or corrupted Proc");
    irq_state_t s = proc_table_lock_acquire();
    bool dup = (g_init_proc != NULL);
    if (!dup)
        __atomic_store_n(&g_init_proc, p, __ATOMIC_RELEASE);
    proc_table_lock_release(s);
    if (dup) extinction("proc_publish_init: init already published");
}

#ifdef KERNEL_TESTS
// Lock-free accessor (tests, diagnostics). Acquire pairs with the
// publish/clear store-release; NULL means "init not up" (pre-joey boot,
// or init died -- both fall back to kproc as the orphan-adopter).
struct Proc *proc_init_proc(void) {
    return __atomic_load_n(&g_init_proc, __ATOMIC_ACQUIRE);
}

struct Proc *proc_alloc(void) {
    return proc_alloc_in(NULL, proc_default_page_budget());
}
#endif // KERNEL_TESTS

// B-1a' (ARCH 6.5 "Capacity, and the I-32 default"; proc.h): both figures are
// the user pool. Two names because they are two decisions -- what a Proc
// starts with, and what a spawn may raise it to -- that happen to coincide.
VISIBLE_IF_KERNEL_TESTS u32 proc_default_page_budget(void)  { return capacity_pool_pages(); }
u32 proc_page_budget_hard_max(void) { return capacity_pool_pages(); }
u32 proc_thread_budget_hard_max(void) { return capacity_pool_pages() / THREAD_POOL_PAGES; }
u32 proc_default_thread_budget(void) {
    u32 max = proc_thread_budget_hard_max();
    return max < PROC_THREAD_BUDGET_DEFAULT ? max : PROC_THREAD_BUDGET_DEFAULT;
}

// Ids are never recycled (a stale pid or tid never names another Proc or
// thread; session_hangup_cb's isolation leans on it), so the counter is
// cumulative and a spawn or create/join loop walks it toward the end of the
// positive ints in hours; spent is a refusal the creator reports, never an
// extinction (I-32). A user's draw stops PROC_ID_TCB_TAIL short of the end
// and leaves the counter unmoved when refused, so no churn of a user's can
// spend the ids the TCB spawns with (ARCH 7.3.4).
int proc_id_alloc(bool exempt) {
    u64 last = exempt ? PROC_ID_LAST : PROC_ID_USER_LAST;
    u64 id = __atomic_load_n(&g_next_id, __ATOMIC_RELAXED);
    do {
        if (id > last) return -1;
    } while (!__atomic_compare_exchange_n(&g_next_id, &id, id + 1u, true,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return (int)id;
}

bool proc_id_space_spent(bool exempt) {
    return __atomic_load_n(&g_next_id, __ATOMIC_RELAXED) >
           (exempt ? PROC_ID_LAST : PROC_ID_USER_LAST);
}

#ifdef KERNEL_TESTS
// Test hook: replace the id counter, returning the old value, so a test can
// park it at the end of the space and restore it afterwards.
u64 proc_id_counter_swap_for_test(u64 v) {
    return __atomic_exchange_n(&g_next_id, v, __ATOMIC_RELAXED);
}
#endif

VISIBLE_IF_KERNEL_TESTS
void proc_free(struct Proc *p);
static struct Proc *proc_alloc_id(struct AddrSpace *share, u32 page_budget, int id,
                                  bool exempt);

#ifdef KERNEL_TESTS
struct Proc *proc_alloc_in(struct AddrSpace *share, u32 page_budget) {
    return proc_alloc_id(share, page_budget, 0,
                         proc_resource_exempt(current_thread()->proc));
}
#endif

// `id` 0 draws the pid from the id space, as a TCB creator's draw when
// `exempt`; PROC_ID_INIT is init's, taken once.
static struct Proc *proc_alloc_id(struct AddrSpace *share, u32 page_budget, int id,
                                  bool exempt) {
    if (!g_proc_cache) extinction("proc_alloc before proc_init");
    struct Proc *p = kmem_cache_alloc(g_proc_cache, KP_ZERO);
    if (!p) return NULL;

    // R5-H F89: PID consumption is deferred until ALL alloc steps
    // succeed. The previous pattern (proc_init_fields(p, g_next_pid++)
    // before handle_table_alloc) advanced the PID even on rollback,
    // permanently sparsifying the PID space. Now: assign the PID only
    // after handle_table_alloc returns non-NULL.
    proc_init_fields(p, 0);

    // R5-F F50/F53 close: count this Proc as created BEFORE any failure
    // path that might tear it down via proc_free. proc_free does its
    // own destroyed++ — this hoist keeps the counters balanced even
    // when rollback fires (created+1 / destroyed+1 net zero).
    // R5-H F79: atomic counter bump (was non-atomic ++).
    __atomic_fetch_add(&g_proc_created, 1u, __ATOMIC_RELAXED);

    // P2-Fc: each Proc gets its own handle table. On OOM,
    // delegate cleanup to proc_free — which is future-proof against
    // struct Proc growth (R5-F F53). The Proc has no territory / threads /
    // children yet (KP_ZERO), so proc_free's territory_unref(NULL) +
    // handle_table_free(NULL) + lifecycle gates all no-op cleanly.
    p->handles = handle_table_alloc();
    if (!p->handles) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);              // does its own g_proc_destroyed++
        return NULL;
    }

    // P3-Bcb / RW-1 B-F1 / LINEAGE L-1: the address space -- a fresh L0 plus the
    // VMA list, the VMA lock and the I-32 memory axes, in one refcounted object
    // (see <thylacine/addrspace.h>). addrspace_alloc creates the page table and
    // leaves context_id at 0 ("never assigned"), which the rolling allocator
    // stamps at the first context switch. On OOM it has already freed whatever
    // it got, so the rollback below is the same ZOMBIE + proc_free as every
    // other alloc step -- proc_free's addrspace_unref(NULL) is a clean no-op.
    //
    // LINEAGE L-3: `share` non-NULL means rfork(RFPROC|RFMEM) -- the child takes
    // a reference to the caller's space instead of getting its own. Everything
    // downstream reads p->as without caring which it was, which is the point of
    // having made the address space an object at L-1: sharing is a refcount, not
    // a second code path. The ASID follows for free -- asid_resolve keys on
    // as->context_id, so one space is one ASID however many Procs hold it, and
    // I-31 needs nothing new.
    if (share) {
        // Private-ring guard and this owner reservation use the same AS lock.
        // A check of owner_count before allocation would race a ring setup.
        // On refusal leave as NULL for the ordinary unpublished rollback below.
        if (addrspace_try_ref(share)) p->as = share;
    } else {
        // I-32 (A): seed the new space's enforced cap from the CALLER's
        // authorization, passed in rather than read off the half-built Proc.
        //
        // It has to be a parameter, and that is the whole point of this line:
        // proc_init_fields set p->page_budget to the default a
        // moment ago, and rfork_internal does not copy the parent's over it
        // until ~85 lines after this call returns -- by which time the space
        // exists and carries the default. Seeding from p->page_budget here
        // would therefore give EVERY spawned child the full default: a
        // narrowed parent's child would silently get more than the parent
        // (an I-32 hole), and CL-5's inheritance -- the one mechanism that
        // carries a raise from a build root down to a posix_spawn'd cc1 that
        // knows nothing about budgets -- would never reach the cap that is
        // actually enforced. Both were live between the L-1 extraction and
        // this fix.
        //
        // Set the Proc's own field from the same value so the authorization
        // and the enforced cap agree from birth; rfork_internal's later copy
        // then re-asserts the identical value.
        p->page_budget = page_budget;
        p->as = addrspace_alloc(p->page_budget);
    }
    if (!p->as) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
        return NULL;
    }

    // P6-pouch-signals-impl: allocate the per-Proc note queue. NULL on OOM
    // routes through the same rollback path as the handle-table / pgtable
    // failure: ZOMBIE + proc_free. proc_free knows to skip notes_queue_free
    // when notes is NULL (no-op safe), so a partially-constructed Proc
    // doesn't double-free.
    p->notes = notes_queue_alloc();
    if (!p->notes) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
        return NULL;
    }

    // F89: assign the real PID now that handle table is live. This is
    // the only path that exposes a Proc to the world; subsequent rollback
    // (e.g., territory_clone or thread_create_with_arg failure in rfork) frees
    // a Proc with the assigned PID via proc_free, which doesn't unwind
    // PID consumption — but the destroyed++ counter still balances.
    //
    // P3-A self-audit: atomic fetch-add. Cascading rforks on SMP (P3-A
    // test_proc_cascading_rfork_stress exercises this) can have multiple
    // Procs in proc_alloc concurrently from different CPUs; non-atomic
    // ++ would let two Procs collide on the same PID. RELAXED ordering
    // suffices — PID assignment is monotonic but not synchronized with
    // other state.
    //
    // R6-A F107: the public PID type stays signed (`int`) so -1 remains the
    // error sentinel. A spent id space is a refusal through the same rollback
    // as any other failure here.
    int pid = id ? id : proc_id_alloc(exempt);
    if (pid < 0) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
        return NULL;
    }
    u32 next = (u32)pid;
    p->pid = pid;
    // PTY-1a: keep the own-session default tracking the REAL pid (the
    // proc_init_fields stamp used the placeholder). rfork_internal
    // overwrites both for a spawned child.
    p->sid  = next;
    p->pgid = next;

    // P5-corvus-srv: stamp the per-Proc identity tag. Consumed HERE,
    // alongside the PID — late, after every fallible alloc step has
    // succeeded — so a rolled-back proc_alloc (handle-table / pgtable
    // OOM) never burns a `stripes` value (the R5-H F89 discipline that
    // keeps the PID space dense, applied to the tag space). The tag is
    // immutable hereafter; an rfork child gets its own fresh value via
    // its own proc_alloc, never the parent's (CORVUS-DESIGN.md §6.3).
    p->stripes = __atomic_fetch_add(&g_next_stripes, 1u, __ATOMIC_RELAXED);

    return p;
}

// RW-7 R3-F1: before a dying Proc's KObj_DMA pages return to the buddy
// allocator, stop every virtio device the Proc drove -- otherwise an armed
// device keeps the freed pages' PAs latched in its virtqueue and DMAs a
// used-ring completion into recycled memory (silent cross-Proc corruption;
// I-7's device-stop clause is unmet on ABNORMAL driver death -- e.g.
// stratumd's virtio-blk dying via _Exit on an abort / mallocng assert). A
// well-behaved driver resets its own device before exit; this is the kernel
// backstop for the crash path the kernel cannot make a driver run.
//
// A driver's device-register claim (KObj_MMIO) is reachable two ways, and we
// walk BOTH (round-2 F1): the handle table (an open fd) AND the per-Proc VMA
// list (a BURROW_TYPE_MMIO mapping). SYS_MMIO_MAP transfers the KObj_MMIO ref
// to the VMA's mapping and a driver can then CLOSE the fd (the idiomatic
// mmap-then-close), leaving the device reachable ONLY through the VMA -- a
// handle-only walk would miss it and reopen the corruption window. Both walks
// run BEFORE vma_drain frees the VMAs; a device reached by both is reset twice
// (status=0 is idempotent). The reset writes through the kernel's permanent
// .base MMIO mapping, independent of the user mapping vma_drain tears down.
// Page-exclusive KObj_MMIO claims (mmio_handle.c overlap rejection) mean no
// OTHER live DRIVER owns a slot in the range; the one in-range slot the kernel
// itself drives -- virtio-rng -- is skipped inside virtio_mmio_reset_in_range
// (round-2 F2), so the reset never disturbs a device this Proc did not own.
//
// Called from every proc-exit handle-close site so every death path is
// covered before the pages free (#68 round-2 F4 -- the three-site topology):
// proc_close_handles_at_exit from exits() (the last-live-thread voluntary
// exit; live_peers-gated) AND from thread_exit_self (the last Thread out of
// a group terminate -- multi-thread exit_group incl. pouch _Exit, kills,
// fault-terminate), plus proc_free (the fallback: orphan/rollback paths whose
// table is still intact). NO lock: like the adjacent handle_table_free +
// vma_drain, this runs only on a quiesced Proc -- at the two at-exit sites
// the quiescence argument is live_peers == 0 (every peer has committed
// EXITING, whose residual execution never touches the table, and no new
// peer can spawn without a RUNNING thread); at proc_free all threads are
// reaped; at exec the caller is the Proc's one thread (proc_exec_claim,
// re-checked under p->threads_lock at the swap). Returns the device count
// for the regression tests.
//
// A driver that has released its KObj_MMIO claim (SYS_BURROW_DETACH + close the
// fd) while the device is still armed is in neither walk. Its device was stopped
// then: kobj_mmio_free_internal resets what lies in the range before the claim
// ends.
//
// The last addrspace_unref also runs walk (b), before its drain, and exec runs
// walk (a) when its drop of the space it leaves is the last (proc_exec_replace).

// (a) device-register claims held by an open fd.
static int quiesce_fd_devices(struct HandleTable *t) {
    int reset = 0;
    if (t) {
        struct Handle *h;
        for (hidx_t i = 0; (h = handle_next_live(t, &i)) != NULL; i++) {
            if (h->kind == KOBJ_PCI && h->obj) {
                // Warp-2 audit F8 (the #170 family): a PCI-transport
                // driver's device is NOT reachable through the MMIO arm
                // below -- its registers live in BARs the host bridge
                // decodes, which `virtio_mmio_reset_in_range` does not
                // cover. Without this every PCI driver (tapestryd's GPU +
                // 3 input functions, netd's NIC) stayed BUS-MASTER-ENABLED
                // across the fallback `state=ZOMBIE; proc_free()` path,
                // whose addrspace_unref frees the KObj_DMA pages BEFORE
                // handle_table_free reaches the KObj_PCI release quiesce.
                // Idempotent with `pci_release_bars_and_claim`.
                // V-2 (audit F1): a claim with a live BURROW_TYPE_HOSTMEM
                // mapping gets a DMA-only quiesce -- BUS_MASTER cleared (the
                // dead device cannot DMA) but MEM_SPACE KEPT, so a client's live
                // mapping never observes a MEM-decode-disabled BAR. MEM_SPACE
                // clears at the last kobj_pci_unref, once every hostmem burrow
                // (thus every client mapping) is gone. A concurrent last-burrow
                // free racing this read is benign: whichever path is last clears
                // MEM_SPACE, and the client is unmapped exactly when it does.
                struct KObj_PCI *kp = (struct KObj_PCI *)h->obj;
                if (__atomic_load_n(&kp->hostmem_burrows, __ATOMIC_ACQUIRE) > 0)
                    reset += kobj_pci_quiesce_dma_only(kp) ? 1 : 0;
                else
                    reset += kobj_pci_quiesce(kp) ? 1 : 0;
                continue;
            }
            if (h->kind == KOBJ_IRQ && h->obj) {
                struct KObj_PCI *kp = pci_irq_owner((struct KObj_IRQ *)h->obj);
                if (kp) {
                    if (__atomic_load_n(&kp->hostmem_burrows, __ATOMIC_ACQUIRE) > 0)
                        reset += kobj_pci_quiesce_dma_only(kp) ? 1 : 0;
                    else reset += kobj_pci_quiesce(kp) ? 1 : 0;
                }
            }
            if (h->kind != KOBJ_MMIO || !h->obj) continue;
            struct KObj_MMIO *k = (struct KObj_MMIO *)h->obj;
            reset += virtio_mmio_reset_in_range(k->pa, k->size);
        }
    }

    return reset;
}

// (b) device-register claims held ONLY by a BURROW_TYPE_MMIO mapping. The caller
// has established that nobody else holds `as`: proc_quiesce_owned_devices by
// reading the count, addrspace_unref by dropping the last reference.
int addrspace_quiesce_mapped_devices(struct AddrSpace *as) {
    if (!as) return 0;
    int reset = 0;
    // The walk reads the list without its lock, and the weft reaper is the one
    // cross-Proc writer of it: it unmaps under the lock, and only while
    // `quiesced` is clear, which it reads under that lock. Setting the flag
    // under the lock therefore waits out an unmap already under way and keeps
    // every later one out. Every caller walks a space no other owner holds (the
    // exit close and the reap read one owner; at the last owner none is left),
    // so nothing else here wants the list again before its drain.
    spin_lock(&as->lock);
    as->quiesced = true;
    spin_unlock(&as->lock);
    for (struct Vma *v = as->vmas; v; v = v->next) {
        struct Burrow *b = v->burrow;
        if (!b || b->type != BURROW_TYPE_MMIO || !b->kobj_mmio) continue;
        if (b->kobj_pci) {
            // PCI BAR mappings can outlive a closed PCI handle. Quiesce DMA
            // before tearing down ANY of this address space's DMA buffers.
            struct KObj_PCI *kp = b->kobj_pci;
            if (__atomic_load_n(&kp->hostmem_burrows, __ATOMIC_ACQUIRE) > 0)
                reset += kobj_pci_quiesce_dma_only(kp) ? 1 : 0;
            else
                reset += kobj_pci_quiesce(kp) ? 1 : 0;
            continue;
        }
        struct KObj_MMIO *k = b->kobj_mmio;
        reset += virtio_mmio_reset_in_range(k->pa, k->size);
    }
    return reset;
}

VISIBLE_IF_KERNEL_TESTS
int proc_quiesce_owned_devices(struct Proc *p) {
    if (!p) return 0;
    int reset = quiesce_fd_devices(p->handles);

    // (b) device-register claims held ONLY by a BURROW_TYPE_MMIO mapping (fd
    // closed after SYS_MMIO_MAP). Independent of (a): a NULL handle table does
    // not imply no mapped devices.
    // LINEAGE L-1: `as == NULL` (kernel-only Proc, or a proc_alloc rollback that
    // failed before addrspace_alloc) means no VMA list, so no mapped devices.
    //
    // L-3: and only the LAST holder of the address space walks it. The mapping
    // belongs to the space, not to this Proc, so while a sharer survives the
    // device is still mapped and may still be driven -- resetting it here would
    // pull the hardware out from under a living driver, the same premature
    // teardown as draining the VMA list early, one layer down.
    //
    // The count is stable to read here, but NOT for the reason this comment used
    // to give (L-7 F6). It said "this Proc is a ZOMBIE with no threads", which
    // stopped being true at #68: the primary caller is now
    // proc_close_handles_at_exit, which runs in a deliberately-opened RUNNING +
    // ALIVE window with a live thread. The property survives on refcount shape
    // instead -- a second holder means ref >= 2 for as long as that holder
    // lives, so only the sole remaining holder can ever observe 1, and once it
    // does, nothing can raise the count behind it: the only way to take a
    // reference is an rfork, which needs a running thread of a Proc that already
    // holds one. Reading 1 therefore means "sole, and staying sole".
    //
    // Walk (a) needs no such gate: handle tables are per-Proc and hardware
    // handles are non-transferable (I-5), so no second Proc can hold this
    // device's fd.
    //
    // L-3c-1 landed the handle-table copy this comment used to name as the
    // thing that WOULD break it (#119), and the property survives BECAUSE the
    // copy SKIPS hardware handles. That is not incidental -- it is the concrete
    // form of the abstract I-5 argument: had the copy carried them, a forked
    // child's DEATH would run this walk and reset device registers its parent
    // is still driving. Any future change that lets a hardware handle reach a
    // second Proc must add a sole-ownership gate here, exactly like walk (b).
    //
    // A dying Proc reads the count here at its exit close and drops its reference
    // later, so two holders leaving at once can each read the other's reference and
    // both skip this walk. The last
    // drop therefore repeats it before the drain frees anything; this
    // call stays for what must be quiet before this Proc's own handles close, since
    // a DMA buffer held only by a handle frees at that close.
    if (addrspace_owner_count(p->as) == 1)
        reset += addrspace_quiesce_mapped_devices(p->as);
    return reset;
}

#ifdef KERNEL_TESTS
// Devices reset by exec's walk (a), summed over every exec, and the stamp of its
// latest run.
static u64 g_exec_device_resets;
static u64 g_exec_walk_a_seq;
u64 proc_exec_device_resets_for_test(void) {
    return __atomic_load_n(&g_exec_device_resets, __ATOMIC_ACQUIRE);
}
u64 proc_exec_walk_a_seq_for_test(void) {
    return __atomic_load_n(&g_exec_walk_a_seq, __ATOMIC_ACQUIRE);
}
#endif

// I-39 (DEBUG-FS-DESIGN 3.3): a holder leaving an address space leaves what it
// held in the image's record, because the bytes outlive it -- an RFMEM child
// keeps the image its creator filled, and the image join would otherwise stop
// weighing the creator when it goes. A live Proc's caps only grow, so the caps it
// carries as it leaves are every cap it held. Every departure calls this: the exec's
// and the exit's (proc_leave_space_locked), and proc_free.
static void addrspace_record_holder(struct AddrSpace *as, const struct Proc *p) {
    if (!as) return;
    __atomic_fetch_or(&as->caps_ever, __atomic_load_n(&p->caps, __ATOMIC_ACQUIRE),
                      __ATOMIC_RELAXED);
    __atomic_fetch_or(&as->guards_ever,
                      __atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_IMAGE_GUARDS,
                      __ATOMIC_RELAXED);
}

VISIBLE_IF_KERNEL_TESTS
void proc_free(struct Proc *p) {
    if (!p)                       extinction("proc_free(NULL)");
    // Magic check catches double-free and corrupt-Proc passes. SLUB's
    // freelist write at kmem_cache_free clobbers magic; subsequent free
    // reads the clobbered value and trips here.
    if (p->magic != PROC_MAGIC)   extinction("proc_free of corrupted or already-freed Proc");
    if (p == g_kproc)             extinction("proc_free attempted on kproc");
    if (p->thread_count)          extinction("proc_free with live threads (caller must drain)");
    if (p->threads)               extinction("proc_free with non-NULL threads list");
    if (p->live_threads)          extinction("proc_free with live_threads != 0");
    if (p->children)              extinction("proc_free with live children (caller must reap or re-parent)");
    if (__atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))
        extinction("proc_free of a Proc whose calls still hold memory");
    if (__atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED))
        extinction("proc_free of a Proc whose exec's turn was not given back");
    // P2-D: state must be ZOMBIE (came through exits) — no other path
    // legitimately reaches proc_free in the lifecycle. ALIVE means we
    // forgot exits; INVALID means we're freeing an uninitialized Proc.
    if (p->state != PROC_STATE_ZOMBIE)
        extinction("proc_free of non-ZOMBIE Proc (lifecycle violation)");

    // specs/poll_owed.tla Free. The reap cancelled the walks owed to this
    // Proc's lists (an unpublished Proc never owed one) and no event can reach
    // it now; the walks begun before the reap keep a bookmark on its lists
    // until they finish, and nothing below may run until then.
    if (p->child_owed.chain || (p->notes && p->notes->owed.chain))
        extinction("proc_free of a Proc still owed a hook walk (the reap did not cancel it)");
    poll_waiter_list_await_unmarked(&p->child_waiters);
    if (p->notes) poll_waiter_list_await_unmarked(&p->notes->poll_list);

    // RW-7 R3-F1: stop any virtio device this Proc drove BEFORE vma_drain /
    // handle_table_free free its KObj_DMA pages back to the buddy (a still-
    // armed device would DMA into recycled memory). No-op when p->handles is
    // already NULL -- since #68 that is EVERY exit path (exits()'s
    // live_peers-gated close + thread_exit_self's last-out close both
    // quiesce + NULL the table); this does real work only for the direct
    // `state=ZOMBIE; proc_free()` orphan/rollback paths whose table is
    // still intact (round-2 F4).
    srv_proc_exit_notify(p); // also covers construction/rollback frees
    proc_quiesce_owned_devices(p);

    // A Proc that ran left its space at its exit. What still has one was never
    // published (the proc_alloc_in and rfork rollbacks), or is a unit fixture's: the
    // record then repeats caps the parent already holds, or is the fixture's own.
    addrspace_record_holder(p->as, p);

    // P3-Da: release the address space here, BEFORE handle_table_free. The
    // ordering is the original one and the reason is unchanged -- the drain
    // (now inside addrspace_unref) carries each Vma's burrow_unmap, and doing
    // that before handle closure is the right order because handle closure
    // independently does burrow_unref (handle_count--), and a BURROW with
    // mapping_count > 0 must NOT free even if handle_count drops to 0 (per
    // specs/burrow.tla NoUseAfterFree).
    //
    // L-3: this used to be a bare vma_drain(p), with addrspace_unref following
    // much later. Both now happen here, because under RFMEM a Proc's death is
    // no longer the same event as its address space's: if a sharer survives,
    // this drops `ref` to a nonzero value and the mappings correctly stay.
    // Nothing below touches p->as.
    addrspace_unref(p->as);
    p->as = NULL;

    // P2-Eb: release the territory. Most Procs have a private territory
    // (refcount 1; freed here). Phase 5+ shared territories decrement
    // refcount and free only at last release.
    territory_unref(p->territory);
    p->territory = NULL;

    // P2-Fc: release the handle table. #926: normally ALREADY closed at
    // exit (proc_close_handles_at_exit on the exits()/thread_exit_self
    // zombie path NULLs p->handles), so this is a handle_table_free(NULL)
    // no-op for the common case -- a Proc's fds close at process exit, not
    // here at reap. This call remains the fallback for the direct
    // `state=ZOMBIE; proc_free()` paths (orphan re-parent / early-boot
    // alloc rollback) that never run the at-exit close, so p->handles is
    // still set there. The handle-close cascade includes any open devnotes
    // Spoors -- devnotes_close clears Spoor state without touching
    // p->notes, so the queue stays valid for the notes_queue_free below
    // (and the at-exit close preserves the same close-before-free order:
    // exit precedes reap).
    handle_table_free(p->handles);
    p->handles = NULL;
    devmem_say();               // what a driver has left behind, in one line

    // P6-pouch-signals-impl: release the note queue. Must run AFTER
    // handle_table_free so any devnotes_close fires before the queue is
    // freed (otherwise a close-side read of q->waiters / q->poll_list
    // would UAF). NULL-tolerant: a Proc that failed allocation pre-notes
    // (e.g., handle_table_alloc OOM rollback) reaches here with notes ==
    // NULL — no-op safe.
    if (p->notes) {
        notes_queue_free(p->notes);
        p->notes = NULL;
    }

    // I-34: release the per-Proc hardware allowance (NULL-tolerant). A plain
    // heap struct, independent of the handle/notes/VMA frees above.
    allowance_free(p);

    // G15: drop this Proc's reference on its environment group (NULL-tolerant).
    // Like the allowance, a plain heap struct independent of the frees above. An
    // open /env/NAME handle holds a reference too (ARCH 9.7), so the group is
    // freed here -- every entry's value and the struct -- only if nothing
    // opened in it is still open; otherwise its last close frees it.
    env_free(p);

    // VIVARIUM V-4a-0: drop this Proc's ref on its executable's #66 Path.
    // NULL-tolerant (path_unref ignores NULL), and shared with any Spoor /
    // forked child still naming the same binary -- the Path frees only with
    // its last holder. Safe here because /proc readers hold g_proc_table_lock
    // and a Proc reaches proc_free only after leaving the table.
    path_unref(p->exe_path);
    p->exe_path = NULL;

    // 8a-2b (I-39): release the per-Proc HW-breakpoint table (NULL-tolerant). A
    // plain heap struct freed ONLY here at reap -- never at detach -- so the
    // ctx-switch install hook (hwdebug_switch_in) never derefs freed memory
    // (every thread was reaped + on_cpu-spun before proc_free, so no CPU is in a
    // switch-in for this Proc). detach clears the table (bp_count=0) but leaves
    // it allocated for this final free.
    hwdebug_free(p->debug_hw);
    p->debug_hw = NULL;

    // VIVARIUM V-6b: release the per-Proc Linux signal dispositions. Same
    // discipline as debug_hw, and since #254 this is the ONLY free -- exec
    // resets the table in place rather than freeing it, precisely so that the
    // pointer is stable for the whole life of the Proc.
    //
    // State the safety over the READER SET, not over one reader: the table is
    // read lock-free by threads of `p` (the EL0-return delivery tail) AND from
    // other Procs' CPUs (notes_post's SIG_IGN hook, notes_arm_intr_terminate_
    // locked, the ^Z fan's disposition gate). Naming only the first is what
    // made exec's free look safe for as long as it did.
    //
    // Sound here for a reason that covers both, and that no future reader can
    // fall outside of: this frees a field of a Proc that is ITSELF being freed.
    // A cross-Proc reader must hold `p` to reach `p->sigtab`, so any caller
    // that could observe this free already has a dangling Proc -- a Proc
    // lifetime violation, which is a different and louder bug. The intra-Proc
    // half is bounded too (every thread was reaped and on_cpu-spun before
    // proc_free runs, so no CPU is inside a delivery for this Proc).
    kfree(p->sigtab);
    p->sigtab = NULL;

    // VIVARIUM V-5: release the per-Proc Linux socket table, same discipline.
    // A socket's ctl/data Spoors live in the handle table, and the Spoors the
    // rows hold -- the readiness cache (NP-5) and each socket()-born row's ctl
    // identity -- were released with it at exit (proc_close_handles_at_exit).
    // On the direct `state=ZOMBIE; proc_free()` paths that never ran that close,
    // any still held are clunked here, with the same Tclunk the
    // handle_table_free above sends there.
    viv_socktab_free(p->socktab);
    p->socktab = NULL;

    // (The address space was released above, before handle_table_free -- see
    // the P3-Da comment there for why that ordering, and addrspace.h for why
    // dropping the page table needs no TLB maintenance.)
    fid_payer_unref(p->fid_payer);
    p->fid_payer = NULL;
    account_unref(p->account);
    kmem_cache_free(g_proc_cache, p);
    // R5-H F79: atomic counter bump.
    __atomic_fetch_add(&g_proc_destroyed, 1u, __ATOMIC_RELAXED);
}

u64 proc_total_created(void)   { return __atomic_load_n(&g_proc_created, __ATOMIC_RELAXED); }
#ifdef KERNEL_TESTS
u64 proc_total_destroyed(void) { return __atomic_load_n(&g_proc_destroyed, __ATOMIC_RELAXED); }
#endif // KERNEL_TESTS

// =============================================================================
// P4-C: Proc lookup for devproc (by pid + iterate-all).
// =============================================================================
//
// Both walkers DFS from kproc through the children/sibling tree. The
// proc-table forms a rooted tree with kproc at the root; every Proc
// alive has a path from kproc through parent pointers (init is a child
// of kproc, and orphans re-parent on exit to init-else-kproc per
// proc_reparent_children — both stay inside the kproc-rooted tree).

// The Proc after `q` in a pre-order walk of `root`'s subtree; NULL once the walk
// is done. Nothing bounds the tree's DEPTH -- PROC_CHILD_MAX caps a parent's
// children, and an EL0 program can build P1 -> P2 -> ... -> PN with one child
// each -- so no walk may spend a stack frame per level on a 16 KiB kernel stack;
// the parent and sibling links already hold the return path. PRECONDITION: the
// caller holds g_proc_table_lock, which keeps the links stable across the walk:
// they are written only by fork, the reap, and a dying Proc's own exit, never
// from inside a walk.
static struct Proc *proc_walk_next(const struct Proc *root, struct Proc *q) {
    if (q->children) return q->children;
    while (q && q != root && !q->sibling) q = q->parent;
    return (!q || q == root) ? NULL : q->sibling;
}

// PRECONDITION: caller holds g_proc_table_lock.
static struct Proc *proc_find_by_pid_walk(struct Proc *root, int pid) {
    for (struct Proc *q = root; q; q = proc_walk_next(root, q))
        if (q->pid == pid) return q;
    return NULL;
}

struct Proc *proc_find_by_stripes_locked(u64 stripes) {
    if (stripes == 0) return NULL;
    for (struct Proc *q = kproc(); q; q = proc_walk_next(kproc(), q))
        if (q->stripes == stripes && q->state == PROC_STATE_ALIVE) return q;
    return NULL;
}

struct Proc *proc_find_by_pid(int pid) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *p = proc_find_by_pid_walk(kproc(), pid);
    proc_table_lock_release(s);
    return p;
}

// Pre-order. Returns the first non-zero callback result; 0 if all callbacks
// returned 0. PRECONDITION: caller holds g_proc_table_lock.
static int proc_for_each_walk(struct Proc *root,
                              int (*cb)(struct Proc *, void *), void *arg) {
    for (struct Proc *q = root; q; q = proc_walk_next(root, q)) {
        int rv = cb(q, arg);
        if (rv) return rv;
    }
    return 0;
}

int proc_for_each(int (*callback)(struct Proc *p, void *arg), void *arg) {
    irq_state_t s = proc_table_lock_acquire();
    int rv = proc_for_each_walk(kproc(), callback, arg);
    proc_table_lock_release(s);
    return rv;
}

// #150 (the VIVARIUM getppid row). `parent` is rewritten by
// proc_reparent_children when a parent exits, so a lockless read can hand back a
// pointer whose Proc is reaped and freed before the deref -- which is why the
// two existing readers (devproc.c:256, devctl.c:169) both run INSIDE
// proc_for_each and neither takes the lock itself. This exists so a caller
// outside proc.c can ask the same question without walking the whole tree to
// find one Proc's parent, and so the locking lives here with the rest of the
// tree discipline rather than being re-derived per call site.
//
// 0 for a parentless Proc, and 0 for a child of kproc, whose pid is 0: init,
// and an orphan adopted while init is not alive (proc_reparent_children falls
// back to kproc). Only kproc is genuinely parentless. Linux also reports 0 for
// a parent outside the caller's pid namespace, so the value needs no
// translation.
int proc_parent_pid(struct Proc *p) {
    if (!p) return 0;
    irq_state_t s = proc_table_lock_acquire();
    int ppid = p->parent ? p->parent->pid : 0;
    proc_table_lock_release(s);
    return ppid;
}

// =============================================================================
// PTY-1a (PTY-DESIGN.md section 4): POSIX sessions + process groups.
// =============================================================================
//
// sid/pgid live on struct Proc (rfork-inherited; own-session default for a
// parentless Proc). Every operation runs find + validate + mutate under ONE
// g_proc_table_lock hold -- the children list, the table linkage, and
// sid/pgid are all guarded fields, and splitting the hold would let a
// concurrent exit / setpgid / rfork invalidate a checked premise.
//
// Errno discipline: -T_E_ACCES for every POSIX-EPERM contour (the errno.h
// warning: -T_E_PERM would alias the bare -1 sentinel), -T_E_SRCH for
// no-such-process, -T_E_INVAL for a negative pgid. The PTY-3 boundary-line
// re-maps ACCES -> EPERM at the libc surface.

// Lock-held: does process group `pgid` exist within session `sid`? POSIX: a
// group persists while it has ANY member (the leader may already be gone), so
// existence is a membership scan, not a leader lookup. ZOMBIEs do not count
// as members for setpgid-target purposes (a group of only corpses is not a
// group you can join).
struct pgrp_scan_ctx { u32 pgid; u32 sid; };
static int pgrp_exists_cb(struct Proc *q, void *arg) {
    struct pgrp_scan_ctx *c = arg;
    return (q->state == PROC_STATE_ALIVE
            && q->pgid == c->pgid && q->sid == c->sid) ? 1 : 0;
}

// Lock-held: is another process in the group numbered `pgid`? In any session, and a corpse
// counts: its parent still finds it by that number.
struct pgrp_others_ctx { u32 pgid; const struct Proc *self; };
static int pgrp_others_cb(struct Proc *q, void *arg) {
    const struct pgrp_others_ctx *c = arg;
    return (q != c->self && q->pgid == c->pgid) ? 1 : 0;
}

// proc_setsid -- SYS_SETSID core. The caller becomes the leader of a new
// session + a new group (sid = pgid = pid) with NO controlling terminal.
// POSIX: fails if the caller is ALREADY a process-group leader -- else the
// leader's own group would be left spanning two sessions -- or if anybody else
// is still in the group that has the caller's number. The controlling-
// terminal drop is structural at PTY-1a: the pts registry that can hold a
// session<->pts binding lands at PTY-1c, and its acquisition path checks
// "caller is a session leader with no existing ctty" against the registry,
// so a fresh setsid session starts clean by construction; when the registry
// exists, this core also clears any binding owned by the OLD session iff
// the caller was its leader (wired at PTY-1d).
int proc_setsid(struct Proc *p) {
    if (!p) return -1;
    irq_state_t s = proc_table_lock_acquire();
    // POSIX EPERM: it leads its group, or it led one and left it with others in it. The new
    // session's group would have their number, and a signal to a group goes by the number.
    struct pgrp_others_ctx ctx = { .pgid = (u32)p->pid, .self = p };
    if (p->pgid == (u32)p->pid || proc_for_each_walk(kproc(), pgrp_others_cb, &ctx)) {
        proc_table_lock_release(s);
        return -T_E_ACCES;
    }
    struct pts_wakes wakes = { .n = 0 };
    pts_interaction_invalidate_locked(p, false, &wakes);
    p->sid  = (u32)p->pid;
    p->pgid = (u32)p->pid;
    proc_table_lock_release(s);
    pts_interaction_wake(&wakes);
    return p->pid;
}

// proc_setpgid -- SYS_SETPGID core. POSIX rules, one lock hold:
//   pid 0 = the caller; pgid 0 = the target's own pid (mint a new group).
//   The target must be the caller or a LIVE direct child (-T_E_SRCH).
//   The target must share the caller's session and must not be a session
//   leader (EPERM contour -> -T_E_ACCES).
//   pgid must equal the target's pid (minting) or name an existing group in
//   the CALLER's session (EPERM contour -> -T_E_ACCES).
// The POSIX "child already exec'd -> EACCES" rule has no analog (spawn is a
// fused fork+exec); the self-or-child + same-session rules carry the
// security weight. A ZOMBIE target is -T_E_SRCH: the mutation is meaningless
// on a corpse, and PTY-1e's waitpid(-pgid) reads a zombie's pgid for reap
// matching -- moving a corpse between groups mid-wait would be a seam.
int proc_setpgid(struct Proc *self, int pid, int pgid) {
    if (!self) return -1;
    if (pgid < 0) return -T_E_INVAL;
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *target = NULL;
    if (pid == 0 || pid == self->pid) {
        target = self;
    } else {
        for (struct Proc *c = self->children; c; c = c->sibling) {
            if (c->pid == pid) { target = c; break; }
        }
    }
    if (!target || target->state != PROC_STATE_ALIVE) {
        proc_table_lock_release(s);
        return -T_E_SRCH;
    }
    if (target->sid != self->sid || (u32)target->pid == target->sid) {
        proc_table_lock_release(s);
        return -T_E_ACCES;
    }
    u32 want = (pgid == 0) ? (u32)target->pid : (u32)pgid;
    if (want != (u32)target->pid) {
        struct pgrp_scan_ctx ctx = { .pgid = want, .sid = self->sid };
        if (!proc_for_each_walk(kproc(), pgrp_exists_cb, &ctx)) {
            proc_table_lock_release(s);
            return -T_E_ACCES;          // POSIX EPERM: no such group in session
        }
    }
    struct pts_wakes wakes = { .n = 0 };
    pts_interaction_invalidate_locked(target, false, &wakes);
    target->pgid = want;
    proc_table_lock_release(s);
    pts_interaction_wake(&wakes);
    return 0;
}

// proc_getpgid / proc_getsid -- SYS_GETPGID/GETSID cores. pid 0 = the
// caller. Read-only introspection, no privilege gate (POSIX getpgid(2)/
// getsid(2); /proc exposes more). ZOMBIEs answer: a zombie still HAS a pgid
// -- PTY-1e's waitpid(-pgid) matches zombie children by it, and a shell may
// legitimately getpgid a child that already exited. One lock hold covers
// find + read (the walk only reaches table-linked Procs; unlinking requires
// the same lock, so the deref is safe).
int proc_getpgid(struct Proc *self, int pid) {
    if (!self) return -1;
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *target = (pid == 0) ? self : proc_find_by_pid_walk(kproc(), pid);
    int rv = target ? (int)target->pgid : -T_E_SRCH;
    proc_table_lock_release(s);
    return rv;
}

int proc_getsid(struct Proc *self, int pid) {
    if (!self) return -1;
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *target = (pid == 0) ? self : proc_find_by_pid_walk(kproc(), pid);
    int rv = target ? (int)target->sid : -T_E_SRCH;
    proc_table_lock_release(s);
    return rv;
}

// =============================================================================
// P2-D: rfork / exits / wait_pid
// =============================================================================

// Link a child Proc onto a parent's children list (head insertion).
//
// PRECONDITION (P3-A, R5-H F75 close): caller must hold
// `g_proc_table_lock`. This function mutates `parent->children`,
// `child->parent`, and `child->sibling` — all guarded fields.
static void proc_link_child(struct Proc *parent, struct Proc *child) {
    child->parent  = parent;
    child->sibling = parent->children;
    parent->children = child;
    // #65 (I-32): child_count == the length of `children`. Atomic (under the
    // lock here, but a cross-Proc /proc reader loads it without the lock).
    __atomic_fetch_add(&parent->child_count, 1u, __ATOMIC_RELEASE);
}

// Unlink a child from its parent's children list. The child's state is
// expected to be ZOMBIE (post-exits); after unlink, caller proc_frees
// the child.
//
// PRECONDITION (P3-A): caller must hold `g_proc_table_lock`.
static void proc_unlink_child(struct Proc *parent, struct Proc *child) {
    if (parent->children == child) {
        parent->children = child->sibling;
    } else {
        struct Proc *prev = parent->children;
        while (prev && prev->sibling != child) prev = prev->sibling;
        if (!prev) extinction("proc_unlink_child: child not in parent's list");
        prev->sibling = child->sibling;
    }
    child->sibling = NULL;
    child->parent  = NULL;
    // specs/poll_owed.tla Unlink: no walk begins on a reaped Proc. Its threads
    // are gone, so the walks owed to its lists owe no hook anything.
    poll_owed_cancel(&child->child_owed);
    if (child->notes) poll_owed_cancel(&child->notes->owed);
    // #65 (I-32): keep child_count == list length. Guarded so a (corruption-
    // induced) zero never wraps to UINT32_MAX.
    if (__atomic_load_n(&parent->child_count, __ATOMIC_RELAXED) > 0)
        __atomic_fetch_sub(&parent->child_count, 1u, __ATOMIC_RELEASE);
}

// Re-parent a Proc's children to init (g_init_proc) on exit -- ARCH
// section 7.9 step 6. Fallback to kproc while init is not up (early
// boot before joey exists, the in-kernel test phase, or after init
// itself died): orphans created then must still get a valid parent.
// init (joey) runs a wait-any WNOHANG sweep in its supervisor loop, so
// adopted orphans are reaped instead of leaking as permanent zombies
// (the pre-2B-F3 defect: kproc never calls wait_pid for arbitrary
// orphans, so a kproc-adopted orphan that exited leaked its Proc).
//
// PRECONDITION (P3-A, R5-H F75 close): caller must hold
// `g_proc_table_lock`. This function rewrites every reparented child's
// `parent` and `sibling` pointers — the exact mutations the F75 race
// targeted. Holding the lock here closes the race against any child's
// concurrent `exits()` that reads `p->parent`. The same lock makes the
// g_init_proc read here atomic with the clear in proc_become_zombie_
// locked: a dying init's own reparent runs AFTER its clear (program
// order in the same critical section), so `adopter == p` is
// structurally unreachable -- the check below is belt.
//
// Adopted-ZOMBIE wakeup: a child that is ALREADY a zombie at adoption
// generated its exits()-side wakeup against the OLD parent (now dying),
// so without a fresh wake the adopter could sleep in a blocking
// wait-any over a reapable zombie until some unrelated child exits
// (I-9-shaped lost-wake). Wake the adopter's child_waiters once if any
// adoptee arrived ZOMBIE -- every Thread of the adopter waiting in
// wait_pid_for re-scans (#344 multi-waiter). Lock order proc_table_lock ->
// list -> rendez is the established exits() discipline; the adopter is alive
// under the lock
// (kproc never dies; a dead init was cleared before this read). No
// child_exit note is re-posted: the note was delivered to the
// then-parent at exit time, and wait_pid re-discovers zombies by
// walking p->children (the documented note-loss recovery).
static void proc_reparent_children(struct Proc *p) {
    struct Proc *adopter = g_init_proc;
    if (!adopter || adopter == p || adopter->state != PROC_STATE_ALIVE)
        adopter = g_kproc;
    bool adopted_zombie = false;
    while (p->children) {
        struct Proc *c = p->children;
        p->children = c->sibling;
        c->parent = adopter;
        c->sibling = adopter->children;
        adopter->children = c;
        // #80: name the orphan HERE, the one point where the kernel still holds
        // both Procs. joey's reaper sees only a pid, so its "reaped child
        // pid=N" was undecidable from the log alone -- this line pairs with it.
        // Rare + notable by construction: Thylacine has no daemonize idiom (joey
        // spawns its servers directly), so an adoption means some Proc exited
        // with a live child, and a kproc-adopted one never gets reaped at all.
        // #126: this goes through the TX RING (the cons_diag_line API), NEVER
        // the direct uart_* path. uart_putc's #67 bound is 20 ms PER BYTE, and
        // this line is ~90 bytes emitted back-to-back while holding
        // g_proc_table_lock -- which proc.c takes irqsave 40 times and plain 0
        // times. So against a stalled host consumer the direct path held the
        // GLOBAL process-table lock IRQ-masked for ~1.8 s per adoption:
        // precisely the interrupt-dead stall #67's bound was introduced to
        // prevent, reconstituted by iterating it. A per-item bound is not a
        // per-operation bound. The line never spins and never sleeps (leaf
        // locks only, woken outside), so this emit costs a bounded handful of
        // MMIO accesses however stalled the console is -- and it reaches the
        // framebuffer console too (#76), which uart_* does not. And it is ONE
        // push (ARCH 23.5.2 "UNIT ATOMICITY"): the per-token predecessor pushed
        // each byte under its own hold, and warden's exit burst of these lines
        // interleaved byte-for-byte with tapestryd's posture line on another
        // CPU (`ttaappeessttrryydd`, thyla-pi). name[] is always NUL-terminated
        // (proc_set_name) and "" on a never-exec'd Proc.
        u8 bytes[CONS_DIAG_LINE_MAX];
        struct cons_diag_line dl;
        cons_diag_line_init(&dl, bytes, sizeof(bytes));
        cons_diag_line_puts(&dl, "proc: orphan pid=");
        cons_diag_line_putdec(&dl, (u64)c->pid);
        cons_diag_line_puts(&dl, " name=\"");
        cons_diag_line_puts(&dl, c->name);
        cons_diag_line_puts(&dl, "\" (parent pid=");
        cons_diag_line_putdec(&dl, (u64)p->pid);
        cons_diag_line_puts(&dl, " name=\"");
        cons_diag_line_puts(&dl, p->name);
        cons_diag_line_puts(&dl, "\" exiting) -> adopted by pid=");
        cons_diag_line_putdec(&dl, (u64)adopter->pid);
        cons_diag_line_puts(&dl, "\n");
        cons_diag_line_emit(&dl);
        // #65 (I-32): reparent splices directly (no proc_link/unlink_child), so
        // rebase both counts to keep child_count == list length. p is dying
        // (its count is about to vanish) but track it symmetrically anyway.
        __atomic_fetch_add(&adopter->child_count, 1u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&p->child_count, __ATOMIC_RELAXED) > 0)
            __atomic_fetch_sub(&p->child_count, 1u, __ATOMIC_RELEASE);
        if (c->state == PROC_STATE_ZOMBIE)
            adopted_zombie = true;
    }
    if (adopted_zombie)
        proc_wake_or_owe(&adopter->child_owed);
}

// =============================================================================
// #65 (invariant I-32): the per-Proc resource floor
// =============================================================================

bool proc_resource_exempt(const struct Proc *p) {
    // The TCB (PRINCIPAL_SYSTEM: kproc + the boot/service chain) is unbounded so
    // the floor cannot pinch the FS server / the orphan-adopter / the kthread
    // root. Unforgeable: no post-login Proc can acquire PRINCIPAL_SYSTEM
    // (CAP_SET_IDENTITY rejects it), and principal_id is immutable on a running
    // Proc -> a plain read is sound. NULL -> non-exempt (fail-closed).
    return p && p->principal_id == PRINCIPAL_SYSTEM;
}

bool proc_call_charge(struct Proc *p, u32 pages) {
    if (!p) return false;
    if (proc_resource_exempt(p)) return true;
    const u32 most = __atomic_load_n(&p->page_budget, __ATOMIC_RELAXED);
    u32 cur = __atomic_load_n(&p->call_pages, __ATOMIC_RELAXED);
    do {
        if (cur > most || pages > most - cur) return false;
    } while (!__atomic_compare_exchange_n(&p->call_pages, &cur, cur + pages, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return true;
}

void proc_call_uncharge(struct Proc *p, u32 pages) {
    if (pages == 0 || proc_resource_exempt(p)) return;
    if (__atomic_fetch_sub(&p->call_pages, pages, __ATOMIC_RELAXED) < pages)
        extinction("proc_call_uncharge: more pages given back than the calls held");
}

static void *call_block(struct Proc *p, size_t n, unsigned flags) {
    u32 pages = kmalloc_user_pages(n);
    // Counted before it is taken, so peers cannot each find room for the last block.
    if (pages == 0 || !proc_call_charge(p, pages)) return NULL;
    void *block = kmalloc_user(n, flags, proc_resource_exempt(p));
    if (!block) proc_call_uncharge(p, pages);
    return block;
}

void *proc_call_alloc(struct Proc *p, size_t n) { return call_block(p, n, 0); }

void proc_call_free(struct Proc *p, void *block, size_t n) {
    if (!block) return;
    kfree(block);
    proc_call_uncharge(p, kmalloc_user_pages(n));
}

// CF-3 A audit F1: the per-Proc bounce budget (an I-32-shaped resource axis). It is TRANSIENT
// kernel memory that a Proc can hold across an indefinitely-blocking dev->read/write (a
// held-open pipe, an idle /net socket, a hung server) -- unbudgeted, threads x SYS_RW_MAX of
// order-5 heap per Proc, fork-aggregable and buddy-fragmenting. PRINCIPAL_SYSTEM is exempt (the
// TCB pattern shared with page/thread/child caps); charge and uncharge gate on the same
// predicate, so the counter stays balanced.
static bool bounce_charge(struct Proc *p, u64 bytes) {
    if (proc_resource_exempt(p)) return true;
    u64 cur = __atomic_load_n(&p->bounce_bytes, __ATOMIC_RELAXED);
    do {
        if (cur + bytes > (u64)PROC_BOUNCE_MAX) return false;
    } while (!__atomic_compare_exchange_n(&p->bounce_bytes, &cur, cur + bytes, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return true;
}

static void bounce_uncharge(struct Proc *p, u64 bytes) {
    if (proc_resource_exempt(p)) return;
    __atomic_fetch_sub(&p->bounce_bytes, bytes, __ATOMIC_RELAXED);
}

// By whole pages, whatever the heap makes of a small one.
static u64 stage_bytes(size_t n) { return (u64)kmalloc_user_pages(n) << PAGE_SHIFT; }

static void *stage_block(struct Proc *p, size_t n, unsigned flags) {
    const u64 bytes = stage_bytes(n);
    if (!p || bytes == 0) return NULL;
    if (!bounce_charge(p, bytes)) return call_block(p, n, flags);
    void *block = kmalloc(n, flags);
    if (!block) bounce_uncharge(p, bytes);
    return block;
}

void *proc_stage_alloc(struct Proc *p, size_t n) { return stage_block(p, n, 0); }
void *proc_stage_try(struct Proc *p, size_t n)   { return stage_block(p, n, KP_NOWAIT); }

// The block says which of the two paid for it.
void proc_stage_free(struct Proc *p, void *block, size_t n) {
    if (!block) return;
    if (kmalloc_is_user(block)) { proc_call_free(p, block, n); return; }
    kfree(block);
    bounce_uncharge(p, stage_bytes(n));
}

// LINEAGE L-2: these six are now POLICY ONLY. The counters live in the
// AddrSpace, so their arithmetic moved to addrspace.c with them; what stays here
// is the pair of things that are genuinely about the PROCESS -- "does this Proc
// have an address space at all" (kproc does not) and "is this Proc exempt"
// (PRINCIPAL_SYSTEM, the TCB). Splitting them is what lets exec charge a
// DETACHED address space it is still building, where there is no Proc to route
// the charge through.
//
// The as->lock precondition is unchanged and still belongs to the caller: it is
// what makes each cap EXACT against a sibling charge on the same address space.

bool proc_page_charge(struct Proc *p, u32 npages) {
    // The CAS discipline that used to live here moved WITH the counter to
    // addrspace.c (#130's argument, which must not be lost in the move):
    // charge/uncharge cannot assume a lock, because the uncharge sits where the
    // pages actually FREE -- a Loom's ring pages are released by loom_free,
    // reached from handle_close/handle_table_free, which hold no address-space
    // lock. A sibling thread's SYS_BURROW_ATTACH can interleave, so a plain
    // load-decide-store loses an update. addrspace_charge_pages therefore
    // re-decides inside a CAS loop rather than merely re-storing.
    //
    // The as->lock still matters, but only for the CAP DECISION: holding it
    // across check-then-charge is what makes the bound exact against a sibling.
    // Two concurrent charges from outside it can both pass and land,
    // overshooting by at most the smaller -- the documented I-32 "floor, not an
    // exact accountant" tolerance. The CAS guarantees no update is ever LOST,
    // which is the property an accounting bound cannot do without.
    if (!p || !p->as) return false;   // no address space: nothing to charge
    return addrspace_charge_pages(p->as, npages, proc_resource_exempt(p));
}

void proc_page_uncharge(struct Proc *p, u32 npages) {
    if (!p || !p->as) return;         // no address space: nothing to uncharge
    addrspace_uncharge_pages(p->as, npages);
}

// Exec swaps p->as under this lock and drops the old space after it, so the one found
// here stays whole until the release.
void proc_page_refund(struct Proc *p, u64 as_id, u32 npages) {
    if (!p) return;
    irq_state_t s = proc_table_lock_acquire();
    if (p->as && p->as->id == as_id) addrspace_uncharge_pages(p->as, npages);
    proc_table_lock_release(s);
}

void proc_page_refund_space(u64 as_id, u32 npages) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *q = kproc();
    while (q && !(q->as && q->as->id == as_id)) q = proc_walk_next(kproc(), q);
    if (q) addrspace_uncharge_pages(q->as, npages);
    proc_table_lock_release(s);
}

#ifdef KERNEL_TESTS
bool proc_vma_charge(struct Proc *p) {
    if (!p || !p->as) return false;   // no address space: nothing to charge
    return addrspace_charge_vma(p->as, proc_resource_exempt(p));
}

void proc_vma_uncharge(struct Proc *p) {
    if (!p || !p->as) return;         // no address space: nothing to uncharge
    addrspace_uncharge_vma(p->as);
}
#endif // KERNEL_TESTS

bool proc_shared_map_charge(struct Proc *p, u32 npages) {
    if (!p || !p->as) return false;   // no address space: nothing to charge
    return addrspace_charge_shared_map(p->as, npages, proc_resource_exempt(p));
}

void proc_shared_map_uncharge(struct Proc *p, u32 npages) {
    if (!p || !p->as) return;         // no address space: nothing to uncharge
    addrspace_uncharge_shared_map(p->as, npages);
}

u32 proc_held_limit_for(u32 principal_id, u32 page_budget) {
    if (principal_id == PRINCIPAL_SYSTEM) return ~0u;   // proc_resource_exempt's rule
    return page_budget < PROC_HELD_MAX_PAGES ? page_budget : PROC_HELD_MAX_PAGES;
}

u32 proc_held_limit(const struct Proc *p) {
    return proc_held_limit_for(p->principal_id,
                               __atomic_load_n(&p->page_budget, __ATOMIC_RELAXED));
}

// SQPOLL kthreads share the budget (fid-lift audit F1): the Proc's workers,
// whether they run under it or under kproc on its behalf. The live count, not
// thread_count: a thread stops counting at its EXITING commit, after which its
// joiner is woken, so a Proc that joined a thread may start another at once
// (ARCH 7.3.2, vote 7). The exited threads not yet freed are one per CPU.
static bool proc_thread_room_locked(struct Proc *p) {
    ASSERT_TL_HELD(p);
    return proc_resource_exempt(p) ||
           (u32)p->live_threads + (u32)p->loom_sqpoll_count <
               __atomic_load_n(&p->thread_budget, __ATOMIC_RELAXED);
}

bool proc_thread_cap_ok(struct Proc *p) {
    if (!p) return false;
    irq_state_t s = proc_threads_lock(p);
    bool ok = proc_thread_room_locked(p);
    proc_threads_unlock(p, s);
    return ok;
}

#ifdef KERNEL_TESTS
// A test runs a function at the top of the admits made by the thread that set
// it, so a claim lands between a spawn arm's lockless pre-checks and its admit
// (NULL clears). Compiled out of production.
static void (*g_admit_test_hook)(struct Proc *);
static struct Thread *g_admit_test_owner;

void proc_thread_admit_test_set_hook(void (*fn)(struct Proc *)) {
    __atomic_store_n(&g_admit_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_admit_test_hook, fn, __ATOMIC_RELEASE);
}
#endif

bool proc_thread_admit(struct Proc *p, struct Thread *nt) {
    if (!p || !nt || nt->proc != p) extinction("proc_thread_admit: thread not built for this Proc");
#ifdef KERNEL_TESTS
    void (*hook)(struct Proc *) = __atomic_load_n(&g_admit_test_hook, __ATOMIC_ACQUIRE);
    if (hook && __atomic_load_n(&g_admit_test_owner, __ATOMIC_RELAXED) == current_thread())
        hook(p);
#endif
    irq_state_t s = proc_threads_lock(p);
    // The claim is written under this lock (group_terminate), so the read is
    // exact: a thread linked now is one the death-wake walk will find. So is
    // an exec's (proc_exec_claim): a thread linked under it would only die.
    bool ok = __atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) == NULL &&
              p->exec_task == NULL &&
              proc_thread_room_locked(p);
    if (ok) thread_link_into_proc_locked(nt, p);
    proc_threads_unlock(p, s);
    return ok;
}

// Charge one SQPOLL kthread against the creating Proc's thread budget.
// Check-and-increment under one lock hold, as proc_thread_admit does for a
// thread. Always counts -- exempt Procs skip only the CAP, so the uncharge is
// unconditional.
bool proc_sqpoll_charge(struct Proc *p) {
    if (!p) return false;
    irq_state_t s = proc_threads_lock(p);
    bool ok = proc_thread_room_locked(p);
    if (ok) p->loom_sqpoll_count++;
    proc_threads_unlock(p, s);
    return ok;
}

void proc_sqpoll_uncharge(struct Proc *p) {
    if (!p) return;
    irq_state_t s = proc_threads_lock(p);
    if (p->loom_sqpoll_count > 0) p->loom_sqpoll_count--;
    proc_threads_unlock(p, s);
}

// Private rings may retire after creator exec/reap. Resolve by permanent
// stripes only under the process-table lock; no saved Proc address is read.
// Ticket consumption and decrement share that lock, including duplicate release.
struct sqpoll_ticket_ctx {
    u64 stripes;
    const struct AddrSpace *as;
    bool release;
    bool charged;
};
static int sqpoll_ticket_cb(struct Proc *p, void *arg) {
    struct sqpoll_ticket_ctx *c = arg;
    if (p->stripes != c->stripes) return 0;
    // The worker count, the live count it is admitted beside and the group
    // claim are all written under the Proc's thread lock, which nests inside
    // the table lock this walk holds.
    irq_state_t s = proc_threads_lock(p);
    if (c->release) {
        // An exec changes as, not the Proc's worker count. Zombie still has a
        // ledger; a fully reaped creator simply does not appear in the walk.
        if (p->loom_sqpoll_count > 0) p->loom_sqpoll_count--;
    } else if (p->state == PROC_STATE_ALIVE &&
               __atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) == NULL &&
               p->as == c->as && p->loom_sqpoll_count < 0x7fffffff &&
               proc_thread_room_locked(p)) {
        p->loom_sqpoll_count++;
        c->charged = true;
    }
    proc_threads_unlock(p, s);
    return 1;
}
bool proc_sqpoll_ticket_charge(u64 stripes, const struct AddrSpace *as,
                               struct ProcSqpollTicket *ticket) {
    if (!stripes || !as || !ticket) return false;
    irq_state_t s = proc_table_lock_acquire();
    struct sqpoll_ticket_ctx c = { stripes, as, false, false };
    if (!ticket->stripes) {
        proc_for_each_walk(kproc(), sqpoll_ticket_cb, &c);
        if (c.charged) ticket->stripes = stripes;
    }
    proc_table_lock_release(s);
    return c.charged;
}
void proc_sqpoll_ticket_release(struct ProcSqpollTicket *ticket) {
    if (!ticket) return;
    irq_state_t s = proc_table_lock_acquire();
    struct sqpoll_ticket_ctx c = { ticket->stripes, NULL, true, false };
    ticket->stripes = 0;
    if (c.stripes) proc_for_each_walk(kproc(), sqpoll_ticket_cb, &c);
    proc_table_lock_release(s);
}

VISIBLE_IF_KERNEL_TESTS
bool proc_child_cap_ok(struct Proc *p) {
    if (!p) return false;
    if (proc_resource_exempt(p)) return true;
    irq_state_t s = proc_table_lock_acquire();
    bool ok = p->child_count < PROC_CHILD_MAX;
    proc_table_lock_release(s);
    return ok;
}

// prowl-1 (PROWL-DESIGN.md section 3.2): stamp p->name with the basename of
// `path` (the last '/'-delimited component). See proc.h for the concurrency
// note (set once in the Proc's own exec path before it runs at EL0).
//
// The name is printed raw into text that is read by line and by column
// (/proc/<pid>/status, /ctl/procs, the console), and a file name may hold any
// byte but '/' and NUL: a newline would forge a line there, a space a column,
// ESC a terminal command. So the name has one alphabet, the printable ASCII
// graphics, and every other byte is stored as '?'.
void proc_set_name(struct Proc *p, const char *path, size_t len) {
    if (!p || !path || len == 0) return;
    size_t start = 0;
    for (size_t i = 0; i < len; i++)
        if (path[i] == '/') start = i + 1u;
    if (start >= len) return;   // trailing-slash / empty basename -- keep prior
    size_t j = 0;
    for (size_t i = start; i < len && path[i] != '\0' && j < PROC_NAME_MAX - 1u; i++) {
        u8 c = (u8)path[i];
        p->name[j++] = (c > 0x20u && c < 0x7fu) ? (char)c : '?';
    }
    p->name[j] = '\0';
}

// The word /ctl/procs and /proc/<pid>/status show for p's state: its lifecycle
// state, except that an ALIVE Proc under a job stop (a Ctrl-Z, a monitor's
// suspend) reads STOPPED -- the Unix ps T state, Plan 9's Stopped. The debugger's
// stop is not shown: it is the debugger's own view (I-39). A dying Proc is not
// stopped (DEBUG-FS-DESIGN 5g): its last thread runs its exit whatever stop it
// had. Both flags are read atomically; the caller pins p.
const char *proc_state_word(const struct Proc *p) {
    if (p->state == PROC_STATE_ALIVE &&
        __atomic_load_n(&p->job_stop_req, __ATOMIC_ACQUIRE) != 0 &&
        __atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) == NULL)
        return "STOPPED";
    switch (p->state) {
    case PROC_STATE_INVALID: return "INVALID";
    case PROC_STATE_ALIVE:   return "ALIVE";
    case PROC_STATE_ZOMBIE:  return "ZOMBIE";
    default:                 return "?";
    }
}

// prowl-1 (PROWL-DESIGN.md section 3.1): the per-Proc cumulative on-CPU time =
// sum of run_ns over the threads, walked under p->threads_lock (the list's
// mutation domain); the caller pins p. Each run_ns is a single-writer field read
// __atomic for a coherent cross-CPU snapshot (the page_count reader pattern).
u64 proc_cpu_ns(struct Proc *p) {
    if (!p) return 0;
    irq_state_t s = proc_threads_lock(p);
    u64 total = p->reaped_run_ns;
    for (const struct Thread *t = p->threads; t; t = t->next_in_proc)
        total += __atomic_load_n(&t->run_ns, __ATOMIC_RELAXED);
    proc_threads_unlock(p, s);
    return total;
}

// proc_kstack_peak -- the deepest kernel stack any of this Proc's threads has
// EVER reached, and the tid that reached it (ARCH 8.12). Mirrors proc_cpu_ns
// exactly, including its safety argument: the walk holds p->threads_lock, under
// which every unlink runs, so no peer can be freed out from under it.
//
// Scanning a thread that is RUNNING right now is deliberate and its answer is
// honest: a running thread only ever pushes the frontier LOWER, so a
// concurrent write makes the reported depth deeper, never shallower. The
// number is a floor, which is the direction a stack-headroom question wants.
u32 proc_kstack_peak(struct Proc *p, int *tid_out, u32 *budget_words) {
    if (tid_out) *tid_out = 0;
    if (!p) return 0;
    irq_state_t s = proc_threads_lock(p);
    u32 peak = p->reaped_kstack_peak;
    if (peak && tid_out) *tid_out = p->reaped_kstack_tid;
    for (const struct Thread *t = p->threads; t; t = t->next_in_proc) {
        // A spent budget ends the walk here: the caller drops this Proc's
        // number, and each thread left would cost a load for nothing.
        if (budget_words && *budget_words == 0u) break;
        u32 used = thread_kstack_used(t, budget_words);
        if (used > peak) {
            peak = used;
            if (tid_out) *tid_out = t->tid;
        }
    }
    proc_threads_unlock(p, s);
    return peak;
}

// The whole-system peak: the deepest kernel stack ANY live thread has ever
// reached, with the owning pid/tid. Walks the proc table under its lock, which
// is also the lifetime pin the per-thread scan needs.
//
// Unbudgeted, unlike the /ctl/kstack path: the ONE caller is the boot-complete
// report, which runs once, on a tree of a few dozen threads, before any
// untrusted program could have inflated the walk. A budget there would only be
// able to make the number a silent floor.
struct kstack_sys_peak { u32 peak; int pid; int tid; };

static int kstack_sys_peak_cb(struct Proc *p, void *arg) {
    struct kstack_sys_peak *a = (struct kstack_sys_peak *)arg;
    int tid = 0;
    u32 used = proc_kstack_peak(p, &tid, NULL);
    if (used > a->peak) { a->peak = used; a->pid = p->pid; a->tid = tid; }
    return 0;
}

u32 proc_kstack_peak_system(int *pid_out, int *tid_out) {
    struct kstack_sys_peak a = { 0, 0, 0 };
    proc_for_each(kstack_sys_peak_cb, &a);
    if (pid_out) *pid_out = a.pid;
    if (tid_out) *tid_out = a.tid;
    return a.peak;
}

// LINEAGE L-3c-2. Defined next to wait_pid_for, whose park loop it mirrors
// exactly; forward-declared here because rfork_internal's tail is its only
// caller and sits well above it.
static void vfork_await_release(struct Proc *p, int child_pid);

// Shared internal worker for rfork + rfork_with_caps. The only difference
// between them is `caps_mask`: the child's caps are set to
// `parent->caps & caps_mask` AFTER proc_alloc (which KP_ZEROs caps to
// CAP_NONE). This preserves specs/handles.tla::RforkWithCaps's invariant
// `granted \subseteq proc_caps[parent]` — bit-AND with parent's caps
// ceils the grant at the parent's current caps regardless of what mask
// the caller passes.
//
// P4-Ic3: the rfork_with_caps entry point exposes this kernel-internal
// capability grant path so kproc can spawn a driver Proc holding
// CAP_HW_CREATE (or any subset of kproc's caps). The plain rfork()
// surface delegates with mask=CAP_NONE so children inherit no caps —
// the v1.0 default for any rfork-from-non-kproc-context path that
// hasn't been explicitly designed to grant caps.
// IM-2: undo a fully-built but never-published child (the straggler close's
// failure path -- the parent turned out to be terminating at the link). The
// child Thread exists but was never ready()'d: on no run tree, on no CPU, so
// thread_free's not-RUNNING gate passes and its unlink brings thread_count to
// 0, which is what proc_free's drain precondition wants. Everything else the
// child acquired (the territory, the handle-table copy, the env, the exe Path,
// the allowance, its address-space reference) is released by proc_free exactly
// as on the pre-thread failure paths above; the ZOMBIE store is that function's
// lifecycle gate, not a death (nothing ever observed this Proc).
static void rfork_rollback_unpublished(struct Proc *child, struct Thread *ct) {
    thread_free(ct);
    child->state = PROC_STATE_ZOMBIE;
    proc_free(child);
}

// The fork's caps carve (I-2; IM-2, imperium.tla Fork / Flow): the child holds
// what the parent held both when its image was taken and now, under the
// spawn mask, with elevation-only caps stripped unless the parent's scope
// propagates them (rfork_internal says why each part).
VISIBLE_IF_KERNEL_TESTS
struct proc_fork_carve proc_fork_carve(const struct Proc *parent, caps_t caps_at_clone,
                                       caps_t caps_mask) {
    struct proc_fork_carve k;
    caps_t now = __atomic_load_n(&parent->caps, __ATOMIC_ACQUIRE);
    k.scope = __atomic_load_n(&parent->legate_scope_id, __ATOMIC_ACQUIRE);
    k.flow  = (k.scope != 0u && (parent->legate_flags & LEGATE_FLAG_PROPAGATING) != 0u)
            ? parent->legate_caps : (caps_t)0;
    k.caps  = ((now & caps_at_clone) & caps_mask) & ~(CAP_ELEVATION_ONLY & ~k.flow);
    return k;
}

// A test runs a function just before a child is linked, in the forks made by the thread
// that set it, so that something happens to the parent while the child is being made
// (NULL clears). Compiled out of production.
#ifdef KERNEL_TESTS
static void (*g_rfork_link_test_hook)(struct Proc *);
static struct Thread *g_rfork_link_test_owner;

void proc_rfork_test_set_link_hook(void (*fn)(struct Proc *)) {
    __atomic_store_n(&g_rfork_link_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_rfork_link_test_hook, fn, __ATOMIC_RELEASE);
}

static inline void rfork_link_test_hook(struct Proc *parent) {
    void (*fn)(struct Proc *) = __atomic_load_n(&g_rfork_link_test_hook, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_rfork_link_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn(parent);
}
#else
static inline void rfork_link_test_hook(struct Proc *parent) { (void)parent; }
#endif

// For a Proc nobody else can reach yet.
static void proc_mark_confined(struct Proc *p) {
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_CONFINED, __ATOMIC_RELEASE);
}

static int rfork_internal(unsigned flags, void (*entry)(void *), void *arg,
                          caps_t caps_mask, const struct fork_context *fc,
                          const struct proc_birth *birth, bool init) {
    static const struct proc_birth plain;
    if (!birth) birth = &plain;
    // RFPROC alone, or RFPROC|RFMEM (LINEAGE L-3). The remaining reserved flags
    // -- RFNAMEG, RFFDG, RFCRED, RFNOTEG, RFNOWAIT, RFREND, RFENVG -- still
    // extinct: each shares a different per-Proc structure and each arrives with
    // its own reasoning rather than inheriting approval from this one. RFPROC is
    // not optional (there is no rfork that creates nothing).
    // RFCENVG rides on either: it changes only what the child's environment
    // starts as.
    unsigned shape = flags & ~(unsigned)RFCENVG;
    if (shape != RFPROC && shape != (RFPROC | RFMEM)) {
        extinction("rfork: only RFPROC and RFPROC|RFMEM are supported");
    }
    // LINEAGE L-3b: exactly one of the two child shapes. `entry` runs the child
    // at a fresh kernel entry point; `fc` resumes it on the parent's saved EL0
    // frame. Both-or-neither is a programming error, not a reachable state --
    // and it is worth an extinction rather than a preference, because silently
    // preferring one would produce a child that runs something other than what
    // its caller asked for.
    if (!entry == !fc)
        extinction("rfork needs exactly one of entry / fork_context");
    // All who map an image are charged to one account, which the debug gate relies on
    // (DEBUG-FS-DESIGN 3.5): a child under another account starts with an empty space.
    if (birth->account && (fc || (flags & RFMEM)))
        extinction("rfork: a child under another account would have its parent's memory");

    struct Thread *t = current_thread();
    if (!t)                  extinction("rfork with no current thread");
    if (t->magic != THREAD_MAGIC)
                             extinction("rfork from corrupted current thread");
    struct Proc *parent = t->proc;
    if (!parent)             extinction("rfork from thread with no proc");
    if (parent->magic != PROC_MAGIC)
                             extinction("rfork from thread with corrupted proc");

    // L-3: RFMEM asks to share an address space the caller does not have. Only
    // kproc is in that position, so this is a programming error rather than a
    // reachable user path -- but refuse rather than quietly fall back to a
    // private space, because "the flag was ignored" and "the flag was honoured"
    // would then be indistinguishable from the outside, and the caller would
    // learn otherwise only when the child failed to see a write it expected.
    //
    // L-5 widens it to `fc` on the same reasoning. BOTH shapes that need the
    // parent's address space are here now: RFMEM shares it, a fork COPIES it, and
    // neither can be served from nothing. A fork whose parent has no space would
    // quietly hand the child an empty one, and "the fork copied nothing" and "the
    // fork copied an empty space" would be exactly as indistinguishable as the
    // ignored flag above. (The entry shape is the third case and wants precisely
    // that empty space -- see the alloc below.)
    if ((fc || (flags & RFMEM)) && !parent->as) return -1;

    // #65 (I-32): the per-Proc child cap. Reject a fork bomb EARLY -- before the
    // heavy proc_alloc / territory_clone / thread_create -- so it is cheap. The
    // TOCTOU vs proc_link_child's ++ (a later, separate lock hold) is a bounded
    // overshoot (<= ncpus-1 concurrent spawners) -- acceptable for a floor. kproc
    // + the SYSTEM boot/service chain are exempt (a bomb is untrusted post-login
    // code, not the TCB). The graceful-OOM backstop bounds the recursive case.
    if (!proc_child_cap_ok(parent)) return -1;

    // MENAGERIE section 13.2 (resolved fork) + section 5 / I-34: "bus drivers
    // are sources, not spawners -- one auditable chokepoint." A hardware-
    // allowance-NARROWED Proc (a sandboxed driver/source) may not create a child
    // Proc. The child would inherit a CLONE of the narrowed allowance
    // (allowance_clone_into below) -- or be conferred a subset -- as an
    // INDEPENDENT allowance (revoked == 0) that SURVIVES the parent's
    // DeviceRemoved: proc_revoke_allowance is per-Proc and proc_group_terminate
    // is thread-group-scoped, so a child Proc is reparented to init, not torn
    // down -- leaving a hw-capable grandchild holding live MMIO/IRQ/DMA the
    // warden never tracks, scattering the privilege decision off the warden's
    // sole chokepoint. The gate keys on the ALLOWANCE, not the identity: a
    // SYSTEM-identity driver is still a sandboxed leaf, so -- unlike the #65
    // resource caps -- there is NO SYSTEM exemption here. The broad warden/TCB
    // (allowance == NULL) is unaffected: it is the only spawner of hw-capable
    // children, via the deliberate confer path. Fail-closed -- drivers serve
    // files; they are leaves. (5e-4 audit F2.)
    if (allowance_is_narrowed(parent)) return -1;

    // A confined Proc is ended by ending it: its pid is all that whoever started it has,
    // and a child of its own would go on without it, with fresh limits.
    if (proc_confined(parent)) return -(int)T_E_ACCES;

    // L-3: RFMEM hands the child the parent's address space. Note what is NOT
    // conditional on it -- the Territory, the note queue, the environment and
    // the handle table are still the child's own, because they are governed by
    // their own flags (RFNAMEG, RFNOTEG, RFENVG, RFFDG), all still refused. That
    // separation is the whole reason Plan 9 uses a flag word: "shares memory" and
    // "shares file descriptors" are independent claims, and the Linux shape this
    // eventually serves relies on that -- posix_spawn passes CLONE_VM WITHOUT
    // CLONE_FILES precisely so the child's dup2/close cannot disturb the parent.
    //
    // LINEAGE L-5: the third case, and the one that makes fork() a fork. There are
    // exactly three answers to "what address space does the child get", and each
    // is what its shape MEANS:
    //
    //   entry, no RFMEM  -> a fresh EMPTY space. The child starts at a kernel entry
    //                       point and execs; copying the parent's would be pure
    //                       waste, thrown away at the exec.
    //   RFMEM            -> the parent's, shared. The vfork shape.
    //   fc, no RFMEM     -> a COW CLONE. Stock fork().
    //
    // The discriminator is `fc`, exactly as it is for the handle table two hundred
    // lines below, and for the same reason rather than a coincidence: `fc` means
    // the child IS the parent, continuing on its frame -- so it must see the
    // parent's memory AND the parent's descriptors, or its very next instruction
    // reads something that is not there. One fact, two consequences.
    //
    // The clone is born with one reference (ours); proc_alloc_in takes the child's;
    // we drop ours below, leaving exactly the child's. That is also why the failure
    // paths need nothing bespoke -- proc_alloc_in's own rollback drops the child's
    // reference, and our unref then takes the last one.
    // The caps the parent holds as its image is taken (audit round 37 P1-1),
    // read BEFORE the clone: the carve below bounds the child by these as well
    // as by the parent's caps then. A peer thread can unmap the parent's
    // shared anonymous memory and elevate between the clone and the carve --
    // vote 122 admits that elevation, the parent's image no longer reaching
    // the family -- but this child's image still maps the memory, debugged
    // by a member that never covered what the parent gained.
    const caps_t caps_at_clone = __atomic_load_n(&parent->caps, __ATOMIC_ACQUIRE);
    struct AddrSpace *cloned = NULL;
    if (fc && !(flags & RFMEM)) {
        // proc_resource_exempt(parent) is the CHILD's verdict: identity is
        // INHERITED across rfork (see below), so parent and child agree, and the
        // child does not exist yet to be asked.
        cloned = addrspace_clone(parent->as, proc_resource_exempt(parent));
        if (!cloned) return -1;         // OOM, or an unclonable VMA kind
    }

    // I-32 (A): hand the parent's authorization in, so a FRESH space (the
    // spawn shape: no clone, no RFMEM) is born with the inherited cap rather
    // than the default. A cloned space carries the source's cap already
    // (addrspace_clone) and a shared one keeps its own (the RFMEM argument),
    // so the parameter only governs the case that would otherwise be wrong.
    struct Proc *child =
        proc_alloc_id(cloned ? cloned : ((flags & RFMEM) ? parent->as : NULL),
                      parent->page_budget, init ? PROC_ID_INIT : 0,
                      proc_resource_exempt(parent));
    if (cloned) addrspace_unref(cloned);   // hand sole ownership to the child
    if (!child) return -1;

    // P4-Ic3: capture parent->caps once under acquire fence. R9 F146
    // applied the acquire-on-read discipline at the syscall layer; the
    // same applies here because the child's caps are bounded by what
    // the parent observably holds NOW. Without the fence the compiler
    // could hoist or split the read, admitting torn intermediate states
    // (mid-ReduceCaps update from another CPU). Maps to spec's
    // `granted \subseteq proc_caps[parent]`: the AND with caps_mask is
    // the impl-side "ceiling at parent's current caps" enforcement.
    //
    // A-4-pre / I-2: AND with ~CAP_ELEVATION_ONLY. An elevated parent (one
    // that legitimately gained CAP_HOSTOWNER via the console-gated `cap`
    // device) must not leak it across a fork -- elevation-only caps are the
    // sole sanctioned capability growth and flow ONLY through the cap device,
    // never by inheritance. caps_mask alone can't enforce this (a caller may
    // pass a mask that includes the bit); the strip is load-bearing.
    //
    // IM-2 (IMPERIUM-DESIGN.md 11.4; specs/imperium.tla Fork / Flow; I-25
    // STRENGTHENED): the strip is CARVED by the parent's scope. Under a
    // PROPAGATING legate scope exactly the parent's legate_caps -- the set the
    // root redeemed, never its further-redeemed extras -- survive the strip:
    //     child = (parent & mask) & ~(ELEVATION_ONLY & ~flow)
    // with flow = parent->legate_caps iff the scope propagates, else 0 (the
    // v1.0 strip, bit-identical). CAP_HOSTOWNER is never clearance-grantable,
    // so it never flows; the spawn mask still bounds everything (G9: a caller
    // whose mask omits the flowing bits gets an unelevated child). scope_id is
    // ACQUIRE-loaded FIRST: it is the RELEASE-published word of the legate
    // block, so legate_caps / legate_flags read after it are coherent once it
    // reads nonzero; a parent mid-redeem reads 0 and its child is born
    // unscoped -- the fork linearizes before the redeem, the only consistent
    // answer. The tag inherit below keys on the same load.
    struct proc_fork_carve carve = proc_fork_carve(parent, caps_at_clone, caps_mask);
    u32    pscope = carve.scope;
    caps_t flow   = carve.flow;
    child->caps = carve.caps;

    // A-1a: identity is INHERITED across rfork (the durable principal-id +
    // groups flow parent -> child unchanged). This is the opposite of caps
    // (which monotonically reduce) and stripes (fresh per Proc): identity is
    // the stable durable attribute. A plain read suffices — identity is
    // NEVER mutated on a running Proc (the spawn thunk's optional override
    // via proc_apply_identity runs in the CHILD before userland_enter, not
    // on the parent), so the parent's identity is immutable for its life
    // once set. The override (when the parent holds CAP_SET_IDENTITY) lands
    // in sys_spawn_full_argv_thunk, after this inherit and before exec.
    // Inheriting then optionally overriding keeps "set at creation" true:
    // the child never runs userspace under the wrong identity.
    // VIVARIUM (I-43): the ABI mode is INHERITED -- a Linux process that forks
    // must produce a Linux child, else the child mis-decodes its first syscall.
    // Inheriting cannot widen authority (a phenotype confers ABI shape only),
    // and it cannot widen SCOPE either: a native parent stays PHENO_NATIVE, so
    // no fork can walk a Proc INTO a non-default ABI -- only exec-under-a-
    // vivarium sets it in the first place.
    child->phenotype      = parent->phenotype;
    // #102 F7 / task #127: the phenotype crosses the fork and, since the
    // fork/exec signal-state rule (2026-08-17, ARCH 7.6), so do the SIGNAL
    // DISPOSITIONS and the caller's note_mask -- copied further down, once the
    // child's table and thread exist. The two behaviours the original comment
    // asked for are both specified now: fork copies everything (POSIX fork(2));
    // execve resets CAUGHT rows to SIG_DFL and PRESERVES ignored ones (POSIX
    // execve(2); proc_exec_drop_image_state). Before this a forked Linux child
    // read all-SIG_DFL with an empty mask (`trap '' PIPE; cmd | head` handed
    // cmd a SIG_DFL SIGPIPE), and the exec image lost SIG_IGN and the mask.
    //
    // THE SINGLE-THREADEDNESS THIS PARAGRAPH ONCE BOUGHT IS GONE. N-3 admitted
    // CLONE_THREAD (viv_clone_thread makes a peer Thread in THIS Proc), so a
    // PHENO_LINUX Proc CAN have peer threads, and every per-Proc table they
    // share needs its own discipline: the socktab took a lock at N-3 and its
    // fork copy rides the handle copy's lock hold (below); the sigtab's
    // lock-free entry read in notes.c is the OPEN item that paragraph names --
    // a peer's sigaction() racing a delivery can pair the old handler with the
    // new flags/mask (tracked: the sigtab tearing round). This comment said
    // the opposite for the first weeks after N-3; a reader of rfork_internal
    // was told no peer existed exactly where the fork copy's window was.
    // VIVARIUM V-4a-0: the executable name is INHERITED (a fork-without-exec
    // keeps running the parent's binary -- POSIX, and the honest answer for
    // /proc/<pid>/exe). Every v1.0 spawn execs immediately afterwards and
    // replaces it via proc_set_exe_path. Purely cosmetic (I-33): the Path is
    // an immutable string nothing resolves through, and sharing the parent's
    // is exactly right -- both Procs really are running that binary.
    proc_set_exe_path(child, parent->exe_path);
    // CL-5: the anon budget is INHERITED (Linux rlimit semantics). Load-bearing:
    // the pouch programs in the middle of a build chain (make, clang) call
    // posix_spawn and know nothing about budgets, so only inheritance can carry
    // a raise from the build root down to cc1. A raise is a spawn-time decision
    // (sys_spawn_args.page_budget, authority-gated); rfork alone never widens it.
    child->page_budget    = parent->page_budget;
    // The same aggregate account, so a fork resets nothing (section 4), or the descendant
    // a spawn named. This is the only writer, before the Proc is published, so no reader of
    // child->account can meet a change: a Proc's account is set at birth and never again.
    account_unref(child->account);
    child->account = birth->account ? birth->account : parent->account;
    account_ref(child->account);
    // The thread budget likewise (ARCH 7.3.5): a Go program a build driver
    // spawned keeps the budget the driver was given.
    child->thread_budget  = __atomic_load_n(&parent->thread_budget, __ATOMIC_RELAXED);
    child->principal_id   = parent->principal_id;
    child->primary_gid    = parent->primary_gid;
    // M8: POSIX fork semantics. Another thread of the parent may be exchanging
    // the mask; the child gets one value the parent held.
    child->umask          = proc_umask(parent);
    // A-1a R1 F2: clamp the inherited count symmetrically with the copy loop
    // below. The loop is already bounded by PROC_SUPP_GIDS_MAX; clamping the
    // stored count too means a (corruption-induced) parent count > 15 can
    // never leave the child with an out-of-bounds count that a downstream
    // consumer (A-2d permission walk) would trust.
    child->supp_gid_count = parent->supp_gid_count > PROC_SUPP_GIDS_MAX
                          ? PROC_SUPP_GIDS_MAX : parent->supp_gid_count;
    for (u8 i = 0; i < child->supp_gid_count; i++)
        child->supp_gids[i] = parent->supp_gids[i];

    // A-4a: inherit the legate scope tag across rfork (IDENTITY-DESIGN
    // §9.8, I-25). A child of a legate-scoped Proc JOINS the scope: it
    // carries scope_id + session_id + valid_until so the teardown walk
    // (A-4a-2b) finds it and it can detect valid_until expiry at its own
    // EL0-return tail. PROC_FLAG_LEGATE_ROOT is NOT inherited (proc_flags
    // never are; see below), so the child is a scope MEMBER, never a second
    // root. For a non-legate parent these are all 0 -> child not-a-legate.
    //
    // IM-2: the membership tag now governs AUTHORITY too, under propagation.
    // legate_caps = what flowed (the carve above; 0 for a plain scope) and the
    // PROPAGATING property inherits as a MEMBER property -- a scope-wide fact
    // every member carries (imperium.tla PropagatingIsScopeWide), so this
    // child's own rfork reads its own copy. Keyed on `pscope` (the ACQUIRE
    // load above) so a parent mid-redeem yields a fully-unscoped child rather
    // than a half-copied block. valid_until is loaded atomically: a peer
    // thread's FURTHER redeem may be shortening it right now.
    child->legate_scope_id    = pscope;
    child->legate_session_id  = pscope ? parent->legate_session_id : 0u;
    child->legate_valid_until = pscope
        ? __atomic_load_n(&parent->legate_valid_until, __ATOMIC_RELAXED) : 0u;
    // What the child's OWN children may receive is what it actually holds of
    // the flow -- a spawn mask that omitted a flowing bit (G9) narrows the
    // flowing set for the whole subtree below, never widens it (imperium.tla
    // FlowNeverWidens); /proc/<pid>/imperium's `rods` then counts caps the
    // Proc really carries.
    child->legate_caps        = flow & child->caps;
    child->legate_flags       = pscope
        ? (parent->legate_flags & LEGATE_FLAG_PROPAGATING) : 0u;

    // I-34 (specs/allowance.tla): inherit the hardware allowance. A NARROWED
    // parent's child is equally narrowed -- the hardware-axis analog of caps'
    // monotonic reduction (a child can never reach a BROADER hardware
    // authority than its parent; the same I-2 spirit the `& ~CAP_ELEVATION_-
    // ONLY` strip enforces for caps). A BROAD parent (allowance == NULL) ->
    // child stays NULL (broad), but a plain-rfork child holds CAP_NONE so the
    // broad path is unreachable for it -- only the warden/TCB (broad +
    // CAP_HW_CREATE) spawns broad hw-capable children, and it does so via the
    // confer path, not inheritance. allowance_clone_into leaves child->-
    // allowance NULL on its own failure, so the proc_free rollback's
    // allowance_free is a clean no-op there; a LATER failure (territory_clone
    // / thread_create) frees the just-cloned allowance via the same path.
    if (allowance_clone_into(child, parent) != 0) {
        child->state = PROC_STATE_ZOMBIE;
        proc_free(child);
        return -1;
    }

    // G15 (ARCH section 9.7): deep-copy the parent's environment group into the
    // child -- the Plan 9 default-copy-on-rfork (RFENVG sharing deferred), so a
    // spawned child inherits $GOROOT etc. exactly as it inherits the namespace.
    // A NULL parent->env leaves child->env NULL. On OOM, child->env stays NULL,
    // so the proc_free rollback's env_free is a clean no-op (mirrors the
    // allowance_clone_into discipline above). RFCENVG copies nothing: the
    // spawn that set it installs the child's whole environment in its thunk.
    if (!(flags & RFCENVG) && env_clone_into(child, parent) != 0) {
        child->state = PROC_STATE_ZOMBIE;
        proc_free(child);
        return -1;
    }

    // POSIX fork(2) for the PHENOTYPE (task #127; the fork/exec signal-state
    // rule, ARCH 7.6): the child inherits every signal disposition -- caught
    // and ignored -- in a table of its OWN, so the immortal-per-Proc lifetime
    // that keeps the lock-free cross-Proc readers safe (#254) is unchanged. A
    // NULL parent table is all-SIG_DFL and leaves the child's NULL. On OOM
    // child->sigtab stays NULL and proc_free's kfree is a clean no-op (the
    // allowance/env discipline above); the fork fails rather than producing a
    // child with the wrong dispositions. The mask half is copied onto the child
    // thread below, once it exists.
    //
    // A native fork too (ARCH 8.8.3): the child runs the parent's image, so its
    // handler and table are the parent's, as Plan 9's sysrfork copies p->notify.
    // Only `fc`: a native spawn has no fork context and is on its way to an image
    // these addresses mean nothing in. The table's flag crosses at the publication.
    //
    // A peer may be in its first sigaction now: NOTIFY, then the row, then the flag.
    // One read of the flag decides the clone and the publication, and the handler is
    // read after it, so a child that takes a row also takes what the row was written
    // against. A peer's SYS_NOTIFY(0) can still cross this, and then the child's row
    // has no taker and reads as the default (notes_row_has_taker).
    bool native_fork_notes = parent->phenotype != PHENO_LINUX && fc != NULL;
    bool note_table_crosses =
        native_fork_notes && (__atomic_load_n(&parent->proc_flags, __ATOMIC_ACQUIRE) &
                              PROC_FLAG_NOTE_TABLE);
    if ((parent->phenotype == PHENO_LINUX || note_table_crosses) &&
        viv_sigtab_clone_into(child, parent) != 0) {
        child->state = PROC_STATE_ZOMBIE;
        proc_free(child);
        return -1;
    }
    if (native_fork_notes)
        __atomic_store_n(&child->handler_va,
                         __atomic_load_n(&parent->handler_va, __ATOMIC_ACQUIRE),
                         __ATOMIC_RELAXED);

    // P5-hostowner-a: child->proc_flags starts 0 (KP_ZERO from proc_alloc).
    // TWO bits are copied from the parent, at the publication below and nowhere
    // else. PROC_FLAG_DEBUG_TAINTED is a RESTRICTION and must cross because the
    // child's memory is the parent's debugged memory. PROC_FLAG_NOTE_TABLE says
    // the table just copied governs, and confers nothing. Every other
    // bit -- every one that CONFERS anything -- is deliberately not copied. In
    // particular PROC_FLAG_CONSOLE_ATTACHED is never conferred by
    // rfork: console-attachment grows ONLY via an explicit
    // proc_mark_console_attached (specs/corvus.tla — console_attached
    // grows solely via the MarkConsoleAttached action). A child of a
    // console-attached Proc is therefore NOT console-attached unless
    // something marks it explicitly; this is what stops a future
    // remote-login (sshd) chain from inheriting the local-console
    // trust anchor that gates hostowner elevation.

    // P2-Eb + P5-attach-mount: clone parent's territory into the child.
    // Maps to the spec's ForkClone action — child gets a deep copy of
    // parent's bindings AND mounts; each cloned mount entry takes a
    // fresh spoor_ref(source). Subsequent bind/unbind/mount/unmount on
    // either is independent. RFNAMEG (shared territory) is unsupported
    // at v1.0; the parent ALWAYS gets a clone.
    struct Territory *child_pgrp = territory_clone(parent->territory);
    if (!child_pgrp) {
        child->state = PROC_STATE_ZOMBIE;
        // child->territory is still NULL; proc_free's territory_unref(NULL) is a no-op.
        proc_free(child);
        return -1;
    }
    child->territory = child_pgrp;
    if (birth->root_set && birth->root) {
        (void)territory_chroot(child_pgrp, birth->root);    // refuses only NULL
        // The inherited cwd is a name in the parent's tree and means nothing in another.
        (void)territory_setdot(child_pgrp, "/");
        // The mark alone. proc_confine takes the mounts away, and a root that is a union is
        // found through them.
        if (birth->confined) proc_mark_confined(child);
    } else if (birth->root_set) {
        proc_confine(child);
    }

    // LINEAGE L-3c: fd inheritance -- the SECOND step that differs between the
    // two child shapes, and it keys off the same `fc` for a reason that is
    // about CONTRACTS, not convenience.
    //
    // The two primitives that reach this function make opposite promises about
    // descriptors. SYS_SPAWN_* takes a program plus an explicit `fd_list` and
    // endows exactly that -- a capability-style hand-over where the parent
    // states what it means to give. SYS_RFORK takes no such list because there
    // is nothing to state: the child IS the parent, continuing on the same
    // frame, so it must see what the parent sees or its very next instruction
    // writes to a descriptor that is not there.
    //
    // So "fresh + endowed" and "inherit" are not two settings of one knob; they
    // are what the two calls MEAN. Deriving from `fc` -- the fork shape -- says
    // that directly, and leaves every spawn path byte-unchanged by construction
    // rather than by a flag a future caller could set wrong. (The both-or-
    // neither check above already pins `fc` to exactly the fork shape.)
    //
    // RFFDG stays unsupported: under this tree's polarity it would mean SHARE
    // one table between two Procs, which needs a refcounted HandleTable object
    // -- an L-3a-style extraction, not this.
    if (fc) {
        // The socktab half of the same POSIX fork (the socktab-across-images
        // design, operator-voted A 2026-08-18; VIVARIUM 5.5.2): a forked Linux
        // child keeps every inherited socket's (proto, n, state) in a table
        // of its OWN -- the Plan 9 APE per-process copy -- so an inherited
        // socket fd is a SOCKET to the child (the accept-then-fork server,
        // prefork workers), not a plain Spoor that answers ENOTSOCK to every
        // socket arm. The rows are snapshotted INSIDE the handle copy's
        // source-lock hold (the hook), because a peer thread of this parent
        // (N-3) may be closing and reopening socket fds while we copy, and two
        // separate snapshots let it hand the child a handle and a row for one
        // fd that name different sockets (the socktab holotype F1). finish
        // then keeps only rows whose fd the child holds -- only the copied
        // table can say which those are. Fork-shape only (fc): a spawned child
        // gets an explicit fd list at renumbered slots, which a number-keyed
        // table cannot follow, so a native SYS_SPAWN endowing a socket fd to a
        // Linux child stays the pre-existing omit posture (the fd reads and
        // writes; the socket arms say ENOTSOCK) -- documented, not hidden. OOM
        // fails the fork before any copy, the sigtab rule above.
        struct viv_socktab_fork sf = { .parent = parent, .dst = NULL };
        if (parent->phenotype == PHENO_LINUX &&
            viv_socktab_fork_prepare(&sf, parent) != 0) {
            child->state = PROC_STATE_ZOMBIE;
            proc_free(child);
            return -1;
        }
        int copied = handle_table_copy_into_hooked(child, parent,
                                                   sf.dst ? viv_socktab_fork_snapshot : NULL,
                                                   &sf);
        viv_socktab_fork_finish(child, &sf);   // frees an empty carrier, so also after a refusal
        if (copied < 0) {
            child->state = PROC_STATE_ZOMBIE;
            proc_free(child);
            return -1;
        }
    } else if (birth->files) {
        int rc = handle_table_endow(child, birth->files);
        if (rc < 0) {
            child->state = PROC_STATE_ZOMBIE;
            proc_free(child);
            return rc;
        }
    }

    // LINEAGE L-3b: the other step that differs between the two child shapes.
    // Everything above -- caps, identity, phenotype, allowance, env, territory,
    // session/pgroup, the legate tag -- is shared deliberately: a forked child
    // and a kernel-entry child inherit identically, and keeping one body is
    // what guarantees that rather than two lists that drift.
    struct Thread *ct = fc
        ? thread_create_forked(child, fc->frame, fc->child_sp, fc->child_tls)
        : thread_create_with_arg(child, entry, arg);
    if (!ct) {
        // Roll back proc_alloc + territory_clone. Transition to ZOMBIE so
        // proc_free's lifecycle gate passes; proc_free will territory_unref
        // the just-allocated territory.
        child->state = PROC_STATE_ZOMBIE;
        proc_free(child);
        return -1;
    }
    // POSIX fork(2), the mask half: the child's thread starts with the CALLING
    // thread's note_mask. Written before ready() -- the child has not run, so no
    // reader can race the plain store; the mask is owner-written thereafter
    // (rt_sigprocmask, SYS_NOTE_MASK). A native fork's handler crossed above, so its
    // mask crosses too: a caller that blocked its notes around the fork, to fix up the
    // child first, would otherwise have a handler run in a child born unmasked. A
    // native spawn keeps a zero mask (ARCH 7.6).
    if (parent->phenotype == PHENO_LINUX || fc != NULL) {
        ct->note_mask = t->note_mask;
        // And the HANDLER-EXECUTION SNAPSHOT (the d3a11c8e round's F1): this
        // design keeps the interrupted user context KERNEL-side -- the sigframe
        // the guest sees is written for reading, and rt_sigreturn restores from
        // the per-Thread save block (notes_noted_restore) -- so a fork() issued
        // from INSIDE a signal handler (async-signal-safe, POSIX-permitted)
        // produces a child whose user stack says "in a handler" while a
        // KP_ZERO child thread says "not". Its handler return would then be
        // refused (-1 from rt_sigreturn) and the child would run on past the
        // svc into whatever follows the restorer -- silent UB under musl's
        // __restore_rt. On Linux the frame lives on the (copied) user stack and
        // the child simply returns to the interruption point; here the block IS
        // that frame's other half, so it crosses the fork with the mask. The
        // child's own trap frame (x0 = 0, the fork return) is untouched -- this
        // is the PRE-handler context it resumes at after its sigreturn. The
        // fork+exec / fork+_exit shapes were already fine (exec clears the
        // block, #247; _exit never returns); the flag is written last, once the
        // block is whole. A native fork the same, since its handler crosses: a
        // Pouch child returning from the handler it forked in reaches SYS_NOTED,
        // which refuses a thread not in a handler. Plan 9's child is not notified
        // (sysrfork), but its noted is not called from a libc dispatcher either.
        //
        // The list below is EVERYTHING notes_noted_restore reads -- the round's
        // lesson was that a copy rule written from the standard's field list
        // misses the fields the implementation added; a field added to the
        // restore is added here in the same commit (note_saved_mask, the
        // pre-handler mask the child's own sigreturn puts back).
        if (t->in_handler) {
            for (u32 i = 0; i < 31u; i++) ct->note_saved_regs[i] = t->note_saved_regs[i];
            ct->note_saved_sp_el0 = t->note_saved_sp_el0;
            ct->note_saved_elr    = t->note_saved_elr;
            ct->note_saved_spsr   = t->note_saved_spsr;
            ct->note_saved_mask   = t->note_saved_mask;
            ct->note_break        = t->note_break & NOTE_BREAK_SAVED;
            for (u32 i = 0; i < sizeof(ct->note_saved_fp); i++)
                ct->note_saved_fp[i] = t->note_saved_fp[i];
            for (u32 i = 0; i < sizeof(ct->note_handling_name); i++)
                ct->note_handling_name[i] = t->note_handling_name[i];
            ct->in_handler = true;
        }
    }

    // P3-A: link child into parent's children list under the proc-table
    // lock. This is the publication point — after release, the child is
    // visible to any concurrent exits()/wait_pid() on the parent.
    //
    // IM-2 (imperium.tla Fork vs BUGGY_STRAGGLER; IMPERIUM-DESIGN.md 11.4 G5;
    // I-25 STRENGTHENED): re-check the parent's group_exit_msg in the SAME lock
    // hold. The legate teardown sweep (proc_legate_teardown_if_root, run under
    // this lock at the root's ZOMBIE transition) walks the table BY TAG and
    // marks every member it finds; the child's tag + caps were copied above,
    // OUTSIDE the lock, so a sweep that runs between that copy and this link
    // walked past a child it could not see -- and that child would land here
    // ALIVE and, under propagation, ELEVATED, with its root already dead. The
    // sweep DID mark the parent (which is in the table), so the parent's flag
    // is the witness: read it under the lock the sweep held, and a set flag
    // means the sweep ran -- fail the rfork, unpublished. Uniform for every
    // terminating parent (a kill, an exit_group, an expiry): a dying Proc
    // cannot mint a child, and the -1 never even reaches its userspace, which
    // dies at this syscall's own return tail. Without the re-check the
    // v1.0 straggler was merely an unelevated Proc with a stale tag; with
    // caps propagating it is the escape TLC finds in four steps.
    rfork_link_test_hook(parent);
    irq_state_t s = proc_table_lock_acquire();
    // A committed death refuses too (ARCH 8.8.2). It is set by a lock-free swap,
    // so one landing just after this read leaves a child, as a fork just before a
    // kill does.
    if (__atomic_load_n(&parent->group_exit_msg, __ATOMIC_ACQUIRE) != NULL ||
        notes_death_committed(parent)) {
        proc_table_lock_release(s);
        rfork_rollback_unpublished(child, ct);
        return -1;
    }
    // PTY-1a (PTY-DESIGN.md section 4): a child JOINS its parent's session + process
    // group -- POSIX fork semantics -- or is born in the group its spawner named. In this
    // hold, because setsid writes both words under this lock: a copy taken outside it could
    // pair the old session with the new group. And the group named is judged in the hold
    // that links the child, so it cannot lose its last member in between.
    u32 pgid = parent->pgid;
    if (birth->job) {
        pgid = birth->job->pgid;
        struct pgrp_scan_ctx ctx = { .pgid = pgid, .sid = parent->sid };
        if (pgid != 0 && !proc_for_each_walk(kproc(), pgrp_exists_cb, &ctx)) {
            if (!birth->job->mint_if_gone) {
                proc_table_lock_release(s);
                rfork_rollback_unpublished(child, ct);
                return -(int)T_E_ACCES;     // proc_setpgid's answer
            }
            pgid = 0;
        }
        if (pgid == 0) pgid = (u32)child->pid;
    }
    child->sid  = parent->sid;
    child->pgid = pgid;
    child->login_sid = parent->login_sid;

    // The carve reads the parent's caps and its scope one after the other, and a peer
    // thread's redeem writes them in that order too: a right it gave can have been seen
    // and the scope not. An elevation-only one is stripped from such a child; CAP_POWER,
    // which a fork carries, would stay with a child that no teardown looks for. A redeem
    // holds this lock from its first store to its last, so here it is whole.
    if (carve.scope == 0u && __atomic_load_n(&parent->legate_scope_id, __ATOMIC_ACQUIRE) != 0u)
        child->caps &= ~parent->legate_caps;

    // The debug taint reaches the child, in the SAME lock hold as the
    // publication, so no gate or sweep can see a child that is linked but not
    // yet restricted.
    //
    // WHY THE TAINT MUST CROSS: the child's memory IS the parent's debugged
    // memory -- a copy of it under a COW fork, the very same bytes under RFMEM.
    // A child that could still elevate would be a clean elevator minted out of a
    // dirty image, and the refusal at the redeem would mean nothing. This is NOT
    // redundant with the image join, and that is exactly why it is here: the
    // join only sees Procs sharing an address space RIGHT NOW, so once the child
    // execs -- fresh space, no sharing -- the join has nothing left to say, and
    // only an inherited bit still carries the history.
    //
    // WHY THE SEALS DELIBERATELY DO NOT CROSS, in either fork shape. Under RFMEM
    // the child maps the sealed bytes, so it looks like it should inherit -- but
    // the join ALREADY refuses every attach to it and every mem/maps read of it,
    // by reading the parent's bit at the moment of the access, including for a
    // child that was still mid-rfork when the parent sealed. Inheriting as well
    // would buy nothing and cost something real: the bit is one-way, so it would
    // outlive the sharing and leave the child permanently undebuggable and
    // unreadable after it execs onto an image the seal was never about. And a
    // COW child gets a private COPY, where whether a copy of a secret is itself
    // secret is decision A -- still the operator's open question, which
    // inheriting here would settle by accident.
    // The parent's IMAGE taint, not only its word (vote 120): memory it shares
    // with another space may have been under a debugger there, and the parent
    // was never stamped for it (proc_image_tainted_locked).
    if (proc_image_tainted_locked(parent))
        __atomic_fetch_or(&child->proc_flags, PROC_FLAG_DEBUG_TAINTED,
                          __ATOMIC_RELAXED);
    if (note_table_crosses)
        __atomic_fetch_or(&child->proc_flags, PROC_FLAG_NOTE_TABLE, __ATOMIC_RELAXED);

    // Shared anonymous memory the clone mapped into the child's new space
    // (votes 120 + 122; DEBUG-FS-DESIGN 3.4): the share family links both
    // spaces and takes the parent's whole join and both words in this hold,
    // before any gate can see the child, so from here every guard on either
    // image weighs the other side too. A spare record is put after the hold.
    struct ShareFamily *spare_family = proc_image_share_fork_locked(parent, child);

    // The birth hold (DEBUG-FS-DESIGN 5f), in the same hold as the publication
    // and for the taint's reason: the orphan rule runs under this lock at the
    // parent's ZOMBIE transition, so a mark written after the unlock could
    // miss a parent that died in between and strand the child held with no
    // one left to release it. The child thread is not yet runnable (ready()
    // is below), so the mark also precedes anything the child can do.
    if (birth->held)
        __atomic_store_n(&child->debug_birth_hold, BIRTH_HOLD_UNBORN,
                         __ATOMIC_RELEASE);

    proc_link_child(parent, child);
    // The terminal last: its foreground group has a member now, and the child has not run.
    struct pts_wakes wakes = { .n = 0 };
    if (birth->job && birth->job->tty)
        pts_tty_seat_fg_locked(birth->job->tty, birth->job->tty_qid, child->sid, pgid, &wakes);
    proc_table_lock_release(s);
    pts_interaction_wake(&wakes);
    share_family_put(spare_family);

    // Capture the pid BEFORE the child can run, and do not dereference `child`
    // past this point. Once ready() has published the thread, a PEER THREAD of
    // a multi-threaded parent sitting in wait_pid_for(-1) may reap this child --
    // wait_pid_for unlinks under g_proc_table_lock, DROPS it, then proc_frees --
    // so the pointer can be dangling by the time this function returns.
    //
    // The window predates L-3c-2 (it was ready() -> return, a handful of
    // instructions), but the vfork park below does two things to it: widens it
    // from instructions to the child's whole lifetime, and ALIGNS it, because
    // the park's release edge is the child's death, which is the very edge that
    // makes the child reapable -- the peer's wake and ours are the same wake.
    //
    // The park loop itself is safe and stays as it is: it only dereferences the
    // child under g_proc_table_lock, where being in the list implies not yet
    // freed, and not-found already counts as released.
    int child_pid = child->pid;

    // Insert into the local CPU's run tree. ready() handles the state
    // transition (RUNNABLE → in-runtree). thread_create already set
    // state = THREAD_RUNNABLE. ready() takes its own per-CPU lock; lock
    // ordering is irrelevant here because we've already released
    // g_proc_table_lock.
    ready(ct);

    // LINEAGE L-3c-2: the VFORK suspend. A child that shares its parent's
    // address space is, in the shape that matters, running on the parent's own
    // live stack frame -- musl's posix_spawn hands the child
    // `char stack[1024+PATH_MAX]`, a local in the frame it is about to return
    // from. If the parent resumed now, the child would be executing on dead
    // stack. So the parent does not resume: it parks here until the child has
    // left this address space, by exec or by death.
    //
    // Why this is not a flag. Every RF* bit answers "what does the CHILD get?"
    // and the word's polarity says set == share (RFCENVG: set == empty); suspending the PARENT answers
    // a different question entirely, so a bit there would be a category error
    // and would cost the word the one property that makes it readable. Keying
    // on RFMEM instead is not an arbitrary coupling: RFMEM is EXACTLY the
    // condition under which the hazard exists, because it is the only way the
    // child can reach the parent's frame at all. Linux says the same thing with
    // two flags because its clone word has no polarity to protect.
    //
    // The fail-safe direction settles the default. A caller who wanted
    // concurrency and got a suspend sees its parent block until the child
    // finishes -- visible, terminating, and diagnosable. A caller who wanted a
    // suspend and got concurrency sees memory corruption whose cause is three
    // layers away. Concurrent RFMEM is anyway already served, and better, by
    // SYS_THREAD_SPAWN; when someone genuinely wants two Procs in one space
    // running at once they can ask for it explicitly, with their own reasoning,
    // exactly as every reserved RF* bit will.
    //
    // `flags & RFMEM` rather than plain `fc` is what keeps L-5 correct without
    // a future edit: stock fork() is RFPROC alone, both Procs run, and it must
    // not park here.
    if (fc && (flags & RFMEM))
        vfork_await_release(parent, child_pid);

    return child_pid;
}

int rfork(unsigned flags, void (*entry)(void *), void *arg) {
    return rfork_internal(flags, entry, arg, CAP_NONE, NULL, NULL, false);
}

int rfork_forked(unsigned flags, const struct fork_context *fc) {
    if (!fc) extinction("rfork_forked with NULL fork_context");
    return rfork_internal(flags, NULL, NULL, CAP_NONE, fc, NULL, false);
}

// The caps-bearing fork: identical to rfork_forked but with an explicit
// caps_mask instead of the CAP_NONE default. The ONLY caller is the phenotype
// clone path (sys_rfork_core, PHENO_LINUX), which passes the full inheritable
// mask so a Linux fork INHERITS the parent's capabilities -- Linux's own
// semantics (I-43 shape fidelity). rfork_internal still intersects with the
// parent's actual caps and strips the elevation-only bits carved by the
// parent's legate scope (IM-2), so the child never exceeds the parent (I-2:
// child_caps <= parent_caps) and elevation-only caps propagate ONLY through a
// PROPAGATING scope's flowing set. Native fork keeps CAP_NONE (Thylacine's
// stronger fork-zeros-caps default) via rfork_forked.
int rfork_forked_with_caps(unsigned flags, const struct fork_context *fc,
                           caps_t caps_mask) {
    if (!fc) extinction("rfork_forked_with_caps with NULL fork_context");
    return rfork_internal(flags, NULL, NULL, caps_mask, fc, NULL, false);
}

int rfork_with_caps(unsigned flags, void (*entry)(void *), void *arg,
                    caps_t caps_mask) {
    return rfork_internal(flags, entry, arg, caps_mask, NULL, NULL, false);
}

int rfork_spawn_under(unsigned flags, void (*entry)(void *), void *arg,
                      caps_t caps_mask, const struct proc_birth *birth) {
    return rfork_internal(flags, entry, arg, caps_mask, NULL, birth, false);
}

void proc_confine(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) extinction("proc_confine: not a Proc");
    proc_mark_confined(p);
    territory_drop_root(p->territory);
}

bool proc_confined(const struct Proc *p) {
    return p && (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_CONFINED) != 0;
}

#ifdef KERNEL_TESTS
int rfork_spawn_held(unsigned flags, void (*entry)(void *), void *arg,
                     caps_t caps_mask) {
    const struct proc_birth birth = { .held = true };
    return rfork_internal(flags, entry, arg, caps_mask, NULL, &birth, false);
}
#endif

int rfork_init(void (*entry)(void *), void *arg, caps_t caps_mask) {
    if (__atomic_exchange_n(&g_init_id_taken, true, __ATOMIC_RELAXED))
        extinction("rfork_init: init's pid is already taken");
    return rfork_internal(RFPROC, entry, arg, caps_mask, NULL, NULL, true);
}

// =============================================================================
// P5-hostowner-a: console attachment.
// =============================================================================

void proc_mark_console_attached(struct Proc *p) {
    if (!p)                    extinction("proc_mark_console_attached(NULL)");
    if (p->magic != PROC_MAGIC)
        extinction("proc_mark_console_attached on corrupted Proc");
    // Console-attachment is trust-conferring — it is the gate a future
    // CAP_HOSTOWNER grant checks. Refuse to stamp a Proc that is not
    // ALIVE so a caller bug (marking a dying/zombie descriptor) surfaces
    // loudly rather than silently stamping trust on it.
    if (p->state != PROC_STATE_ALIVE)
        extinction("proc_mark_console_attached on non-ALIVE Proc");
    // Idempotent set. The OR is ATOMIC: A-4c-2 makes PROC_FLAG_CONSOLE_-
    // ATTACHED multi-writer -- the SAK re-grant marks corvus from the
    // console_mgr kthread (a DIFFERENT thread than the marked Proc), and
    // proc_revoke_console_attached clears the same bit from that kthread.
    // So this one bit no longer obeys the v1.0 single-writer proc_flags
    // convention. The OTHER proc_flags bits (MAY_POST_SERVICE / DUMPABLE /
    // TRACEABLE / MLOCKALL) remain set-once before EL0 by the Proc's own
    // thread -- temporally disjoint from any SAK on an already-running
    // owner -- so they do not concurrently RMW this word with the console
    // transitions. RELAXED: the bit carries no ordering dependency (the
    // redeem gate and the SAK both read it as a standalone predicate).
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_CONSOLE_ATTACHED, __ATOMIC_RELAXED);
}

// Clear PROC_FLAG_CONSOLE_ATTACHED (the unset side proc_console_sak needs).
// Atomic AND -- the bit is multi-writer (see proc_mark_console_attached). A
// no-op on a NULL/corrupt Proc (fail-closed). The caller pins owner lifetime
// (proc_console_sak holds g_proc_table_lock with the owner ALIVE-checked).
VISIBLE_IF_KERNEL_TESTS
void proc_revoke_console_attached(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    __atomic_and_fetch(&p->proc_flags, ~PROC_FLAG_CONSOLE_ATTACHED, __ATOMIC_RELAXED);
}

bool proc_is_console_attached(const struct Proc *p) {
    // Fail-closed: a NULL or corrupted Proc reads as NOT console-
    // attached — this query gates hostowner elevation, so the safe
    // default on a bad pointer is "no console, no elevation." The load is
    // ATOMIC: the bit is multi-writer post-A-4c-2 (the SAK kthread mutates
    // it), so a plain read would be a C11 data race.
    if (!p || p->magic != PROC_MAGIC) return false;
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED)
            & PROC_FLAG_CONSOLE_ATTACHED) != 0;
}

// =============================================================================
// A-4c-1: the kernel console owner (the trusted-path anchor for /dev/cons).
// =============================================================================
//
// g_console_owner is the single Proc currently holding the console for the
// kernel UART console Dev. Protected by g_proc_table_lock (the proc-lifecycle
// lock) so a reader can deref it without racing the owner's exit/reap. Init
// NULL; joey sets itself the owner at boot (joey_thunk, right after
// proc_mark_console_attached); proc_become_zombie_locked clears it on
// owner-death (every death path -- clean exit / kill / group-terminate). A-4c-2
// adds the SAK revoke/re-grant transitions.
static struct Proc *g_console_owner;   // BSS NULL

// g_console_trusted_proc is the trusted login authority (corvus) -- the target
// the A-4c-2 SAK re-grants the console to. Set when joey establishes corvus
// (SPAWN_PERM_CONSOLE_TRUSTED, applied in the spawn thunk). Same lifetime
// discipline as g_console_owner: protected by g_proc_table_lock, cleared by
// proc_become_zombie_locked on the trusted Proc's death so it never dangles (a
// then-fired SAK falls back to revoke-only -- the security-correct default).
static struct Proc *g_console_trusted_proc;   // BSS NULL
// Protected by g_proc_table_lock. The role dies at the zombie chokepoint;
// generation never wraps, even when a service is restarted.
static struct {
    struct Proc *service;
    struct Proc *client;
    u64 generation, frame_sequence, visible_sequence, deadline, quiesce_limit;
    u64 grant_stripes;
    u32 grant_session;
    u32 phase, frame_len, masked_len;
    u8 frame[SEAT_FRAME_MAX];
    u8 keys[256];
    u32 key_head, key_len;
    u8 held[256];
    struct seat_view {
        u64 generation, sequence, client;
        u32 phase, masked;
    } told;   // what the service was last told (proc_seat_op's status, SEAT_CLIENT)
} g_seat;

// The polls of /dev/seat. Beside g_seat, which a new service zeroes.
static struct poll_waiter_list g_seat_watchers = POLL_WAITER_LIST_INIT;
static struct poll_owed        g_seat_news = { .list = &g_seat_watchers };

static void proc_seat_fail_locked(void);

// The phase, the generation, the frame, the mask or the compositor has changed, or
// the deadline is earlier. The walk begins when the table lock is released.
static void seat_moved_locked(void) {
    proc_wake_or_owe(&g_seat_news);
}

void proc_set_console_owner(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    g_console_owner = p;
    proc_table_lock_release(s);
}

// proc_is_console_owner -- true iff `p` is the current g_console_owner (the
// Ctrl-C target = the session shell, via SPAWN_PERM_CONSOLE_OWNER). Reads the
// owner pointer under g_proc_table_lock (the sanctioned discipline -- the
// pointer is written under that lock and cleared on owner-death) and compares it
// to `p`; it NEVER dereferences the owner, so there is no UAF even against a
// concurrent owner exit. RW-11 SA-1b uses this to gate the devcons_read
// INTERACTIVE promotion to the trusted console session (the shell + the
// console-attached login/corvus), keeping an arbitrary console-stdin-reading
// foreground program OUT of the INTERACTIVE band (audit F1). Fail-closed on NULL.
bool proc_is_console_owner(const struct Proc *p) {
    if (!p) return false;
    irq_state_t s = proc_table_lock_acquire();
    bool yes = (g_console_owner == p);
    proc_table_lock_release(s);
    return yes;
}

// C2-k1b F2: does `caller_sid` name the session that currently owns the console?
// PURE (no globals) so the gate logic is unit-testable. owner_sid==0 means "no
// owner" (e.g. post-SAK, which sets g_console_owner=NULL) -> never a match, so a
// session-less (sid 0) caller never spuriously matches a no-owner console.
VISIBLE_IF_KERNEL_TESTS
bool console_session_match(u32 owner_sid, u32 caller_sid) {
    return owner_sid != 0u && owner_sid == caller_sid;
}

// C2-k1b F2: may `p` flip the GLOBAL console line discipline (a phenotype
// TCSETS)? True iff p's session currently OWNS the console -- the foreground
// session shell (SPAWN_PERM_CONSOLE_OWNER) and the apps it spawns (which inherit
// its sid), the Linux "only the foreground pgrp may tcsetattr" rule at
// session granularity. A background/other-session proc, and every proc after a
// SAK (which sets g_console_owner=NULL), is refused -- closing the F2 window
// where a lingering phenotype flips ECHO on during corvus's trusted passphrase
// prompt. g_console_owner is NULL or a LIVE Proc under g_proc_table_lock (cleared
// on owner-death every path), so the sid deref is UAF-free (the sanctioned
// discipline, the g_console_owner header above).
bool proc_console_owner_in_session(const struct Proc *p) {
    if (!p) return false;
    irq_state_t s = proc_table_lock_acquire();
    u32 owner_sid = g_console_owner ? g_console_owner->sid : 0u;
    u32 caller_sid = p->sid;
    proc_table_lock_release(s);
    return console_session_match(owner_sid, caller_sid);
}

// IM-1 (IMPERIUM-DESIGN.md 11.3): the console OWNER a SAK unseated, handed
// back when the episode it opened ENDs -- else every imperium episode would
// leave the session without a Ctrl-C target until the next login (today the
// owner only returns when login spawns the next shell). Same lifetime
// discipline as g_console_owner: protected by g_proc_table_lock, cleared at
// the ZOMBIE chokepoint on that Proc's death and by its own relinquish, so it
// never dangles. Restored only into an EMPTY owner slot: a claim made during
// the episode (SPAWN_PERM_CONSOLE_OWNER) is never clobbered.
static struct Proc *g_console_owner_pre_sak;   // BSS NULL

// Hand the Ctrl-C target back to the Proc a SAK unseated, once the episode is
// over. Caller holds g_proc_table_lock. One-shot: the saved pointer is
// consumed either way. Only a LIVE Proc (the chokepoint clears a dead one, so
// the state check is belt and braces) and only into an empty slot.
static void proc_console_owner_restore_locked(void) {
    struct Proc *pre = g_console_owner_pre_sak;
    g_console_owner_pre_sak = NULL;
    if (!pre || pre->magic != PROC_MAGIC || pre->state != PROC_STATE_ALIVE) return;
    if (g_console_owner == NULL) g_console_owner = pre;
}

void proc_set_console_trusted(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *prev = g_console_trusted_proc;
    g_console_trusted_proc = p;
    // IM-1: the episode ARM is a property of the authority's IDENTITY -- a
    // new (or cleared) authority starts unarmed, and an episode the old one
    // left open ends fail-safe (the same abandon the ZOMBIE chokepoint runs).
    // cons's leaf lock nests under g_proc_table_lock here: a new edge with no
    // reverse (cons queries the table only with its own lock released).
    if (prev != p) {
        if (g_seat.phase != SEAT_NORMAL) proc_seat_fail_locked();
        cons_episode_disarm();
        if (cons_episode_abandon()) proc_console_owner_restore_locked();
    }
    proc_table_lock_release(s);
}

// g_console_renderer is the single bound console RENDERER (G-4, the R2-F6
// third console role): the Proc holding the /dev/consdrain + /dev/consfeed
// pair (Aurora). Same lifetime discipline as g_console_owner: protected by
// g_proc_table_lock, cleared by proc_become_zombie_locked on the holder's
// death so it never dangles. Distinct from BOTH the attach (elevation) and
// owner (Ctrl-C) roles -- holding it conveys exactly the drain/feed pair.
static struct Proc *g_console_renderer;   // BSS NULL

// The single-holder claim. Parent-side spawn_perm_grant_check already refuses
// a grant while a holder lives; this CAS-under-lock closes the residual race
// (two threads of the one console-attached Proc granting concurrently pass
// the check before either child stamps). The loser's child simply lacks the
// flag; the drain/feed open gate then refuses it -- fail-closed downstream,
// never a torn double-claim or a silent overwrite.
int proc_set_console_renderer(struct Proc *p) {
    if (!p) return -1;
    // The proc_mark_console_attached parity checks: the role is
    // trust-adjacent (it gates the drain/feed pair), so a caller bug
    // claiming it for a corrupted/dying descriptor surfaces loudly.
    if (p->magic != PROC_MAGIC)
        extinction("proc_set_console_renderer on corrupted Proc");
    if (p->state != PROC_STATE_ALIVE)
        extinction("proc_set_console_renderer on non-ALIVE Proc");
    irq_state_t s = proc_table_lock_acquire();
    if (g_console_renderer != NULL) {
        proc_table_lock_release(s);
        return -1;
    }
    g_console_renderer = p;
    // The proc_mark_console_attached idiom: an atomic RELAXED OR (the flag is
    // informational; the pointer under g_proc_table_lock is the authority the
    // gates compare against).
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_CONSOLE_RENDERER, __ATOMIC_RELAXED);
    proc_table_lock_release(s);
    return 0;
}

// Compare-only under g_proc_table_lock (the proc_is_console_owner shape): the
// pointer is written under that lock and cleared on holder-death, so a match
// implies a live holder; never dereferences.
bool proc_is_console_renderer(const struct Proc *p) {
    if (!p) return false;
    irq_state_t s = proc_table_lock_acquire();
    bool yes = (g_console_renderer == p);
    proc_table_lock_release(s);
    return yes;
}

bool proc_console_renderer_held(void) {
    irq_state_t s = proc_table_lock_acquire();
    bool held = (g_console_renderer != NULL);
    proc_table_lock_release(s);
    return held;
}

#ifdef KERNEL_TESTS
struct Proc *proc_test_console_renderer(void) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *r = g_console_renderer;
    proc_table_lock_release(s);
    return r;
}

// Test-only reset: release the role + the holder's flag (production releases
// only via proc_become_zombie_locked; tests claim on the live test thread's
// Proc / synthetic Procs and must restore boot state).
void proc_test_clear_console_renderer(void) {
    irq_state_t s = proc_table_lock_acquire();
    if (g_console_renderer != NULL) {
        __atomic_and_fetch(&g_console_renderer->proc_flags,
                           ~PROC_FLAG_CONSOLE_RENDERER, __ATOMIC_RELAXED);
    }
    g_console_renderer = NULL;
    proc_table_lock_release(s);
}
#endif

// Post the `interrupt` note (Ctrl-C) to the current console owner. Runs in the
// console_mgr kthread's process context. Reads g_console_owner + posts under
// g_proc_table_lock so the owner cannot be reaped/freed mid-post (the A-4b kill
// pattern: hold g_proc_table_lock, post a note; lock order g_proc_table_lock ->
// note q->lock). A no-op when there is no live owner (e.g. after joey exits, or
// a future SAK revoke-only).
// PTY-1b (PTY-DESIGN.md section 4): kernel-synthetic note fan-out to a
// process group -- the pgrp generalization of proc_console_post_interrupt
// below (see the notes.h declaration for the full contract). One
// g_proc_table_lock hold covers the membership walk, every member's post
// (the established g_proc_table_lock -> q->lock edge, the console-poster
// precedent -- the hold pins each member's lifetime across its post), and
// the per-member LS-5c terminate-wake (the wake's lock contract; it
// self-gates on the latch, so non-terminate names cost nothing). The walk
// visits each table-linked Proc exactly once (a rooted tree), and p->pgid
// is read under the lock that serializes setpgid/rfork/exit -- the F14
// exactly-once-per-member argument. pgid 0 is REFUSED (the boot group --
// kproc/joey -- is never a tty-signal target; the seam's fg_pgid can never
// be 0 since acquisition copies a setsid'd leader's pgid, but a stray
// caller must not be able to fan a terminate note across the boot chain).
struct pgrp_post_ctx { u32 pgid; const char *name; u32 arg; int posted; };
static int pgrp_post_cb(struct Proc *q, void *arg) {
    struct pgrp_post_ctx *c = arg;
    if (q->state == PROC_STATE_ALIVE && q->pgid == c->pgid) {
        if (notes_post(q, c->name, c->arg, NULL, true) == 0)
            c->posted++;
        proc_interrupt_terminate_wake(q);
        proc_caught_note_wake(q);   // item 11: the caught-note twin
    }
    return 0;   // keep walking -- every member gets its post
}
int notes_post_pgrp(u32 pgid, const char *name, u32 arg) {
    if (pgid == 0 || !name) return 0;
    struct pgrp_post_ctx ctx = { .pgid = pgid, .name = name, .arg = arg,
                                 .posted = 0 };
    irq_state_t s = proc_table_lock_acquire();
    proc_for_each_walk(kproc(), pgrp_post_cb, &ctx);
    proc_table_lock_release(s);
    return ctx.posted;
}

// The single-Proc sibling (PTY-1d; notes.h contract): the tty seam's F13
// second SIGHUP target. Same one-lock-hold post + terminate-wake shape as
// the pgrp fan-out, keyed by pid. pid 0 refused (never a valid target;
// the pgid-0 refusal analog).
int notes_post_pid(int pid, const char *name, u32 arg) {
    if (pid <= 0 || !name) return 0;
    int posted = 0;
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *q = proc_find_by_pid_walk(kproc(), pid);
    if (q && q->state == PROC_STATE_ALIVE) {
        if (notes_post(q, name, arg, NULL, true) == 0) posted = 1;
        proc_interrupt_terminate_wake(q);
        proc_caught_note_wake(q);   // item 11: the caught-note twin
    }
    proc_table_lock_release(s);
    return posted;
}

// PTY-1d (proc.h contract): the tcsetpgrp membership gate.
struct pgrp_in_sid_ctx { u32 pgid; u32 sid; bool found; };
static int pgrp_in_sid_cb(struct Proc *q, void *arg) {
    struct pgrp_in_sid_ctx *c = arg;
    if (q->state == PROC_STATE_ALIVE && q->pgid == c->pgid &&
        q->sid == c->sid) {
        c->found = true;
        return 1;   // stop walking
    }
    return 0;
}
bool proc_pgrp_in_session(u32 pgid, u32 sid) {
    if (pgid == 0) return false;
    struct pgrp_in_sid_ctx ctx = { .pgid = pgid, .sid = sid, .found = false };
    irq_state_t s = proc_table_lock_acquire();
    proc_for_each_walk(kproc(), pgrp_in_sid_cb, &ctx);
    proc_table_lock_release(s);
    return ctx.found;
}

// #55 (ARCH 23.5.3; proc.h contract): tty:winch to the console owner's PGRP.
// ONE g_proc_table_lock hold covers the owner resolve + the membership fan
// (pgrp_post_cb -- the notes_post_pgrp walk body, so the post + the
// self-gating terminate-wake ride the established g_proc_table_lock ->
// q->lock edge; tty:winch is informational and arms no latch, so the wake acts
// only on a latch an earlier note left armed, and then only on blocked threads
// outside a stop park, which re-check it). pgid 0 refused (the boot group -- kproc/joey -- is never
// a tty-signal target; the notes_post_pgrp precedent), so a bringup winch
// posts nothing.
void proc_console_post_winch(void) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *owner = g_console_owner;
    if (owner && owner->magic == PROC_MAGIC &&
        owner->state == PROC_STATE_ALIVE && owner->pgid != 0u) {
        struct pgrp_post_ctx ctx = { .pgid = owner->pgid,
                                     .name = NOTE_NAME_TTY_WINCH,
                                     .arg = 0u, .posted = 0 };
        proc_for_each_walk(kproc(), pgrp_post_cb, &ctx);
    }
    proc_table_lock_release(s);
}

void proc_console_post_interrupt(void) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *owner = g_console_owner;
    if (owner && owner->magic == PROC_MAGIC && owner->state == PROC_STATE_ALIVE) {
        notes_post(owner, "interrupt", 0u, NULL, true);
        // LS-5c (P3-terminate): if the post armed the terminate latch (the
        // owner has no handler and is not self-managing), wake its blocked
        // threads so the LS-5b terminate fires at their EL0-return tails.
        proc_interrupt_terminate_wake(owner);
        // item 11 (ARCH 8.8.3): the CAUGHT twin -- an owner with a handler or a
        // notes fd catches its `interrupt`, which arms the caught latch, not the
        // terminate one, so the wake above is a no-op for it. THIS wake unwinds
        // a Linux owner blocked in a call on signal(7)'s list -- its console
        // read, a pipe, a poll (SLEEP_NOTEINTR -> -T_E_INTR) -- so the handler
        // runs at once rather than when the call next returns. A native owner
        // (the `ut` shell) is never unwound: its waits ride the note out, and
        // its notes fd, whose data is the note, is readied by the post itself.
        // g_proc_table_lock is held, satisfying both wakes' contract.
        proc_caught_note_wake(owner);
    }
    proc_table_lock_release(s);
}

// A-5a (I-27 carry): `p` relinquishes its own console-attach. The attach-bit
// clear is the atomic proc_revoke_console_attached; the owner-pointer clear (when
// p IS the owner) takes g_proc_table_lock -- the same lock proc_console_sak +
// proc_set_console_owner hold, so the SAK cannot observe a torn owner/attach
// state. joey calls this at the bringup->session boundary; afterward no Proc is
// console-attached (corvus is g_console_trusted_proc, attached only on SAK), so a
// later SAK leaves corvus the SOLE attached Proc. owner -> NULL pre-SAK drops
// Ctrl-C (no foreground consumer at v1.0). The handler self-restricts (passes
// only the caller's Proc), so this never revokes another Proc.
void proc_console_relinquish(struct Proc *p) {
    if (!p) return;
    irq_state_t s = proc_table_lock_acquire();
    proc_revoke_console_attached(p);   // atomic AND on proc_flags
    if (g_console_owner == p) g_console_owner = NULL;
    // IM-1: a relinquish drops EVERY console role p holds, the saved pre-SAK
    // owner included -- joey is the owner during bringup and relinquishes at
    // the session boundary, and a SAK during bringup must not let a later
    // episode's END re-install init as the Ctrl-C target (the RW-7 R2-F2
    // kill, re-synthesized through the restore).
    if (g_console_owner_pre_sak == p) g_console_owner_pre_sak = NULL;
    // The trusted authority giving up the console mid-episode could never END
    // it through the gate -- so the relinquish ends it: the untrusted world
    // unfreezes, and no secret is in flight because its only reader just
    // left. The ARM persists (it is the consumer's declaration, and the next
    // SAK re-attaches the same Proc).
    if (g_console_trusted_proc == p) {
        if (g_seat.phase != SEAT_NORMAL) proc_seat_fail_locked();
        if (cons_episode_abandon()) proc_console_owner_restore_locked();
    }
    proc_table_lock_release(s);
}

// A-4c-2: the SAK transition (I-27 trusted-path handoff). Called from the
// console_mgr kthread on a recognized serial BREAK. The whole transition runs
// under g_proc_table_lock so the owner + trusted pointers cannot be reaped/freed
// mid-transition (the A-4c-1 console-owner lifetime discipline). RW-7 R2-F2: the
// SAK posts NO `interrupt`; revoke/mark/is-attached are lock-free atomic RMWs.
// IM-1 adds the `sak` note to the TRUSTED Proc under the same hold -- the
// g_proc_table_lock -> note q->lock edge is the one proc_become_zombie_locked's
// notes_post_child_exit already takes, so the lock order is unchanged.
static bool proc_console_sak_from(struct Proc *seat, u64 generation) {
    // DISPLAY-MODES.md 1b (audit F2): a SAK is a demand for the trusted path on
    // the EMERGENCY serial medium -- restore serial output regardless of any
    // renderer's silence, before anything else and covering the idempotent
    // repeat-SAK path below. Lockless relaxed store, so it takes no lock and
    // introduces no g_proc_table_lock -> g_cons.lock edge.
    bool        begin = false;
    const char *why;
    irq_state_t s = proc_table_lock_acquire();
    if (seat) {
        if (g_seat.service != seat || g_seat.generation != generation ||
                g_seat.phase != SEAT_QUIESCING || timer_now_ns() >= g_seat.deadline) {
            proc_table_lock_release(s);
            return false;
        }
        for (u32 i = 0; i < sizeof(g_seat.held); i++) {
            if (g_seat.held[i]) {
                proc_table_lock_release(s);
                return false;
            }
        }
    } else if (g_seat.phase != SEAT_NORMAL) {
        // A serial BREAK cannot redirect a live/failed graphical episode into
        // a different medium. A live owner recovers its seat (RESTORED); a dead
        // one's seat is already NORMAL.
        proc_table_lock_release(s);
        return false;
    }
    struct Proc *owner   = g_console_owner;
    struct Proc *trusted = g_console_trusted_proc;

    bool trusted_live = trusted && trusted->magic == PROC_MAGIC
                        && trusted->state == PROC_STATE_ALIVE;
    bool owner_live   = owner && owner->magic == PROC_MAGIC
                        && owner->state == PROC_STATE_ALIVE;

    // The HANDOFF is idempotent under a BREAK flood: once the trusted login
    // authority is the sole console authority (console-attached) and no owner
    // remains to revoke, a repeat SAK re-grants nothing. RW-7 R2-F1: post-fix
    // the trusted Proc is attach-only and is NEVER the console OWNER, so the
    // prior `owner == trusted` guard could no longer fire -- this is its
    // replacement. IM-1: a no-op handoff no longer RETURNS early -- the
    // episode decision below runs on every SAK, because the first SAK of a
    // session leaves the owner NULL until the next login, and an early return
    // would have made it the only SAK that could ever open an episode.
    bool steady = trusted_live && owner == NULL && proc_is_console_attached(trusted);
    if (!steady) {
        // (1) Revoke the console-attach bit from the current owner. RW-7 R2-F2:
        // post NO note here. Reusing `interrupt` to mean "you lost the console"
        // was a benign courtesy BEFORE LS-5; LS-5 made `interrupt` a real
        // terminate-if-uncaught note, so posting it to the old owner TERMINATES
        // a non-self-managing owner (joey during bringup -> init dies) or
        // spuriously kills a session shell's foreground command. SAK-revoke
        // needs its OWN note name (a dedicated `hangup` / `console-revoked`;
        // RW-7 R2-F3, a v1.x notes SEAM) -- until then, the attach-bit revoke
        // is the SAK's observable effect on the old owner (it loses elevation
        // authority). Guarded on a live owner: after the owner exited,
        // proc_become_zombie_locked already cleared it.
        if (owner_live) {
            proc_revoke_console_attached(owner);
            // IM-1: remember whom the SAK unseated, so the episode's END can
            // hand the Ctrl-C target back. Only a LIVE owner is worth saving;
            // a NULL owner (a session between logins) keeps the previously
            // saved one -- the shell that lost its Ctrl-C at an earlier
            // unarmed SAK gets it back at the next episode's END. A SAK
            // repeated while an episode is open saves nothing: that episode's
            // END restores the owner from before it began, not a claimant
            // that took the empty slot since. Stable here: BEGIN, END and
            // every abandon run under g_proc_table_lock, which this holds.
            if (!cons_episode_active()) g_console_owner_pre_sak = owner;
        }

        // (2) Re-grant the console-ATTACH (elevation authority) to the trusted
        // login authority, but do NOT make it the console OWNER. RW-7 R2-F1:
        // owner and attach are DISTINCT roles post-LS-5 -- the OWNER is the
        // `interrupt` (Ctrl-C) target; the ATTACH gates SAK/elevation
        // redemption (the devcap gate keys on PROC_FLAG_CONSOLE_ATTACHED).
        // corvus is the login AUTHORITY, never a Ctrl-C target; making it the
        // owner meant a Ctrl-C after SAK posted `interrupt` to corvus, arming
        // its terminate latch (non-self-managing) and killing the trusted path
        // until reboot. The Ctrl-C owner is re-established when login spawns
        // the session shell (SPAWN_PERM_CONSOLE_OWNER) -- or, since IM-1, when
        // the episode this SAK opens ENDs. FAIL-SAFE: with no trusted Proc
        // alive, the attach is simply not granted -- no Proc can redeem
        // elevation until a trusted login claims the console.
        g_console_owner = NULL;
        if (trusted_live) {
            proc_mark_console_attached(trusted);   // atomic OR; trusted ALIVE-checked
        }
    }

    // IM-1 (IMPERIUM-DESIGN.md 11.3): the EPISODE decision, on EVERY SAK. It
    // opens iff the trusted Proc is alive, ARMED as an episode consumer
    // (SYS_CONSOLE_EPISODE_ARM -- unarmed, the kernel alone must not freeze a
    // console nobody is there to unfreeze), and no episode is already open (a
    // repeat SAK is idempotent: no restart, no second note -- the operator
    // holding BREAK is one gesture). BEGIN and the `sak` note both happen
    // HERE, under the lock that ALIVE-checked the trusted Proc: its death /
    // relinquish / replacement (the same lock) is ordered entirely before or
    // after, so an episode never opens behind a consumer that just left. The
    // note can outlive its episode: a seat can fail and close it before corvus
    // reads the note, so corvus asks SEAT_QUERY's medium before it prompts. BEGIN
    // first, note second: a refused post (a Proc with no queue -- not a live
    // Proc, but the fail-safe costs one call) closes the episode again, because
    // an episode nobody was told about is a frozen console. The caught-note
    // wake is the poster's duty under this lock, as on the interrupt path. A
    // consumer that reads its notes from a descriptor has been told by the post
    // itself, and none of its waits unwinds for one: for it this is a kick of a
    // thread that runs.
    if (!trusted_live)               why = "no trusted proc";
    else if (!cons_episode_armed())  why = "unarmed";
    else if (cons_episode_active())  why = "active";
    else if (!cons_episode_begin())  why = "not begun";
    else if (notes_post(trusted, NOTE_NAME_SAK, 0u, NULL, true) != 0) {
        (void)cons_episode_abandon();
        why = "note refused";
    } else {
        proc_caught_note_wake(trusted);
        begin = true;
        why = "episode";
    }
    if (seat) {
        g_seat.phase = begin ? SEAT_EXCLUSIVE : SEAT_FAILED;
        g_seat.deadline = timer_now_ns() + 90000000000ull;
        seat_moved_locked();
    }
    proc_table_lock_release(s);

    // One line per SAK, in the caller's process context, via the #126
    // non-spinning emitter: the harness's witness that a BREAK reached the
    // kernel and what it decided (tools/interactive: the BREAK lever). Outside
    // the lock -- the emitter takes the TX ring lock and needs nothing of the
    // table.
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof(bytes));
    cons_diag_line_puts(&l, "cons: SAK (");
    cons_diag_line_puts(&l, why);
    cons_diag_line_puts(&l, ")\n");
    (void)cons_diag_line_emit(&l);
    return begin;
}

#ifdef KERNEL_TESTS
// Kernel-only fixture posture, compiled out of production. The test runner
// restores -1 BEFORE launching userspace; no syscall can change this setting.
static int g_test_serial_sak = -1;
int proc_test_serial_sak(int posture) {
    return __atomic_exchange_n(&g_test_serial_sak, posture, __ATOMIC_ACQ_REL);
}
#endif

// Serial authorization is a boot-selected recovery posture, never an automatic
// fallback when the graphical service fails. The bootloader/DTB is trusted;
// ordinary processes cannot alter this immutable property through /hw.
static bool serial_sak_configured(void) {
#ifdef KERNEL_TESTS
    int fixture = __atomic_load_n(&g_test_serial_sak, __ATOMIC_ACQUIRE);
    if (fixture >= 0) return fixture != 0;
#endif
    return dtb_bootargs_has_token("thylacine.serial-sak=1");
}

bool proc_console_sak(void) {
    if (!serial_sak_configured()) return false;
    cons_serial_silent_clear();
    return proc_console_sak_from(NULL, 0);
}

#ifdef KERNEL_TESTS
void proc_test_seat_reset(void) {
    irq_state_t lock = proc_table_lock_acquire();
    seat_zero(&g_seat, sizeof(g_seat));
    proc_table_lock_release(lock);
}
// The deadlines are 5 s and 90 s of wall clock; a test cannot wait them out.
void proc_test_seat_expire(void) {
    irq_state_t lock = proc_table_lock_acquire();
    g_seat.deadline = 0;
    proc_table_lock_release(lock);
}
// The renewal limit is 35 s of wall clock: a test moves it instead.
void proc_test_seat_limit(u64 limit) {
    irq_state_t lock = proc_table_lock_acquire();
    g_seat.quiesce_limit = limit;
    proc_table_lock_release(lock);
}
u64 proc_test_seat_deadline(u64 *limit) {
    irq_state_t lock = proc_table_lock_acquire();
    u64 deadline = g_seat.deadline;
    if (limit) *limit = g_seat.quiesce_limit;
    proc_table_lock_release(lock);
    return deadline;
}
#endif

bool proc_is_seat_service(struct Proc *p) {
    irq_state_t lock = proc_table_lock_acquire();
    bool yes = p && g_seat.service == p;
    proc_table_lock_release(lock);
    return yes;
}
u64 proc_seat_relayed_stripes(u64 server) {
    if (!server) return 0;
    irq_state_t lock = proc_table_lock_acquire();
    u64 service = proc_stripes(g_seat.client) == server ? proc_stripes(g_seat.service) : 0;
    proc_table_lock_release(lock);
    return service;
}
bool proc_is_seat_manager(struct Proc *p) {
    return p && (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED) & PROC_FLAG_SEAT_MANAGER);
}
void proc_mark_seat_manager(struct Proc *p) {
    if (p) __atomic_fetch_or(&p->proc_flags, PROC_FLAG_SEAT_MANAGER, __ATOMIC_RELAXED);
}
// THE SEAL (DEBUG-FS-DESIGN 3.2). PROC_FLAG_NODUMP and PROC_FLAG_NOTRACE are
// written ONLY through here, and only under g_proc_table_lock. Every /proc reader
// that consults them runs under that same lock (proc_for_each), so a read of a Proc
// happens wholly before its seal or wholly after it -- whichever axis admitted the
// reader (an owner axis that read the new identity, a CAP_HOSTOWNER axis that read
// no identity at all, a spawn that changed no identity), and including the read
// that races a Proc sealing ITSELF and then loading a secret. An ordering built from
// load order alone could not promise the last two. OR-only, so one-way by
// construction; SPAWN_PERM_SEAL's two bits land in ONE critical section, so no
// reader ever sees half a seal. The OR stays atomic: other bits of this word have
// writers that do not hold this lock.
// The image join + stamp. Both traverse the proc table, so both need
// g_proc_table_lock, which every caller already holds (the /proc gates run
// inside proc_for_each; the seal and the redeem take it themselves).
//
// These run INSIDE a walk -- /proc/<pid>/maps is mode 0444, and its read asks
// the seal, which asks the join -- so they nest a second traversal in the first.
// Both step with proc_walk_next, so the nesting costs no stack per tree level
// however deep an EL0 program builds the tree.
//
// WHO COUNTS AS A MAPPER: every Proc in the table whose `as` is the target's. A
// Proc leaves its space before it is a ZOMBIE (proc_leave_space_at_exit), and
// from then on the space's record answers for it.
struct proc_image_walk {
    const struct Proc    *target;
    struct ProcImageJoin *out;
    u32                   bits;      // the stamp's payload
};

// Visit every Proc in the table. Caller holds g_proc_table_lock.
static void proc_image_visit(void (*fn)(struct Proc *, struct proc_image_walk *),
                             struct proc_image_walk *w) {
    struct Proc *root = kproc();
    for (struct Proc *q = root; q; q = proc_walk_next(root, q)) fn(q, w);
}

static void proc_image_join_one(struct Proc *q, struct proc_image_walk *w) {
    if (q == w->target || q->as != w->target->as) return;
    w->out->caps  |= __atomic_load_n(&q->caps, __ATOMIC_ACQUIRE);
    w->out->flags |= __atomic_load_n(&q->proc_flags, __ATOMIC_ACQUIRE);
}

// What `as`'s records add to its image: the space's own record of departed
// holders, and -- while the space maps shared anonymous memory -- its share
// family's (votes 120 + 122; DEBUG-FS-DESIGN 3.4). O(1): the family replaced a
// walk of the space's mappings that had no practical bound (audit round 36
// F1). Read without as->lock, which a clone of this space holds across the
// whole copy, so a reader under g_proc_table_lock never waits on one (audit
// round 37 P2-1). The family pointer is stable under g_proc_table_lock, which
// the caller holds (the publication writes a published space's under it).
// vma_remove_in folds the family's taint into guards_ever and THEN lowers the
// count with a release store, so a count read here (acquire) that shows the
// unmap is followed by a guards_ever read that shows the fold: the mapping
// counted, or the fold, never neither. No VMA operation takes the count
// through zero while the bytes stay mapped (a split inserts its pieces before
// a merge removes one, the survivor still counted); a replace that unmaps
// the last piece and maps a fresh one in its place is an unmap, then a map.
struct proc_image_record {
    caps_t caps;
    u32    guards;
    bool   shared;
};

static void proc_image_record_locked(struct AddrSpace *as, struct proc_image_record *r) {
    r->caps = CAP_NONE;
    r->guards = 0;
    r->shared = false;
    if (!as) return;
    struct ShareFamily *f = __atomic_load_n(&as->family, __ATOMIC_ACQUIRE);
    if (f && __atomic_load_n(&as->shared_maps, __ATOMIC_ACQUIRE)) {
        r->caps   = __atomic_load_n(&f->caps, __ATOMIC_ACQUIRE);
        r->guards = __atomic_load_n(&f->guards, __ATOMIC_ACQUIRE);
        r->shared = true;
    }
    r->caps   |= __atomic_load_n(&as->caps_ever, __ATOMIC_ACQUIRE);
    r->guards |= __atomic_load_n(&as->guards_ever, __ATOMIC_ACQUIRE);
}

bool proc_image_tainted_locked(const struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) extinction("proc_image_tainted_locked: NULL or corrupted Proc");
    if (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED) return true;
    struct proc_image_record r;
    proc_image_record_locked(p->as, &r);
    return (r.guards & PROC_FLAG_DEBUG_TAINTED) != 0;
}

void proc_image_join_locked(const struct Proc *p, struct ProcImageJoin *out) {
    if (!out) extinction("proc_image_join_locked: NULL out");
    out->caps   = CAP_NONE;
    out->flags  = 0;
    out->shared = false;
    if (!p) return;
    if (!p->as) { out->caps = p->left_caps; return; }

    // The records: the holders that have LEFT the image, sole mapper or not --
    // what they held is still in the bytes (a creator's code aliases, a
    // driver's device windows, a sealed parent's secrets), and no live
    // mapper's word names it any more; the record is written in the hold of
    // this lock that takes a holder out of the walk below. And the other address
    // spaces this image reaches through shared anonymous memory: the share
    // family's record holds every member's caps and guards, departed ones
    // included, and while this space maps shared anonymous memory it makes
    // the image shared. Asked before the sole-owner return below, which knows
    // only this space.
    struct proc_image_record r;
    proc_image_record_locked(p->as, &r);
    out->caps  |= r.caps;
    out->flags |= r.guards;
    if (r.shared) out->shared = true;

    // No other reference at all: nothing to join, and no traversal to pay for.
    // This is the overwhelmingly common case, which is what keeps a per-operation
    // join off the cost budget.
    //
    // Note what is NOT claimed. proc_quiesce_owned_devices reads the same count
    // and may conclude "sole, and staying sole", because THERE the reader is the
    // last holder itself. This reader is a third party -- a debugger's thread, or
    // one thread of a redeeming Proc -- and addrspace_ref runs under no lock
    // inside proc_alloc_in, so the count genuinely CAN rise between this load and
    // the caller's decision. What makes that harmless is not stability but the
    // I-2 publication bound: a child published after the check carries caps
    // bounded by the parent this join already weighed, so it widens nothing the
    // check admitted.
    // Kernel-only retirement pins retain storage, never a competing mapper.
    if (addrspace_owner_count(p->as) <= 1) return;
    out->shared = true;
    struct proc_image_walk w = { .target = p, .out = out, .bits = 0 };
    proc_image_visit(proc_image_join_one, &w);
}

struct ShareFamily *proc_image_share_fork_locked(struct Proc *parent, struct Proc *child) {
    if (!parent || parent->magic != PROC_MAGIC || !child || child->magic != PROC_MAGIC)
        extinction("proc_image_share_fork_locked: NULL or corrupted Proc");
    struct AddrSpace *cas = child->as, *pas = parent->as;
    if (!cas || !pas || cas == pas) return NULL;
    // The clone puts a child that maps shared anonymous memory in a family; the
    // child is unpublished, so nothing has unmapped anything of it yet.
    if (cas->shared_maps && !cas->family)
        extinction("proc_image_share_fork_locked: a sharing child space outside any family");
    if (!cas->family) return NULL;

    // Link the parent's space to the child's family -- or, if a rival fork by
    // a peer thread gave the parent one after this fork's clone read it, move
    // the child onto the parent's: a space is in one family, and the parent's
    // is published. A published space's pointer is written only here, under
    // this lock, once (NULL to a family), and without the parent's as->lock,
    // which others hold for long walks (audit round 37 P2-1). The two
    // readers that do not hold this lock see it either way and are sound
    // either way: a clone that reads NULL gives its child a new family, which
    // its own publication moves onto this one (the arm below); an unmap fold
    // that reads NULL folds nothing, and misses nothing, because the child's
    // family is empty until the ORs below and what they add is the parent's
    // own (its join and word, and a child that inherits from it). A stamp
    // through the child comes after this hold, and the fold's fence orders
    // the parent's reads of any bytes it covers before the fold (vma_remove_in).
    struct ShareFamily *spare = NULL;
    struct ShareFamily *pf = pas->family;
    if (!pf) {
        share_family_get(cas->family);
        __atomic_store_n(&pas->family, cas->family, __ATOMIC_RELEASE);
    } else if (pf != cas->family) {
        share_family_get(pf);
        spare = cas->family;
        cas->family = pf;
    }

    // Everything that could drive these bytes from the parent's side: its
    // whole join (the Procs on its space, the space's departed holders, and
    // its family's record), its own word, and the child's. Read in the hold
    // that publishes the child, the one every elevation path holds, so an
    // elevation that raced ahead is weighed here and one that comes after
    // finds the image shared and is refused.
    struct ProcImageJoin j;
    proc_image_join_locked(parent, &j);
    caps_t caps = j.caps
                | __atomic_load_n(&parent->caps, __ATOMIC_ACQUIRE)
                | __atomic_load_n(&child->caps, __ATOMIC_ACQUIRE);
    u32 guards = (j.flags
                  | __atomic_load_n(&parent->proc_flags, __ATOMIC_ACQUIRE)
                  | __atomic_load_n(&child->proc_flags, __ATOMIC_ACQUIRE))
               & PROC_IMAGE_GUARDS;
    __atomic_fetch_or(&cas->family->caps, caps, __ATOMIC_RELEASE);
    __atomic_fetch_or(&cas->family->guards, guards, __ATOMIC_RELEASE);
    return spare;
}

static void proc_image_stamp_one(struct Proc *q, struct proc_image_walk *w) {
    if (q != w->target && q->as == w->target->as)
        __atomic_fetch_or(&q->proc_flags, w->bits, __ATOMIC_RELAXED);
}

// OR `bits` into `p` AND into every other mapper of its address space, and into
// its space's share family record -- a restriction on the
// image binds every door to it. Caller holds g_proc_table_lock, and no address
// space's lock.

static void proc_image_stamp_locked(struct Proc *p, u32 bits) {
    if (!p || p->magic != PROC_MAGIC)
        extinction("proc_image_stamp_locked: NULL or corrupted Proc");
    __atomic_fetch_or(&p->proc_flags, bits, __ATOMIC_RELAXED);
    // And every other space this image reaches through shared anonymous
    // memory (votes 120 + 122): the bits go on the share family's record,
    // which every member's join reads. The pointer is stable under this lock.
    u32 guards = bits & PROC_IMAGE_GUARDS;
    if (p->as && p->as->family && guards)
        __atomic_fetch_or(&p->as->family->guards, guards, __ATOMIC_RELEASE);
    if (!p->as || addrspace_owner_count(p->as) <= 1) return;
    struct proc_image_walk w = { .target = p, .out = NULL, .bits = bits };
    proc_image_visit(proc_image_stamp_one, &w);
}

void proc_mark_debug_tainted_locked(struct Proc *p) {
    proc_image_stamp_locked(p, PROC_FLAG_DEBUG_TAINTED);
}

bool proc_elevation_allowed_locked(const struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC)                 return false;
    if (p->state == PROC_STATE_ZOMBIE)                return false;
    if (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_DEBUG_TAINTED)
        return false;
    struct ProcImageJoin j;
    proc_image_join_locked(p, &j);
    // SHARED refuses too. NOT because caps spread -- they do not: the redeem ORs
    // one Proc's word, and sharing an AddrSpace shares no `caps`. It refuses
    // because a mapper can DRIVE the elevated Proc's memory and so wield its
    // authority indirectly, and because keeping elevated-and-shared from arising
    // is cheaper than reasoning about it everywhere afterwards.
    //
    // It is also NOT what makes the publication race safe -- the JOIN is. A peer
    // thread's rfork takes the address-space reference outside any lock, so this
    // check can read "not shared", grant the caps, and only then have the child
    // published against a now-elevated parent. That state is harmless because the
    // join weighs the union at the instant of any later attack, not because this
    // refusal prevented it. Crediting the refusal would be how the join later
    // gets deleted as redundant.
    if (j.shared)                                     return false;
    return (j.flags & PROC_FLAG_DEBUG_TAINTED) == 0;
}

static void proc_seal_locked(struct Proc *p, u32 bits) {
    // Only the two seal bits, and at least one. A caller passing a SPAWN_PERM_* value
    // or some other flag would otherwise seal nothing and say nothing.
    if (bits == 0 || (bits & ~(PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)))
        extinction("proc_seal: not a seal bit");
    // Across the IMAGE, not this Proc alone: a seal binding only the sealer would
    // leave every Proc sharing its address space as an unsealed door to the same
    // bytes -- which is the whole point of sealing at the seat bind, where the
    // asset is physical keys and private pixels.
    proc_image_stamp_locked(p, bits);
}
void proc_seal(struct Proc *p, u32 bits) {
    if (!p) return;
    irq_state_t s = proc_table_lock_acquire();
    proc_seal_locked(p, bits);
    proc_table_lock_release(s);
}

int proc_set_seat_service(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    int rc = -1;
    if (p && !g_seat.service && !g_seat.client) {
        u64 generation = g_seat.generation;
        seat_zero(&g_seat, sizeof(g_seat));
        g_seat.generation = generation;
        g_seat.service = p;
        // Before its first EL0 instruction: physical keys/private pixels must
        // never be exposed through a debug attach or core dump, even briefly.
        proc_seal_locked(p, PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE);
        rc = 0;
    }
    proc_table_lock_release(s);
    return rc;
}

// Warden designates the normal compositor at spawn. It remains untrusted:
// this role only admits broker requests, never physical input or private frames.
// It has two other effects: the band (ARCH 8.3), so only a designation that took sets
// the flag, and on a session it serves it may offer a share the seat service made
// (proc_seat_relayed_stripes).
int proc_set_seat_client(struct Proc *p) {
    irq_state_t lock = proc_table_lock_acquire();
    int rc = -1;
    if (p && g_seat.service && !g_seat.client && g_seat.phase == SEAT_NORMAL) {
        g_seat.client = p;
        seat_moved_locked();
        __atomic_fetch_or(&p->proc_flags, PROC_FLAG_SEAT_CLIENT, __ATOMIC_RELEASE);
        rc = 0;
    }
    proc_table_lock_release(lock);
    return rc;
}

// Caller holds the proc-table lock. Failing cancels the held grant, scrubs the
// secret queue and closes the episode the SEAT opened. It never closes an
// episode the seat does not own: a serial episode opens only while the seat is
// NORMAL (proc_console_sak_from refuses otherwise) and may outlast it, and
// abandoning one here would unfreeze the console under a serial key entry.
// Ordinary pixels come back only through SEAT_RESTORED, never from here.
static void proc_seat_fail_locked(void) {
    bool owns_episode = g_seat.phase == SEAT_EXCLUSIVE;
    cap_cancel_grant_locked(g_seat.grant_stripes, g_seat.grant_session);
    g_seat.grant_stripes = g_seat.grant_session = 0;
    g_seat.phase = SEAT_FAILED;
    seat_moved_locked();
    seat_zero(g_seat.keys, sizeof(g_seat.keys));
    g_seat.key_head = g_seat.key_len = 0;
    seat_zero(g_seat.frame, sizeof(g_seat.frame));
    g_seat.frame_len = g_seat.masked_len = 0;
    if (owns_episode && cons_episode_abandon()) proc_console_owner_restore_locked();
}

// A seat back at NORMAL through a failure retires its generation. Corvus polls
// after END, and NORMAL at the generation it holds is how it knows the restore
// committed the grant; a failure cancelled that grant. Not at the failure itself:
// Lictor keys its failure notice on the generation it activated.
static void seat_retire_generation_locked(void) {
    if (g_seat.generation != ~0ull) g_seat.generation++;
}

// Where the console episode runs, for Corvus to read instead of inferring it
// from the phase: a seat can reach NORMAL after the SAK that posted its note and
// before Corvus asks, and a serial prompt then sits on a console nothing froze.
// An active episode is the seat's only while the seat is EXCLUSIVE: BEGIN from a
// seat sets EXCLUSIVE, and END and every abandon leave it, all under
// g_proc_table_lock. The seat cannot open one over a serial episode, and a
// failure never closes a serial one, which is why FAILED can read serial.
static u32 seat_episode_medium_locked(void) {
    if (!cons_episode_active()) return SEAT_MEDIUM_NONE;
    return g_seat.phase == SEAT_EXCLUSIVE ? SEAT_MEDIUM_GRAPHICAL : SEAT_MEDIUM_SERIAL;
}

static u64 seat_client_locked(void) {
    struct Proc *client = g_seat.client;
    return client && client->state == PROC_STATE_ALIVE ? client->stripes : 0;
}

// A phase that ends at g_seat.deadline. The kernel applies the end at the next call.
static bool seat_phase_timed_locked(void) {
    return g_seat.phase != SEAT_NORMAL && g_seat.phase != SEAT_FAILED;
}

// Compared and not flagged: a change that forgot to say so is still news to the
// next poll, and one the service made and was answered is none.
static bool seat_news_locked(u64 now) {
    const struct seat_view *t = &g_seat.told;
    return t->generation != g_seat.generation || t->phase != g_seat.phase ||
           t->sequence != g_seat.frame_sequence || t->masked != g_seat.masked_len ||
           t->client != seat_client_locked() ||
           (seat_phase_timed_locked() && now >= g_seat.deadline);
}

short proc_seat_poll(struct Proc *p, short events, struct poll_waiter *pw) {
    irq_state_t lock = proc_table_lock_acquire();
    if (!p || g_seat.service != p) {
        proc_table_lock_release(lock);
        return POLLNVAL;
    }
    bool news = seat_news_locked(timer_now_ns());
    if (!news && seat_phase_timed_locked()) poll_waiter_due(pw, g_seat.deadline);
    if (pw) poll_waiter_list_register(&g_seat_watchers, pw);
    proc_table_lock_release(lock);
    return (short)(news ? events & POLLIN : 0);
}

static bool seat_attention_held(void) {
    bool ctrl = g_seat.held[SEAT_KEY_LEFTCTRL] || g_seat.held[SEAT_KEY_RIGHTCTRL];
    bool alt  = g_seat.held[SEAT_KEY_LEFTALT]  || g_seat.held[SEAT_KEY_RIGHTALT];
    return ctrl && alt && (g_seat.held[SEAT_KEY_DELETE] || g_seat.held[SEAT_KEY_F10]);
}

int proc_seat_op(struct Proc *p, u32 op, struct seat_message *m) {
    if (!p || !m) return -1;
    if (op == SEAT_ACK) return proc_console_sak_from(p, m->generation) ? 0 : -1;
    irq_state_t lock = proc_table_lock_acquire();
    bool service = g_seat.service == p;
    bool corvus = g_console_trusted_proc == p;
    int rc = -1;
    u64 now = timer_now_ns();
    if (!service && !corvus) goto done;
    if (seat_phase_timed_locked() && now >= g_seat.deadline) proc_seat_fail_locked();
    if (op == SEAT_CLIENT && service) {
        seat_zero(m, sizeof(*m));
        m->sequence = g_seat.told.client = seat_client_locked();
        if (m->sequence) m->code = (u32)g_seat.client->pid;
        rc = 0; goto done;
    }
    if (op == SEAT_QUERY && corvus) { rc = 0; goto status; }
    if (op == SEAT_STATUS && service) { rc = 0; goto status; }
    if (op == SEAT_INPUT && service) {
        if (m->code >= sizeof(g_seat.held) || m->value > 2 || m->length > 4) goto done;
        g_seat.held[m->code] = m->value != 0;
        if (g_seat.phase == SEAT_NORMAL && seat_attention_held()) {
            if (!g_console_trusted_proc || !cons_episode_armed() || cons_episode_active() ||
                    g_seat.generation == ~0ull) goto done;
            g_seat.generation++;
            g_seat.phase = SEAT_QUIESCING;
            g_seat.frame_sequence = g_seat.visible_sequence = 0;
            g_seat.frame_len = g_seat.masked_len = 0;
            g_seat.key_head = g_seat.key_len = 0;
            seat_zero(g_seat.frame, sizeof(g_seat.frame));
            seat_zero(g_seat.keys, sizeof(g_seat.keys));
            g_seat.deadline = now + SEAT_QUIESCE_NS;
            g_seat.quiesce_limit = now + SEAT_QUIESCE_LIMIT_NS;
            seat_moved_locked();
        } else if (g_seat.phase == SEAT_EXCLUSIVE && m->value == 1 &&
                g_seat.frame_sequence != 0 && g_seat.visible_sequence == g_seat.frame_sequence) {
            if (m->length > sizeof(g_seat.keys) - g_seat.key_len) {
                proc_seat_fail_locked();
                goto done;
            }
            for (u32 i = 0; i < m->length; i++) {
                u32 tail = (g_seat.key_head + g_seat.key_len++) % sizeof(g_seat.keys);
                g_seat.keys[tail] = m->data[i];
            }
        }
        rc = 0; goto status;
    }
    if (!m->generation || m->generation != g_seat.generation) goto done;
    if (op == SEAT_FAIL && service) { proc_seat_fail_locked(); rc = 0; goto status; }
    // An expired quiesce has already failed above, so a renewal only ever extends a
    // live one, and never past the limit the chord set.
    if (op == SEAT_RENEW && service && g_seat.phase == SEAT_QUIESCING) {
        if (now >= g_seat.quiesce_limit) goto done;
        u64 renewed = now + SEAT_QUIESCE_NS;
        // Never earlier, so no walk is owed (specs/poll_due.tla Move).
        g_seat.deadline = renewed < g_seat.quiesce_limit ? renewed : g_seat.quiesce_limit;
        rc = 0; goto status;
    }
    // RESTORED closes RESTORING (the episode ended; commit its grant) and also
    // FAILED (nothing to commit: the failure already cancelled the grant and
    // zeroed its identity, so this arm can release no authority). Without the
    // second arm a benign timeout -- a chord held past the quiesce deadline, a
    // prompt left idle -- left the display dark until both seat processes died.
    if (op == SEAT_RESTORED && service &&
            (g_seat.phase == SEAT_RESTORING || g_seat.phase == SEAT_FAILED)) {
        for (u32 i = 0; i < sizeof(g_seat.held); i++) if (g_seat.held[i]) goto done;
        bool failed = g_seat.phase == SEAT_FAILED;
        // Physical restore + release drainage have completed. This release is the
        // authority commit, ordered with failure by our lock.
        if (g_seat.grant_stripes && !cap_release_seat_grant_locked(
                g_seat.grant_stripes, g_seat.grant_session)) {
            proc_seat_fail_locked(); goto done;
        }
        g_seat.phase = SEAT_NORMAL;
        seat_moved_locked();
        if (failed) seat_retire_generation_locked();
        g_seat.grant_stripes = g_seat.grant_session = 0;
        g_seat.masked_len = 0;
        seat_zero(g_seat.keys, sizeof(g_seat.keys));
        seat_zero(g_seat.frame, sizeof(g_seat.frame));
        g_seat.frame_len = g_seat.key_head = g_seat.key_len = 0;
        rc = 0; goto status;
    }
    if (op == SEAT_VISIBLE && service && g_seat.phase == SEAT_EXCLUSIVE &&
            m->sequence == g_seat.frame_sequence && m->sequence != 0) {
        g_seat.visible_sequence = m->sequence;
        rc = 0; goto status;
    }
    if (op == SEAT_FRAME && corvus && g_seat.phase == SEAT_EXCLUSIVE) {
        if (!m->length || m->length > SEAT_FRAME_MAX || g_seat.frame_sequence == ~0ull) goto done;
        seat_zero(g_seat.frame, sizeof(g_seat.frame));
        seat_copy(g_seat.frame, m->data, m->length);
        g_seat.frame_len = m->length;
        g_seat.frame_sequence++;
        seat_moved_locked();
        // Never apply queued keystrokes to changed authorization content.
        seat_zero(g_seat.keys, sizeof(g_seat.keys));
        g_seat.key_head = g_seat.key_len = 0;
        rc = 0; goto status;
    }
    if (op == SEAT_MASK && corvus && g_seat.phase == SEAT_EXCLUSIVE && m->value <= 256) {
        g_seat.masked_len = m->value;
        seat_moved_locked();
        rc = 0; goto status;
    }
    if (op == SEAT_GRANT && corvus && g_seat.phase == SEAT_EXCLUSIVE &&
            g_seat.frame_sequence != 0 && g_seat.visible_sequence == g_seat.frame_sequence &&
            m->length == 40 && !g_seat.grant_stripes) {
        u64 args[5];
        for (u32 i = 0; i < 5; i++) {
            args[i] = 0;
            for (u32 j = 0; j < 8; j++) args[i] |= (u64)m->data[i * 8 + j] << (j * 8);
        }
        // The grant waits under this same lock, so an owner's death or a timeout
        // cannot cross its publication.
        long granted = cap_register_seat_grant_locked(p, args[0], args[1], args[2], args[3],
                                                      args[4]);
        if (granted >= 0) {
            g_seat.grant_stripes = args[1];
            g_seat.grant_session = (u32)args[3];
        }
        seat_zero(args, sizeof(args));
        rc = granted >= 0 ? 0 : -1;
        goto status;
    }
    if (op == SEAT_KEY && corvus && g_seat.phase == SEAT_EXCLUSIVE) {
        seat_zero(m, sizeof(*m));
        m->generation = g_seat.generation;
        m->phase = g_seat.phase;
        if (g_seat.key_len) {
            m->data[0] = g_seat.keys[g_seat.key_head];
            g_seat.keys[g_seat.key_head] = 0;
            g_seat.key_head = (g_seat.key_head + 1) % sizeof(g_seat.keys);
            g_seat.key_len--;
            m->length = 1;
        }
        rc = 0; goto done;
    }
    goto done;
status:
    seat_zero(m, sizeof(*m));
    m->generation = g_seat.generation;
    m->sequence = g_seat.frame_sequence;
    m->code = op == SEAT_QUERY ? seat_episode_medium_locked() : g_seat.masked_len;
    m->value = g_seat.frame_sequence && g_seat.visible_sequence == g_seat.frame_sequence;
    m->phase = g_seat.phase;
    if (service) {
        m->length = g_seat.frame_len;
        seat_copy(m->data, g_seat.frame, g_seat.frame_len);
        g_seat.told.generation = m->generation;
        g_seat.told.sequence   = m->sequence;
        g_seat.told.phase      = m->phase;
        g_seat.told.masked     = g_seat.masked_len;
    }
done:
    proc_table_lock_release(lock);
    return rc;
}

// IM-1: the SYS_CONSOLE_EPISODE op core. The gate is the trusted IDENTITY
// (not the attach bit): the SAK attached the trusted Proc, and a relinquish
// ends the episode by itself, so "trusted && open" is the whole condition. One
// g_proc_table_lock hold covers gate + act + owner restore, so a concurrent
// ZOMBIE chokepoint (which clears the trusted pointer and abandons the episode
// under the same lock) is ordered entirely before or entirely after.
int proc_console_episode(struct Proc *p, u32 op) {
    if (!p) return -1;
    int rc = -1;
    irq_state_t s = proc_table_lock_acquire();
    if (g_console_trusted_proc == p) {
        switch (op) {
        case SYS_CONSOLE_EPISODE_ARM:
            cons_episode_arm();
            rc = 0;
            break;
        case SYS_CONSOLE_EPISODE_END:
            if (cons_episode_end()) {
                if (g_seat.phase == SEAT_EXCLUSIVE) {
                    g_seat.phase = SEAT_RESTORING;
                    g_seat.deadline = timer_now_ns() + 5000000000ull;
                    seat_moved_locked();
                    seat_zero(g_seat.keys, sizeof(g_seat.keys));
                    g_seat.key_head = g_seat.key_len = 0;
                }
                proc_console_owner_restore_locked();
                rc = 0;
            }
            break;
        default:
            break;
        }
    }
    proc_table_lock_release(s);
    return rc;
}

#ifdef KERNEL_TESTS
struct Proc *proc_test_console_owner_pre_sak(void) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *o = g_console_owner_pre_sak;
    proc_table_lock_release(s);
    return o;
}

struct Proc *proc_test_console_trusted(void) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *t = g_console_trusted_proc;
    proc_table_lock_release(s);
    return t;
}

// Test-only: read g_console_owner (the SAK-transition target assertion in
// kernel/test/test_cons.c). Externed in the test (the proc_test_link pattern).
struct Proc *proc_test_console_owner(void) {
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *o = g_console_owner;
    proc_table_lock_release(s);
    return o;
}
#endif

// =============================================================================
// P5-corvus-srv-impl-a2: the /srv service-registry post-gate.
// =============================================================================
//
// PROC_FLAG_MAY_POST_SERVICE marks a Proc allowed to register a name in
// the /srv service registry via SYS_POST_SERVICE. joey is the sole
// stamper — it marks the corvus Proc it spawns (CORVUS-DESIGN.md §6.1) —
// so an ordinary Proc cannot post or hijack /srv/corvus, and a
// tombstoned name is re-postable only by a marked Proc. Same one-way
// discipline as console-attachment: kernel-stamped, never cleared, never
// propagated by rfork. specs/corvus.tla pins it as MarkMayPost gating
// PostService.

void proc_mark_session_registry(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC || p->state != PROC_STATE_ALIVE)
        extinction("proc_mark_session_registry: invalid Proc");
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_SESSION_REGISTRY, __ATOMIC_RELAXED);
}

bool proc_may_create_srv_registry(const struct Proc *p) {
    return p && p->magic == PROC_MAGIC &&
        (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_SESSION_REGISTRY);
}

void proc_mark_may_post_service(struct Proc *p) {
    if (!p)                    extinction("proc_mark_may_post_service(NULL)");
    if (p->magic != PROC_MAGIC)
        extinction("proc_mark_may_post_service on corrupted Proc");
    // The post-gate is trust-conferring — refuse to stamp a dying/zombie
    // descriptor so a caller bug surfaces loudly (mirrors
    // proc_mark_console_attached).
    if (p->state != PROC_STATE_ALIVE)
        extinction("proc_mark_may_post_service on non-ALIVE Proc");
    // One-way, idempotent — never cleared, never propagated by rfork
    // (rfork_internal does not copy proc_flags). The OR is atomic: A-4c-2
    // made PROC_FLAG_CONSOLE_ATTACHED (same word) multi-writer, so every
    // proc_flags RMW is atomic to avoid a torn update clobbering the console
    // bit. (This writer is itself disjoint from the SAK -- it stamps a child
    // in the spawn thunk pre-EL0, never the live console owner -- but the
    // all-RMWs-atomic posture closes the class.)
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_MAY_POST_SERVICE, __ATOMIC_RELAXED);
}

// arm-6 (IDENTITY-DESIGN §9.9.1): stamp PROC_FLAG_SESSION_HANGUP -- the mark
// that makes a session leader's death hang up (terminate) the rest of its
// session (the login-session reclamation). Set in the spawn thunk right after
// proc_setsid made the child a session leader. Same one-way / atomic-RMW /
// refuse-non-ALIVE discipline as proc_mark_may_post_service (the flag word is
// multi-writer via the SAK's console-attach RMW, so the OR must be atomic);
// never cleared, never propagated by rfork. The death hook additionally gates on
// p->sid == p->pid, so a stray flag on a non-leader (a setsid that somehow
// failed) is inert.
//
// The leader's own login_sid is its pid, and all that it starts has it from there.
// One that was itself started in a login session keeps that session's: a program
// that may start sessions would otherwise have a way out of its own.
//
// False once the machine is closing (proc_sessions_close), and nothing is
// stamped. Asked under the lock of that call's walk, so a session is refused
// here or seen there.
bool proc_arm_session_hangup(struct Proc *p) {
    if (!p)                    extinction("proc_arm_session_hangup(NULL)");
    if (p->magic != PROC_MAGIC)
        extinction("proc_arm_session_hangup on corrupted Proc");
    if (p->state != PROC_STATE_ALIVE)
        extinction("proc_arm_session_hangup on non-ALIVE Proc");
    irq_state_t s = proc_table_lock_acquire();
    bool open = g_sessions_end == SESSIONS_OPEN;
    if (open) {
        __atomic_or_fetch(&p->proc_flags, PROC_FLAG_SESSION_HANGUP, __ATOMIC_RELAXED);
        if (p->login_sid == 0) p->login_sid = (u32)p->pid;
    }
    proc_table_lock_release(s);
    return open;
}

// CL-5: resolve a spawn's requested page_budget against the parent's authority.
// ONE function so both spawn entry points share the decision -- the
// spawn_perm_grant_check discipline (grant authority lives in exactly one
// place). Returns the child's budget, or 0 to REFUSE the spawn.
u32 proc_spawn_budget_resolve(const struct Proc *parent, u32 req) {
    if (!parent) return 0;                      // fail-closed on a bad caller
    u32 inherited = parent->page_budget;
    // A parent whose own budget is somehow unset would otherwise hand its child
    // a 0 (= refuse-every-charge) budget. Treat it as the default; the invariant
    // is that a live Proc always carries a nonzero budget.
    if (inherited == 0) inherited = proc_default_page_budget();
    if (req == 0) return inherited;             // the compatible default
    // The hard cap binds EVERY request, authority or not: this is what keeps
    // the box-cliff protection: no Proc can ever demand more than the machine
    // has (B-1a': the user pool).
    if (req > proc_page_budget_hard_max()) return 0;   // refuse (never silently clamp)
    if (req <= inherited) return req;           // reduction needs no authority
    if (proc_may_raise_page_budget(parent)) return req;
    return 0;                                   // raise without authority -> refuse
}

// The thread budget's decision, the page budget's rules (ARCH 7.3.5).
u32 proc_spawn_thread_budget_resolve(const struct Proc *parent, u32 req) {
    if (!parent) return 0;
    u32 inherited = __atomic_load_n(&parent->thread_budget, __ATOMIC_RELAXED);
    if (inherited == 0) inherited = proc_default_thread_budget();
    if (req == 0) return inherited;
    if (req > proc_thread_budget_hard_max()) return 0;   // refuse (never silently clamp)
    if (req <= inherited) return req;                   // reduction needs no authority
    if (proc_may_raise_thread_budget(parent)) return req;
    return 0;
}

void proc_mark_may_raise_thread_budget(struct Proc *p) {
    if (!p)                    extinction("proc_mark_may_raise_thread_budget(NULL)");
    if (p->magic != PROC_MAGIC)
        extinction("proc_mark_may_raise_thread_budget on corrupted Proc");
    if (p->state != PROC_STATE_ALIVE)
        extinction("proc_mark_may_raise_thread_budget on non-ALIVE Proc");
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_MAY_RAISE_THREAD_BUDGET,
                      __ATOMIC_RELAXED);
}

bool proc_may_raise_thread_budget(const struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return false;
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED)
            & PROC_FLAG_MAY_RAISE_THREAD_BUDGET) != 0;
}

// CL-5: the page-budget raise authority. Same one-way / atomic-RMW / never-
// rfork-propagated discipline as proc_mark_may_post_service above.
void proc_mark_may_raise_page_budget(struct Proc *p) {
    if (!p)                    extinction("proc_mark_may_raise_page_budget(NULL)");
    if (p->magic != PROC_MAGIC)
        extinction("proc_mark_may_raise_page_budget on corrupted Proc");
    if (p->state != PROC_STATE_ALIVE)
        extinction("proc_mark_may_raise_page_budget on non-ALIVE Proc");
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_MAY_RAISE_PAGE_BUDGET,
                      __ATOMIC_RELAXED);
}

bool proc_may_raise_page_budget(const struct Proc *p) {
    // Fail-closed on NULL/corrupt: this gates a resource RAISE, so the safe
    // default is "may not raise" (the child then gets the parent's budget).
    if (!p || p->magic != PROC_MAGIC) return false;
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED)
            & PROC_FLAG_MAY_RAISE_PAGE_BUDGET) != 0;
}

bool proc_may_post_service(const struct Proc *p) {
    // Fail-closed: a NULL or corrupted Proc reads as NOT permitted — this
    // query gates SYS_POST_SERVICE, so the safe default on a bad pointer
    // is "may not post." Atomic load (the word is multi-writer post-A-4c-2).
    if (!p || p->magic != PROC_MAGIC) return false;
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED)
            & PROC_FLAG_MAY_POST_SERVICE) != 0;
}

// LS-5 (P2 default disposition): the self-managing-notes mark. A Proc that
// opens its notes fd declares it consumes its own notes; the uncaught-
// `interrupt` default-terminate exempts it (notes_deliver_at_el0_return).
void proc_mark_self_managing_notes(struct Proc *p) {
    if (!p)                    extinction("proc_mark_self_managing_notes(NULL)");
    if (p->magic != PROC_MAGIC)
        extinction("proc_mark_self_managing_notes on corrupted Proc");
    // The sole caller (sys_note_open_handler) runs on the Proc's own thread
    // mid-syscall, so the Proc is always ALIVE -- a non-ALIVE Proc here is a
    // caller bug; surface it loudly (mirrors proc_mark_may_post_service).
    if (p->state != PROC_STATE_ALIVE)
        extinction("proc_mark_self_managing_notes on non-ALIVE Proc");
    // Idempotent; never propagated by rfork (rfork_internal does not copy
    // proc_flags); CLEARED at every exec (proc_exec_drop_image_state, both
    // arms -- Design D audit F1: the mark is the IMAGE's, and a Linux image
    // carrying it would have its delivery switched off). Atomic OR: the proc_flags
    // word is multi-writer post-A-4c-2 (the SAK kthread mutates the console
    // bit), so every RMW on it must be atomic. RELAXED: the bit is a
    // standalone predicate with no ordering dependency.
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_SELF_MANAGING_NOTES, __ATOMIC_RELAXED);
}

bool proc_is_self_managing_notes(const struct Proc *p) {
    // Fail-closed: a NULL or corrupted Proc reads as NOT self-managing — the
    // SAFE default, since this query gates the uncaught-interrupt default-
    // terminate (an unverifiable Proc must not dodge it). Atomic load (the
    // word is multi-writer post-A-4c-2).
    if (!p || p->magic != PROC_MAGIC) return false;
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED)
            & PROC_FLAG_SELF_MANAGING_NOTES) != 0;
}

bool proc_intr_terminate_pending(const struct Proc *p) {
    // Fail-closed: a NULL or corrupted Proc reads as nothing-pending. Acquire
    // pairs with the release set in notes_post's arm (the latch is read
    // LOCK-FREE by the #811 sleep predicate, thread_die_pending — see the
    // PROC_FLAG_INTR_TERMINATE_PENDING contract in proc.h).
    if (!p || p->magic != PROC_MAGIC) return false;
    // PTY-1b + #237: ANY terminate-class latch (interrupt / tty:quit-hup /
    // pipe) -- this is the wake gate; the per-family mask precision lives in
    // thread_die_pending's re-check, so a spurious wake here costs one
    // predicate re-evaluation, never a wrong unwind. The whole-class MASK, not
    // the per-family bits: the gate only asks "is a terminate pending at all",
    // and #237's pipe latch must fire it too or a pipe-terminate latched on a
    // syscall-blocked thread would sleep until an unrelated wake.
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE)
            & PROC_FLAG_TERMINATE_PENDING_MASK) != 0;
}

bool proc_caught_note_pending(const struct Proc *p) {
    // item 11 (ARCH 8.8.3): the non-death twin of proc_intr_terminate_pending.
    // Fail-closed. Acquire pairs with the release arm in notes_post so the
    // lock-free reader (thread_caught_note_deliverable) sees a published latch.
    // The wake gate; per-family mask precision lives in the reader's re-check,
    // so a spurious wake costs one predicate re-eval, never a wrong unwind --
    // exactly as the terminate-latch gate above.
    if (!p || p->magic != PROC_MAGIC) return false;
    return (__atomic_load_n(&p->note_caught, __ATOMIC_ACQUIRE)
            & CAUGHT_LATCH_MASK) != 0;
}

// LS-5c (P3-terminate, ARCH 8.8.2): wake every blocked Thread of `p` so it
// unwinds (*_INTR) to its EL0-return tail, where the LS-5b uncaught-interrupt
// default-terminate fires against the live queue. The walk is the #811
// universal death-wake template (proc_group_terminate, above the same lock
// contract): the only record of "Thread T sleeps on Rendez R" is the reverse
// pointer t->rendez_blocked_on, read under the peer's wait_lock -- the same
// lock the sleeper's register-then-observe takes, which is the I-9
// serialization -- with wait_lock HELD ACROSS wakeup (Option A) so a torpor
// waiter's stack rendez cannot be popped out from under the waker.
//
// Deliberate delta from the death template (see the proc.h contract):
// a kick of each thread running elsewhere in
// place of smp_resched_others. Since #964 the IRQ-from-EL0 tail carries the
// notes leg, so IPI_RESCHED makes a thread spinning at EL0 take the interrupt
// at once rather than at its next tick; only the CPUs running a thread of `p`
// are kicked. sched_kick_thread is gated off in the in-kernel tests, so the
// unit test still drives this REAL waker under the deterministic single-CPU
// harness (the death test must hand-roll the cascade to avoid waking idle
// secondaries).
//
// A thread parked on its own debug_rendez is skipped. Both sleeps there (the
// stop parks) are death-only (DEBUG-FS-DESIGN 5g), so the wake could only be
// absorbed, and absorbing it runs the thread for a moment: a confirmed stop
// would read as unsettled and refuse the stopped-only surface. The latch stays
// armed while a stop lasts, so every later post to the group would repeat that.
// The death cascade above wakes the parks; this walk has nothing to tell them.
void proc_interrupt_terminate_wake(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (p == g_kproc) return;            // belt: the arm never latches kproc
    if (p->state != PROC_STATE_ALIVE) return;
    if (!proc_intr_terminate_pending(p)) return;
    irq_state_t s = proc_threads_lock(p);
    for (struct Thread *peer = p->threads; peer; peer = peer->next_in_proc) {
        irq_state_t ws = spin_lock_irqsave(&peer->wait_lock);
        struct Rendez *r = peer->rendez_blocked_on;
        if (r && r != &peer->debug_rendez) wakeup(r);
        spin_unlock_irqrestore(&peer->wait_lock, ws);
        sched_kick_thread(peer);
    }
    proc_threads_unlock(p, s);
}

// item 11 (ARCH 8.8.3): the CAUGHT-note twin of proc_interrupt_terminate_wake,
// on the same lock contract (it takes p->threads_lock; see the proc.h
// contract), gated on the caught-note sub-field instead of the terminate latch.
// Interrupt-posting sites call it right after proc_interrupt_terminate_wake: for
// a given post exactly one of the two latches is armed (uncaught -> terminate;
// caught -> this sub-field; notes_post's arm-refusal keeps them exclusive), so
// the other is a no-op. Until 2026-10-12 it woke every blocked thread and the
// first to claim the family unwound, so a child's SIGCHLD returned EINTR from a
// worker's ppoll while main ran (L285). It now chooses one thread
// (dec-2026-10-12-note-target).
void proc_caught_note_wake(struct Proc *p) {
    proc_caught_note_walk(p, NULL);
}

// ARCH 8.8.3, "Which thread takes a caught note" (operator votes 2026-10-12;
// specs/caught_target.tla). A candidate for family `fam` is not exiting and not
// doomed by an exec (both read under p->threads_lock, which every walk holds),
// has the family unmasked,
// runs no handler, and is not in a wait that holds. The mask and the handler
// flag are the thread's own (thread.h), written without a lock: exact only
// while it is blocked (it wrote them before it published its wait under
// wait_lock); an awake thread designated on a stale value gives the
// designation up at its tail or at its next wait (caught_target.tla Fresh,
// BUGGY_STALE_KEEPS).
static bool caught_candidate(const struct Proc *p, const struct Thread *x, u32 fam) {
    if (x->state == THREAD_EXITING) return false;
    // An exec has doomed it: it dies at its tail before the notes leg runs.
    if (proc_exec_dooms(p, x)) return false;
    if (__atomic_load_n(&x->note_mask, __ATOMIC_RELAXED) & fam) return false;
    if (__atomic_load_n(&x->in_handler, __ATOMIC_RELAXED)) return false;
    return __atomic_load_n(&x->caught_wait, __ATOMIC_RELAXED) != CAUGHT_WAIT_HOLDS;
}

static bool caught_waits(const struct Thread *x, u8 kind) {
    return __atomic_load_n(&x->caught_wait, __ATOMIC_RELAXED) == kind;
}

// The preference among candidates: the posting thread, main (the oldest live
// thread, proc_main_thread_locked), any thread not blocked, main blocked in an
// unwinding wait, then any thread blocked in one. A thread not blocked reaches
// an EL0-return tail soon (an EL0 spinner by the kick), so a sleeper is
// interrupted only when none can. This is the operator's order, not Linux's:
// complete_signal takes the target (main, for kill) whenever it can take the
// signal, waking it from an interruptible sleep even while a worker runs.
static struct Thread *caught_pick(struct Proc *p, u32 fam, struct Thread *poster,
                                  struct Thread *skip) {
    ASSERT_TL_HELD(p);
    struct Thread *main_t = proc_main_thread_locked(p);
    if (main_t == skip) main_t = NULL;
    if (poster && poster != skip && caught_candidate(p, poster, fam)) return poster;
    static const u8 order[2] = { CAUGHT_WAIT_NONE, CAUGHT_WAIT_UNWINDS };
    for (u32 i = 0; i < 2u; i++) {
        if (main_t && caught_candidate(p, main_t, fam) && caught_waits(main_t, order[i]))
            return main_t;
        for (struct Thread *x = p->threads; x; x = x->next_in_proc)
            if (x != skip && caught_candidate(p, x, fam) && caught_waits(x, order[i]))
                return x;
    }
    return NULL;
}

// Make a designee take its note: wake it if it is blocked in an unwinding wait,
// else kick it, so a thread running at EL0 takes an IRQ into its tail. Only a
// Proc that a table governs has waits of that kind (thread_caught_wait_kind).
// Caller holds x->wait_lock.
static void caught_rouse_locked(struct Thread *x) {
    if (caught_waits(x, CAUGHT_WAIT_UNWINDS) && notes_table_governs(x->proc)) {
        struct Rendez *r = x->rendez_blocked_on;
        if (r && r != &x->debug_rendez) wakeup(r);
        return;
    }
    sched_kick_thread(x);
}

enum { CAUGHT_DESIGNATED, CAUGHT_SETTLED, CAUGHT_STALE };

// Picks a family may go through before the walk falls back to waking every
// unwinding sleeper. A pick goes stale only when its thread entered a wait
// that holds, or a handler, between the pick and the re-check.
#define CAUGHT_REPICKS 4u

#ifdef KERNEL_TESTS
// Test hook: the next `n` designations in `p` go stale, as when
// each pick enters a wait that holds between the pick and the re-check. Returns
// what the last count left unconsumed; (NULL, 0) resets.
static struct Proc *g_caught_stale_proc;
static u32          g_caught_stale_left;
u32 caught_force_stale_for_test(struct Proc *p, u32 n) {
    __atomic_store_n(&g_caught_stale_proc, p, __ATOMIC_RELEASE);
    return __atomic_exchange_n(&g_caught_stale_left, n, __ATOMIC_ACQ_REL);
}
u32 caught_repicks_for_test(void) { return CAUGHT_REPICKS; }
static u32 g_caught_walks;
u32 caught_walks_for_test(void) { return __atomic_load_n(&g_caught_walks, __ATOMIC_ACQUIRE); }
static bool caught_forced_stale(const struct Proc *p) {
    if (__atomic_load_n(&g_caught_stale_proc, __ATOMIC_ACQUIRE) != p) return false;
    u32 left = __atomic_load_n(&g_caught_stale_left, __ATOMIC_ACQUIRE);
    while (left && !__atomic_compare_exchange_n(&g_caught_stale_left, &left, left - 1u, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    return left != 0;
}
#endif

// Designate `x` for `fam` under its wait_lock. The re-check there is what keeps
// a thread entering a wait that holds from being designated into it (its kind
// is published under the same lock; BUGGY_UNLOCKED_DESIGNATE). The claim needs
// the family still open and its note still queued (BUGGY_DOUBLE_DESIGNATE), and
// goes in before note_target, so a thread never holds a designation the Proc
// does not. SETTLED: the family closed or drained meanwhile; STALE: `x` stopped
// being a candidate, so pick again.
static int caught_designate(struct Proc *p, struct Thread *x, u32 fam) {
#ifdef KERNEL_TESTS
    if (caught_forced_stale(p)) return CAUGHT_STALE;
#endif
    int rc = CAUGHT_STALE;
    irq_state_t ws = spin_lock_irqsave(&x->wait_lock);
    if (caught_candidate(p, x, fam)) {
        rc = CAUGHT_SETTLED;
        u32 flags = __atomic_load_n(&p->note_caught, __ATOMIC_ACQUIRE);
        while ((flags & (fam << CAUGHT_LATCH_SHIFT)) &&
               !(flags & (fam << CAUGHT_CLAIM_SHIFT))) {
            if (__atomic_compare_exchange_n(&p->note_caught, &flags,
                                            flags | (fam << CAUGHT_CLAIM_SHIFT),
                                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_or_fetch(&x->note_target, (u16)fam, __ATOMIC_RELEASE);
                caught_rouse_locked(x);
                rc = CAUGHT_DESIGNATED;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&x->wait_lock, ws);
    return rc;
}

// Wake every thread blocked in an unwinding wait with `fam` unmasked: they race
// for the claim, and one unwinds. The fallback when the picks keep going stale.
static void caught_wake_unwinders(struct Proc *p, u32 fam) {
    ASSERT_TL_HELD(p);
    for (struct Thread *x = p->threads; x; x = x->next_in_proc) {
        irq_state_t ws = spin_lock_irqsave(&x->wait_lock);
        struct Rendez *r = x->rendez_blocked_on;
        if (caught_candidate(p, x, fam) && caught_waits(x, CAUGHT_WAIT_UNWINDS) &&
            r && r != &x->debug_rendez)
            wakeup(r);
        spin_unlock_irqrestore(&x->wait_lock, ws);
    }
}

// End whatever wait `x` is in but a debug stop, so it reads its note word again.
static void note_rouse_fatal_locked(struct Thread *x) {
    struct Rendez *r = x->rendez_blocked_on;
    if (r && r != &x->debug_rendez) wakeup(r);
    sched_kick_thread(x);
}

// A disposition just became terminate, so a direct note a peer was riding out is
// now fatal, and only that peer's own wait or tail reads its word. The caller stored
// the disposition first: a post whose hold of threads_lock comes after this one's
// reads the new disposition itself, and one before it has set the bit seen here.
void proc_note_direct_rouse(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC || p == g_kproc) return;
    struct Thread *self = current_thread();
    irq_state_t s = proc_threads_lock(p);
    for (struct Thread *x = p->threads; x; x = x->next_in_proc) {
        if (x == self || __atomic_load_n(&x->note_direct, __ATOMIC_ACQUIRE) == 0) continue;
        irq_state_t ws = spin_lock_irqsave(&x->wait_lock);
        note_rouse_fatal_locked(x);
        spin_unlock_irqrestore(&x->wait_lock, ws);
    }
    proc_threads_unlock(p, s);
}

// ARCH 7.6.4: post `name` at the one thread `tid` of `p`. The caller pins `p`
// (it is the caller's own, or g_proc_table_lock is held). A thread not yet freed
// but past THREAD_EXITING accepts the note and nothing receives it, as a dead
// child accepts one from its parent. `sender` is what a queued note records.
//
// Reading the disposition and setting the bit share one hold of threads_lock, the
// hold notes_discard_name's walk comes after its disposition store: see there.
// Rousing the target under its wait_lock pairs with the register-then-observe in
// sleep_common and tsleep_common, which read the word under that lock (I-9).
int proc_note_thread(struct Proc *p, int tid, const char *name, struct Proc *sender) {
    if (!p || p->magic != PROC_MAGIC || p == g_kproc) return -(int)T_E_SRCH;
    int bit = notes_direct_bit(name);
    if (bit < 0) return -(int)T_E_INVAL;

    irq_state_t s = proc_threads_lock(p);
    struct Thread *x = p->threads;
    while (x && x->tid != tid) x = x->next_in_proc;
    if (!x) {
        proc_threads_unlock(p, s);
        return -(int)T_E_SRCH;
    }
    bool to_queue = false, on_word = false;
    if (p->state == PROC_STATE_ALIVE && x->state != THREAD_EXITING) {
        to_queue = proc_is_self_managing_notes(p);
        if (!to_queue && !notes_direct_ignored(p, name)) {
            __atomic_or_fetch(&x->note_direct, (u16)(1u << (u32)bit), __ATOMIC_RELEASE);
            on_word = true;
            // Masked or not. The owner writes its mask with no lock and no fence, so
            // a read here can see the old mask while the owner, having unmasked,
            // reads a word without this bit, and each misses the other. The reader's
            // re-check under wait_lock is the precision: a masked sleeper parks again.
            if (x != current_thread()) {
                irq_state_t ws = spin_lock_irqsave(&x->wait_lock);
                if (notes_direct_is_fatal(p, name))
                    note_rouse_fatal_locked(x);
                else
                    caught_rouse_locked(x);
                spin_unlock_irqrestore(&x->wait_lock, ws);
            }
        }
    }
    proc_threads_unlock(p, s);
    // A taker in SYS_NOTE_WAIT blocked the family, so nothing above woke it. After the
    // bit: it hooks the queue's list before it reads the word.
    if (on_word) proc_wake_or_owe(&p->notes->owed);
    if (!to_queue) return 0;

    // A self-managing Proc reads its notes from an fd, which has no per-thread
    // reader, and runs no handler: the note joins the queue. One that means a single
    // thread's wait says nothing there, and with no handler it is ignored.
    if (bit == (int)NOTE_BIT_THREADINT) return 0;
    // An exec in between ends the marking, and the note then arms what any other would.
    int rc = notes_post(p, name, 0u, sender, false);
    if (rc == 0) {
        proc_interrupt_terminate_wake(p);
        proc_caught_note_wake(p);
    }
    return rc;
}

void proc_caught_note_walk(struct Proc *p, struct Thread *skip) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (p == g_kproc) return;            // belt: the arm never latches kproc
    irq_state_t s = proc_threads_lock(p);
    proc_caught_note_walk_locked(p, skip);
    proc_threads_unlock(p, s);
}

void proc_caught_note_walk_locked(struct Proc *p, struct Thread *skip) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (p == g_kproc) return;            // belt: the arm never latches kproc
    ASSERT_TL_HELD(p);
#ifdef KERNEL_TESTS
    __atomic_add_fetch(&g_caught_walks, 1u, __ATOMIC_RELEASE);
#endif
    if (p->state != PROC_STATE_ALIVE) return;
    if (!proc_caught_note_pending(p)) return;
    const bool     pheno  = proc_caught_note_eintr_ready(p);
    struct Thread *self   = current_thread();
    struct Thread *poster = (self && self->proc == p) ? self : NULL;

    u32 flags  = __atomic_load_n(&p->note_caught, __ATOMIC_ACQUIRE);
    u32 caught = (flags & CAUGHT_LATCH_MASK) >> CAUGHT_LATCH_SHIFT;
    u32 held   = (flags & CAUGHT_CLAIM_MASK) >> CAUGHT_CLAIM_SHIFT;

    // A claim or a designation can outlive the note it was taken for, when
    // another thread's tail delivered it, and its holder must still take the
    // family's next note. Wake a holder blocked in an unwinding wait to re-read
    // (BUGGY_NO_REKICK), and kick one that is running, as a designation is.
    if (pheno && (caught & held)) {
        for (struct Thread *x = p->threads; x; x = x->next_in_proc) {
            irq_state_t ws = spin_lock_irqsave(&x->wait_lock);
            u32 h = (u32)(__atomic_load_n(&x->note_claim, __ATOMIC_RELAXED) |
                          __atomic_load_n(&x->note_target, __ATOMIC_RELAXED));
            if ((h & caught & held) && !caught_waits(x, CAUGHT_WAIT_HOLDS))
                caught_rouse_locked(x);
            spin_unlock_irqrestore(&x->wait_lock, ws);
        }
    }

    // Every family queued and held by nobody gets one thread. A Proc no table
    // governs never unwinds a wait for a caught note, so its walk only kicks.
    // No pick means no thread can take the note soon; any thread's tail still
    // delivers it.
    u32 open = caught & ~held & NOTE_MASK_SUPPORTED;
    while (open) {
        u32 fam = open & (~open + 1u);
        open &= ~fam;
        for (u32 tries = 1; ; tries++) {
            struct Thread *x = caught_pick(p, fam, poster, skip);
            if (!x) break;
            if (!pheno) { sched_kick_thread(x); break; }
            if (caught_designate(p, x, fam) != CAUGHT_STALE) break;
            if (tries >= CAUGHT_REPICKS) { caught_wake_unwinders(p, fam); break; }
        }
    }
}

// =============================================================================
// P5-corvus-srv: per-Proc identity tag.
// =============================================================================

u64 proc_stripes(const struct Proc *p) {
    // Fail-closed: a NULL or corrupted Proc reads as `stripes` 0 — the
    // reserved sentinel that authorizes nothing. SYS_SRV_PEER reads a
    // connection peer's identity through here, so a bad pointer must
    // degrade to "no identity," never to a stale or fabricated tag.
    if (!p || p->magic != PROC_MAGIC) return 0;
    return p->stripes;
}

// proc_for_each context for proc_peer_snapshot_by_stripes and
// proc_child_snapshot_by_stripes: match an ALIVE Proc by its stripes tag and
// snapshot the fields a /srv peer query needs, of that Proc or of one child.
struct peer_snapshot_ctx {
    u64    stripes;       // IN  — the tag to match
    int    child_pid;     // IN  — 0: the matched Proc; else its child of that pid
    u64    taken;         // OUT — the stripes of the Proc the fields are of
    bool   console;       // OUT — that Proc is console-attached now
    caps_t caps;          // OUT — the matched Proc's live caps
    u32    principal_id;  // OUT — A-1a: the peer's durable identity
    u32    primary_gid;   // OUT — A-1a: the peer's primary group
    bool   renderer;      // OUT — cfg-3: matched Proc IS g_console_renderer
    bool   console_owner; // OUT — N-3a-3: matched Proc's session OWNS the console
    int    pid;           // OUT — V-4a-0b: the peer's pid (the diorama's `self`)
    bool   found;         // OUT — set once an ALIVE Proc matched
};

// PRECONDITION: g_proc_table_lock held, and `p` is ALIVE under it.
static void peer_snapshot_take(struct Proc *p, struct peer_snapshot_ctx *c) {
    // Atomic as every access to a published Proc's caps is: its writers hold
    // g_proc_table_lock, its readers in the syscall gates do not.
    c->caps         = __atomic_load_n(&p->caps, __ATOMIC_ACQUIRE);
    c->principal_id = p->principal_id;
    c->primary_gid  = p->primary_gid;
    // cfg-3: the renderer-role compare rides the SAME g_proc_table_lock
    // the claim/release/compare discipline writes the pointer under
    // (proc_for_each holds it across the walk) — a match implies a live
    // holder; compare-only, never a deref.
    c->renderer     = (g_console_renderer == p);
    // N-3a-3 (NOCTURNE.md 6.8): does the matched peer's session OWN the
    // console (the person at the keyboard)? Compare-only, under the SAME
    // g_proc_table_lock proc_for_each holds -- exactly the renderer pattern
    // and console_session_match's own discipline: read the owner's sid (0 if
    // no owner, e.g. post-SAK -> fail-closed) vs the peer's, never a deref.
    c->console_owner = console_session_match(
        g_console_owner ? g_console_owner->sid : 0u, p->sid);
    // V-4a-0b: the pid rides the SAME alive-gated snapshot as caps +
    // identity, so a dead/reaped peer fail-closes to 0 -- never a stale
    // pid a server could resolve against a REUSED table entry.
    c->pid          = p->pid;
    c->taken        = p->stripes;
    c->console      = proc_is_console_attached(p);
    c->found        = true;
}

static int peer_snapshot_cb(struct Proc *p, void *arg) {
    struct peer_snapshot_ctx *c = arg;
    if (p->state != PROC_STATE_ALIVE || p->stripes != c->stripes) return 0;
    if (c->child_pid == 0) {
        peer_snapshot_take(p, c);
        return 1;                 // first match wins — stop the walk
    }
    // Its own list, under the lock that every link and unlink of it takes:
    // a grandchild, a sibling and a child it was given away from are not in it.
    for (struct Proc *q = p->children; q; q = q->sibling) {
        if (q->pid != c->child_pid) continue;
        if (q->state == PROC_STATE_ALIVE) peer_snapshot_take(q, c);
        break;
    }
    return 1;
}

bool proc_peer_snapshot_by_stripes(u64 stripes, caps_t *caps_out,
                                   u32 *principal_out, u32 *primary_gid_out,
                                   bool *renderer_out, int *pid_out,
                                   bool *console_owner_out) {
    // 0 is the reserved fail-closed sentinel; no Proc is ever stamped 0,
    // so it can never match. Reject it before the scan. Out-params may be
    // NULL — the caller takes only what it needs.
    if (stripes == 0) return false;

    struct peer_snapshot_ctx ctx = { .stripes       = stripes,
                                     .caps          = 0,
                                     .principal_id  = PRINCIPAL_NONE,
                                     .primary_gid   = GID_NONE,
                                     .renderer      = false,
                                     .console_owner = false,
                                     .pid           = 0,
                                     .found         = false };
    // proc_for_each holds g_proc_table_lock across the whole DFS, so the
    // callback's "is this Proc ALIVE" test and its field reads are one
    // snapshot under the lock. Only VALUES escape — never the Proc pointer
    // — so a peer reaped after the scan is not a UAF.
    proc_for_each(peer_snapshot_cb, &ctx);
    if (!ctx.found) return false;
    if (caps_out)        *caps_out        = ctx.caps;
    if (principal_out)   *principal_out   = ctx.principal_id;
    if (primary_gid_out) *primary_gid_out = ctx.primary_gid;
    if (renderer_out)    *renderer_out    = ctx.renderer;
    if (pid_out)         *pid_out         = ctx.pid;
    if (console_owner_out) *console_owner_out = ctx.console_owner;
    return true;
}

bool proc_child_snapshot_by_stripes(u64 parent_stripes, int child_pid,
                                    struct proc_child_facts *out) {
    if (parent_stripes == 0 || child_pid <= 0 || !out) return false;

    struct peer_snapshot_ctx ctx = { .stripes      = parent_stripes,
                                     .child_pid    = child_pid,
                                     .principal_id = PRINCIPAL_NONE,
                                     .primary_gid  = GID_NONE,
                                     .found        = false };
    proc_for_each(peer_snapshot_cb, &ctx);
    if (!ctx.found) return false;
    out->stripes          = ctx.taken;
    out->caps             = ctx.caps;
    out->principal_id     = ctx.principal_id;
    out->primary_gid      = ctx.primary_gid;
    out->renderer         = ctx.renderer;
    out->console_owner    = ctx.console_owner;
    out->console_attached = ctx.console;
    return true;
}

// AS-2 admission identity. As with peer_snapshot_cb, no Proc pointer escapes
// the table walk. Exec swaps p->as under this same lock; an old ring cannot
// capture the successor image even though exec preserves the Proc's stripes.
bool proc_service_identity_snapshot(const struct Proc *p,
                                    struct ProcServiceIdentity *out) {
    if (!out) return false;
    *out = (struct ProcServiceIdentity){0};
    if (!p || !proc_stripes(p)) return false;
    perm_identity_from_proc(p, &out->access);
    out->stripes = proc_stripes(p);
    out->pid = p->pid;
    out->console_attached = proc_is_console_attached(p);
    out->confined = proc_confined(p);
    return true;
}

struct service_snapshot_ctx {
    u64 stripes;
    const struct AddrSpace *as;
    struct ProcServiceIdentity *out;
    bool found;
};
static int service_snapshot_cb(struct Proc *p, void *arg) {
    struct service_snapshot_ctx *c = arg;
    if (p->state != PROC_STATE_ALIVE || p->stripes != c->stripes || p->as != c->as)
        return 0;
    c->found = proc_service_identity_snapshot(p, c->out);
    return c->found ? 1 : 0;
}
bool proc_service_snapshot_by_stripes(u64 stripes, const struct AddrSpace *as,
                                      struct ProcServiceIdentity *out) {
    if (!out) return false;
    *out = (struct ProcServiceIdentity){0};
    if (!stripes || !as) return false;
    struct service_snapshot_ctx c = { stripes, as, out, false };
    proc_for_each(service_snapshot_cb, &c);
    return c.found;
}

// A-1a: proc_apply_identity — the single audited identity mutation site.
// See <thylacine/proc.h> for the full contract. Called by proc_spawn_identity
// from the spawn thunk, in the CHILD's context before userland_enter, only
// after the parent verified CAP_SET_IDENTITY + value bounds.
VISIBLE_IF_KERNEL_TESTS
void proc_apply_identity(struct Proc *p, u32 principal_id, u32 primary_gid,
                         const u32 *supp_gids, u8 supp_gid_count) {
    if (!p || p->magic != PROC_MAGIC)
        extinction("proc_apply_identity: NULL or corrupted Proc");
    if (supp_gid_count > PROC_SUPP_GIDS_MAX)
        extinction("proc_apply_identity: supp_gid_count exceeds PROC_SUPP_GIDS_MAX");
    // A-1a R1 F3: make the "single audited mutation site" contract real.
    // INVALID(0) and SYSTEM are never legitimate values to STAMP via this path
    // (the boot chain sets SYSTEM directly in proc_init; the spawn gate
    // pre-validates real ids / NONE). One reaching here means a caller bypassed
    // the gate -- a kernel-internal contract violation, like the count check.
    // (Supplementary gid VALUES remain the gate's responsibility, per the
    // header contract; this guards the primary identity scalars.)
    if (principal_id == PRINCIPAL_INVALID || principal_id == PRINCIPAL_SYSTEM)
        extinction("proc_apply_identity: principal_id is a reserved sentinel");
    if (primary_gid == GID_INVALID || primary_gid == GID_SYSTEM)
        extinction("proc_apply_identity: primary_gid is a reserved sentinel");
    p->primary_gid    = primary_gid;
    p->supp_gid_count = supp_gid_count;
    for (u8 i = 0; i < supp_gid_count; i++)
        p->supp_gids[i] = supp_gids ? supp_gids[i] : 0u;
    // Zero the tail so no stale inherited gid survives past the new count.
    for (u8 i = supp_gid_count; i < PROC_SUPP_GIDS_MAX; i++)
        p->supp_gids[i] = 0u;
    // principal_id is published LAST, with RELEASE: a reader's ACQUIRE load then
    // sees a complete record, and while the record is half-written a checker sees
    // the INHERITED principal (SYSTEM, on the login chain) rather than the new one
    // -- it fails SAFE. The seal does NOT ride this ordering. It once did, and the
    // guarantee was conditional: it held only for a reader admitted BECAUSE it saw
    // the new principal, and a spawn with no identity change publishes nothing to
    // pair with. The seal is stamped under g_proc_table_lock (proc_seal), which
    // every /proc reader holds, so it needs no ordering from this store at all.
    __atomic_store_n(&p->principal_id, principal_id, __ATOMIC_RELEASE);
}

// =============================================================================
// A-4a: the legate stamp + scope teardown (IDENTITY-DESIGN.md §9.8, I-25).
// =============================================================================

// Allocate a fresh, nonzero legate scope id. The teardown-walk match key, so
// uniqueness is load-bearing -- kernel-allocated, never caller-supplied. The
// loop skips the 0 sentinel on the (physically-unreachable) u32 wrap.
static u32 legate_scope_alloc(void) {
    u32 id;
    do {
        id = __atomic_fetch_add(&g_next_legate_scope, 1u, __ATOMIC_RELAXED) + 1u;
    } while (id == 0u);
    return id;
}

int proc_become_legate_locked(struct Proc *p, u64 caps_to_or, u32 session_id,
                              u64 valid_until, u32 legate_flags) {
    if (!p || p->magic != PROC_MAGIC)
        extinction("proc_become_legate: NULL or corrupted Proc");
    if ((legate_flags & ~LEGATE_FLAGS_VALID) != 0u) return -1;   // fail closed

    // The precursor gate. The capability-cover rule asks whether a debugger may
    // drive this Proc; it says nothing about a Proc that ALREADY WAS driven, and
    // the two are different questions with the same answer only if authority
    // never moves afterwards. It does move, here. So an image that has been under
    // debug control -- or that is shared, and therefore still reachable by
    // whoever maps it -- cannot be the one that gains caps. Refusing costs a
    // legitimately-debugged Proc its ability to elevate, which is exactly the
    // promise: debug it or elevate it, not both.
    if (!proc_elevation_allowed_locked(p)) return -1;

    // IM-2 (imperium.tla RedeemFurther; IMPERIUM-DESIGN.md 11.4 G6): ONE scope
    // per Proc, set once. A Proc already in a scope keeps its tag, its root
    // status, its flowing set and its propagating property -- the further
    // redeem adds caps to THIS Proc only. Pre-IM-2 this function always
    // allocated, and a member's later redeem (CAP_JIT under imperium) walked
    // it out of the imperium teardown: the A-4a F2 re-tag, now the
    // privilege escape imperium_buggy_retag.cfg prints. A PROPAGATING further
    // redeem is refused: propagating never nests (abdicate first) -- the
    // scope's traits are fixed at the join (ScopeTraitsSetOnce). The caller
    // holds g_proc_table_lock, so this decision cannot race a peer thread's
    // redeem on the same Proc.
    u32 have = __atomic_load_n(&p->legate_scope_id, __ATOMIC_ACQUIRE);
    if (have != 0u) {
        if (legate_flags & LEGATE_FLAG_PROPAGATING) return -1;
        __atomic_fetch_or(&p->caps, caps_to_or, __ATOMIC_ACQ_REL);
        // The EARLIER nonzero deadline wins: a scope that carries any expired
        // deadline tears down (every member checks its own copy at its EL0
        // tail and sweeps the whole scope), so shortening is the conservative
        // direction and lengthening is never admitted. Atomic store: a peer
        // thread's rfork may be copying the deadline right now.
        u64 cur = __atomic_load_n(&p->legate_valid_until, __ATOMIC_RELAXED);
        if (valid_until != 0u && (cur == 0u || valid_until < cur))
            __atomic_store_n(&p->legate_valid_until, valid_until, __ATOMIC_RELAXED);
        return 0;
    }

    u32 scope = legate_scope_alloc();

    // OR the (already self-restricted) cleared caps atomically -- a sibling
    // thread of this Proc may read p->caps concurrently in a syscall cap-check
    // (multi-thread Procs exist since P6).
    __atomic_fetch_or(&p->caps, caps_to_or, __ATOMIC_ACQ_REL);

    // Durable principal_id is UNCHANGED (scripture §3.1). Record the scope
    // context. session_id + valid_until + the IM-2 pair (legate_caps: the set
    // that FLOWS at rfork; legate_flags: the scope's propagating property) are
    // written before scope_id so a reader that ACQUIRE-loads a nonzero scope_id
    // via the RELEASE store below also observes them whole -- rfork_internal
    // is that reader, from a peer thread of this Proc, and a torn block there
    // would be a child with the tag but not the flowing set (or the reverse).
    p->legate_session_id  = session_id;
    __atomic_store_n(&p->legate_valid_until, valid_until, __ATOMIC_RELAXED);
    p->legate_caps        = caps_to_or;
    p->legate_flags       = legate_flags;
    __atomic_store_n(&p->legate_scope_id, scope, __ATOMIC_RELEASE);

    // Mark the ROOT. One-way; NEVER inherited by rfork (the publication copies
    // only the debug taint, never this), so an rfork child is a scope MEMBER
    // (carries scope_id, not the flag), never a second root. RELEASE pairs with the ACQUIRE read in exits().
    __atomic_fetch_or(&p->proc_flags, PROC_FLAG_LEGATE_ROOT, __ATOMIC_RELEASE);
    return 0;
}

#ifdef KERNEL_TESTS
// For callers that do NOT already hold g_proc_table_lock. The clearance redeem
// is not one of them: it calls the _locked form above.
int proc_become_legate(struct Proc *p, u64 caps_to_or, u32 session_id,
                       u64 valid_until, u32 legate_flags) {
    irq_state_t s = proc_table_lock_acquire();
    int rc = proc_become_legate_locked(p, caps_to_or, session_id, valid_until,
                                       legate_flags);
    proc_table_lock_release(s);
    return rc;
}
#endif // KERNEL_TESTS

// Teardown walk context + callback. The callback group-terminates every Proc
// carrying `scope_id` except `except` (the legate root on its own exit, which
// exits via the normal path) and kproc. Returns 0 always so proc_for_each /
// proc_for_each_walk visits the ENTIRE table.
//
// Member teardown is LOAD-BEARING for privilege since IM-2 (IMPERIUM-DESIGN.md
// 11.4; specs/imperium.tla): under a PROPAGATING scope the members ARE
// elevated (rfork_internal's carve lets the root's legate_caps through), so
// I-25's "no elevated Proc outlives the scope" rests on this sweep reaching
// every member, not on the root alone. The root dies on its own exit (trigger
// 1: proc_become_zombie_locked, under g_proc_table_lock, one hold with the
// walk) or any member self-terminates the whole scope on valid_until expiry
// (trigger 2, except=NULL to include self). The walk is BY TAG over the whole
// table, so a member forked while the root was merely flagged (not yet ZOMBIE)
// is found here too. The one member the walk cannot see -- a child whose tag
// was copied before the walk and whose link came after -- is the straggler
// rfork_internal closes by re-checking its parent's group_exit_msg under this
// same lock at the link: the walk marked that parent, so the child is never
// published (imperium_buggy_straggler.cfg is the four-step escape without it).
struct legate_teardown_ctx {
    u32          scope_id;
    struct Proc *except;
};

static int legate_teardown_cb(struct Proc *m, void *arg) {
    struct legate_teardown_ctx *ctx = arg;
    if (ctx->scope_id == 0u)  return 0;   // never tear down the 0 (not-a-legate) scope
    if (m == ctx->except)     return 0;
    if (m == g_kproc)         return 0;
    if (m->legate_scope_id != 0u && m->legate_scope_id == ctx->scope_id)
        proc_group_terminate(m, NOTE_SIG_KILL, "legate scope ended");
    return 0;   // visit every Proc
}

// proc_legate_teardown_if_root -- if `p` is a legate ROOT, group-terminate every
// OTHER Proc carrying its legate_scope_id (the scripture-mandated subtree sweep,
// I-25). Called from proc_become_zombie_locked -- the SINGLE chokepoint every
// LIVE Proc's ZOMBIE transition passes through (exits() AND thread_exit_self) --
// so the sweep fires on EVERY root death path: a clean exit AND a kill /
// group-terminate / SYS_EXIT_GROUP death (A-4a audit F1; the path A-4b's CAP_KILL
// drives). `except = p`: the root dies via the surrounding zombie transition. A
// non-root Proc (a scope MEMBER -- scope_id set, no ROOT flag) is a no-op: only
// the root sweeps its scope, so a member's own death never tears down the group.
// PRECONDITION: caller holds g_proc_table_lock (uses the LOCKED proc_for_each_walk;
// proc_for_each would re-take it -> deadlock). The flag read pairs (ACQUIRE) with
// proc_become_legate's RELEASE store; legate_scope_id is its coherent companion.
VISIBLE_IF_KERNEL_TESTS
void proc_legate_teardown_if_root(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (!(__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_LEGATE_ROOT))
        return;
    struct legate_teardown_ctx tctx = { .scope_id = p->legate_scope_id, .except = p };
    proc_for_each_walk(g_kproc, legate_teardown_cb, &tctx);
}

// arm-6 (IDENTITY-DESIGN §9.9.1): the session-leader-exit HANGUP -- the exact
// structural sibling of proc_legate_teardown_if_root. If `p` leads its own
// session (sid == pid) armed with PROC_FLAG_SESSION_HANGUP (set from
// SPAWN_PERM_SESSION_HANGUP on the login shell), group-terminate every OTHER
// ALIVE Proc that shares its sid or was started in its login session (login_sid,
// which a setsid does not change). This is a kernel-driven session-LIFECYCLE
// termination (like the legate teardown / orphan rule / #811 cascade), NOT a
// userspace cross-Proc kill -- so it is NOT I-26-gated (login lacks CAP_KILL by
// design; the kernel does the hangup). It implements A-5 decision (3)'s "no
// orphaned session Proc": logout reclaims the user's session so its per-user
// encrypted-home mount is released for the in-session process tree (with Part D,
// each terminated member releases its mount ref at its own exit). A program that
// had left the session and lived on would hold the home, so that no login came any
// more, and the console, where it could read what the next person types at the
// login. `except = p`: the leader
// dies via the surrounding
// zombie transition. A non-armed Proc, or an armed non-leader (a setsid that
// somehow did not take), is a no-op. PRECONDITION: caller holds
// g_proc_table_lock (the LOCKED proc_for_each_walk; proc_group_terminate is a
// held-lock callee, exactly as legate_teardown_cb calls it).
struct session_hangup_ctx {
    u32          sid;
    struct Proc *except;
};

static int session_hangup_cb(struct Proc *m, void *arg) {
    struct session_hangup_ctx *ctx = arg;
    if (m == ctx->except)  return 0;
    if (m == g_kproc)      return 0;
    // ISOLATION DEPENDENCY (arm-6 F1), of login_sid as of sid: sid == leader-pid identifies EXACTLY the
    // leader's genuine fork-descendants ONLY because pids never recycle
    // (the id space is strictly monotonic and ends at PROC_ID_LAST, where
    // proc_alloc refuses, rather than wrapping; an exec moves a pid between
    // threads of one Proc, never to another). A member's sid is set only to its own pid (setsid)
    // or inherited from its parent (rfork), so the value leader-pid propagates
    // solely down the leader's subtree. If pid recycling is ever introduced (a
    // free-list / a wrap), a stale sid on an orphaned member of a DEFUNCT
    // same-numbered session could alias here -> a cross-session termination.
    // Unlike the legate teardown this mirrors (which keys on a dedicated
    // non-reusable legate_scope_id), this path leans on the pid property.
    if (m->state == PROC_STATE_ALIVE && (m->sid == ctx->sid || m->login_sid == ctx->sid))
        proc_group_terminate(m, NOTE_SIG_HUP, "session leader exit");
    return 0;   // visit every Proc
}

// arm-6 (IDENTITY-DESIGN §9.9.1) -- if `p` leads its own session (sid == pid)
// armed with PROC_FLAG_SESSION_HANGUP, group-terminate every OTHER ALIVE Proc
// sharing its sid or started in its login session. The session-lifecycle sibling of the legate teardown above
// (same chokepoint, same held-lock contract, NOT I-26-gated). A non-armed Proc
// or an armed non-leader is a no-op. PRECONDITION: caller holds g_proc_table_lock.
static void proc_session_hangup_if_leader(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (!(__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_SESSION_HANGUP))
        return;
    if ((u32)p->sid != (u32)p->pid) return;   // armed but not a leader -> inert (defensive)
    struct session_hangup_ctx sctx = { .sid = (u32)p->sid, .except = p };
    proc_for_each_walk(g_kproc, session_hangup_cb, &sctx);
}

// A login: a holder of the session factory's role. joey holds the role too, to
// confer it, and is everybody's parent of last resort, so its children say
// nothing. Caller holds g_proc_table_lock.
static bool proc_is_login_locked(const struct Proc *p) {
    return p && p != g_init_proc && proc_may_create_srv_registry(p);
}

// Under the lock of the closing walk, so a child is refused here or found there. The
// mark is asked of the parent now, while it is the one that spawned.
bool proc_spawn_identity(struct Proc *p, u32 principal_id, u32 primary_gid,
                         const u32 *supp_gids, u8 supp_gid_count) {
    irq_state_t s = proc_table_lock_acquire();
    bool open = g_sessions_end == SESSIONS_OPEN;
    if (open) {
        u32 born = __atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) &
            (PROC_FLAG_MAY_POST_SERVICE | PROC_FLAG_SESSION_HANGUP);
        if (born == PROC_FLAG_MAY_POST_SERVICE && proc_is_login_locked(p->parent))
            __atomic_or_fetch(&p->proc_flags, PROC_FLAG_HOME_SERVER, __ATOMIC_RELAXED);
        proc_apply_identity(p, principal_id, primary_gid, supp_gids, supp_gid_count);
    }
    proc_table_lock_release(s);
    return open;
}

// Whom sessions_close_cb never ends, whatever it leads: no login started it, and it is the
// system's. The home's servers, which are spared, are a user's and no answer here.
bool proc_outlives_sessions(const struct Proc *p) {
    return p && __atomic_load_n(&p->login_sid, __ATOMIC_RELAXED) == 0u &&
           __atomic_load_n(&p->principal_id, __ATOMIC_ACQUIRE) == PRINCIPAL_SYSTEM;
}

// `arg`: whether the machine was closing already. Then a program that stands in its last
// close, for a server that is itself perhaps, is not waited for any longer (ARCH 7.9.1
// part B).
static int sessions_close_cb(struct Proc *m, void *arg) {
    if (m == g_kproc || m->state != PROC_STATE_ALIVE) return 0;
    u32 flags = __atomic_load_n(&m->proc_flags, __ATOMIC_ACQUIRE);
    bool leads = m->sid == (u32)m->pid && (flags & PROC_FLAG_SESSION_HANGUP);
    if (!leads) {
        if (__atomic_load_n(&m->principal_id, __ATOMIC_ACQUIRE) == PRINCIPAL_SYSTEM) return 0;
        if (flags & PROC_FLAG_HOME_SERVER) return 0;
    }
    if (*(const bool *)arg) proc_group_kill(m);
    else                    proc_group_terminate(m, NOTE_SIG_HUP, "shutdown");
    return 0;
}

// One that was ended and is alive may still have a file to close, and not only in a home
// that its login waits for.
static int sessions_count_cb(struct Proc *m, void *arg) {
    if (m->state != PROC_STATE_ALIVE) return 0;
    bool left = __atomic_load_n(&m->group_exit_msg, __ATOMIC_ACQUIRE) != NULL;
    if (proc_is_login_locked(m)) left |= m->children != NULL;
    else if (__atomic_load_n(&m->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_HOME_SERVER)
        left |= !proc_is_login_locked(m->parent);
    if (left) (*(u32 *)arg)++;
    return 0;
}

// docs/POWER-DESIGN.md section 4. One hold of the lock covers the state and the
// walk. A child being forked meanwhile is no gap: rfork_internal links it under
// this lock and refuses a parent that is ending. Like the hangup above this is
// the kernel ending sessions, not a kill by the caller, so I-26 is not asked;
// the caller has shown CAP_POWER or CAP_HOSTOWNER (power_write).
void proc_sessions_close(enum sessions_end end) {
    if (end != SESSIONS_END_OFF && end != SESSIONS_END_REBOOT)
        extinction("proc_sessions_close: no such end");
    irq_state_t s = proc_table_lock_acquire();
    bool again = g_sessions_end != SESSIONS_OPEN;
    if (!again) __atomic_store_n(&g_sessions_end, end, __ATOMIC_RELEASE);
    proc_for_each_walk(g_kproc, sessions_close_cb, &again);
    proc_table_lock_release(s);
}

enum sessions_end proc_sessions_end(void) {
    return __atomic_load_n(&g_sessions_end, __ATOMIC_ACQUIRE);
}

u32 proc_sessions_left(void) {
    u32 n = 0;
    irq_state_t s = proc_table_lock_acquire();
    proc_for_each_walk(g_kproc, sessions_count_cb, &n);
    proc_table_lock_release(s);
    return n;
}

#ifdef KERNEL_TESTS
void proc_sessions_reopen_for_test(void) {
    __atomic_store_n(&g_sessions_end, SESSIONS_OPEN, __ATOMIC_RELEASE);
}
#endif

// P6-pouch-threads (sub-chunk 9a) audit F1 close: cross-module
// acquire/release for g_proc_table_lock. thread.c's thread_link_into_proc
// / thread_unlink_from_proc need to serialize with proc_count_live_peers_-
// locked's walk; the lock is `static` here so we expose helpers rather
// than the symbol.
irq_state_t proc_table_lock_acquire(void) {
    irq_state_t s = spin_lock_irqsave(&g_proc_table_lock);
    __atomic_store_n(&g_proc_table_holder, current_thread(), __ATOMIC_RELAXED);
    return s;
}

// specs/poll_owed.tla Release: each walk this hold owed begins here, under
// the lock -- a bookmark at the head of its list, pinning the list's Proc --
// and finishes after the drop, IRQs on and preemptible. Then the lock is
// retaken for the next. Only this thread's own walks: another holder's events
// chain on that holder.
void proc_table_lock_release(irq_state_t s) {
    struct Thread *t = current_thread();
    if (__atomic_load_n(&g_proc_table_holder, __ATOMIC_RELAXED) != t)
        extinction("proc_table_lock_release by a thread that did not take it through proc_table_lock_acquire");
    if (t) {
        struct poll_waiter mark;
        struct poll_waiter_list *l;
        while ((l = poll_owed_begin(&t->table_owed, &mark)) != NULL) {
            __atomic_store_n(&g_proc_table_holder, NULL, __ATOMIC_RELAXED);
            spin_unlock_irqrestore(&g_proc_table_lock, s);
            poll_waiter_list_wake_from(l, &mark);
            s = spin_lock_irqsave(&g_proc_table_lock);
            __atomic_store_n(&g_proc_table_holder, t, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&g_proc_table_holder, NULL, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&g_proc_table_lock, s);
}

void proc_wake_or_owe(struct poll_owed *o) {
    struct Thread *t = current_thread();
    if (t && __atomic_load_n(&g_proc_table_holder, __ATOMIC_RELAXED) == t)
        poll_owe(&t->table_owed, o);
    else
        poll_waiter_list_wake(o->list);
}

#ifdef KERNEL_TESTS
bool proc_table_held_for_test(void) {
    struct Thread *t = current_thread();
    return t && __atomic_load_n(&g_proc_table_holder, __ATOMIC_RELAXED) == t;
}
#endif

#ifdef KERNEL_TESTS
// The one-threads_lock-per-CPU rule (ARCH 7.3.1), made checkable: the slot names
// the Proc whose lock this CPU holds. Only the holding CPU touches its slot, and
// only with IRQs masked, so the CPU cannot change under it.
static const struct Proc *g_tl_held[DTB_MAX_CPUS];

static unsigned tl_cpu(void) {
    unsigned c = smp_cpu_idx_self();
    if (c >= DTB_MAX_CPUS) extinction("threads_lock: cpu index out of range");
    return c;
}

// Stable after the unmask: a holder runs IRQ-masked, so if this thread holds no
// thread lock, no holder can be on the CPU it reads.
static const struct Proc *tl_held_here(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    const struct Proc *h = g_tl_held[tl_cpu()];
    spin_unlock_irqrestore(NULL, s);
    return h;
}

void proc_threads_assert_held(const struct Proc *p, const char *who) {
    (void)who;
    if (tl_held_here() != p)
        extinction("threads_lock: a _locked thread-list walker without its Proc's lock");
}

const struct Proc *proc_threads_held_here_for_test(void) {
    return tl_held_here();
}
#endif

irq_state_t proc_threads_lock(struct Proc *p) {
    // IRQs first: the held-slot check below must run on the CPU that takes the
    // lock, and a second acquire of the same Proc's lock would spin forever
    // before any check after it could fire.
    irq_state_t s = spin_lock_irqsave(NULL);
#ifdef KERNEL_TESTS
    unsigned c = tl_cpu();
    if (g_tl_held[c])
        extinction("threads_lock: a second Proc's thread lock on one CPU");
    g_tl_held[c] = p;
#endif
    spin_lock(&p->threads_lock);
    return s;
}

void proc_threads_unlock(struct Proc *p, irq_state_t s) {
#ifdef KERNEL_TESTS
    unsigned c = tl_cpu();
    if (g_tl_held[c] != p)
        extinction("threads_lock: released by a CPU that does not hold it");
    g_tl_held[c] = NULL;
#endif
    spin_unlock_irqrestore(&p->threads_lock, s);
}

// P6-pouch-threads (sub-chunk 9): the clear-child-tid handoff shared by
// exits() and thread_exit_self(). On thread exit, if this Thread has a
// non-zero `clear_child_tid` (set via SYS_SET_TID_ADDRESS), atomically
// zero *clear_child_tid + torpor_wake(UINT32_MAX) on the same VA so a
// joiner blocked in torpor_wait observes the death. Best-effort — an
// unmapped tidptr silently skips the wake without extinction.
//
// The store-then-wake order matters: the joiner's torpor_wait re-checks
// the user word inside its bucket's lock; the lock acquire pairs with this
// store's preceding lock-release sequence (the producer side of the
// Linux-futex discipline). Same as torpor's standard producer pattern.
static void thread_clear_child_tid_handoff(struct Thread *t, struct Proc *p) {
    u64 tidptr = t->clear_child_tid;
    if (tidptr == 0) return;
    // F7 audit close: defensive re-validation of alignment. tidptr was
    // validated at SYS_SET_TID_ADDRESS time (alignment + bound), but a
    // future cross-thread setter (none today — see the clear_child_tid
    // field comment in thread.h, F10 audit close) could violate the
    // alignment invariant. An unaligned STR alignment-faults to the
    // dispatcher; the fault-fixup table catches only translation /
    // permission fault classes, NOT EC_DATA_ABORT_ALIGN — so unguarded,
    // an unaligned tidptr would extinct the kernel. The check is cheap
    // forward-defense.
    if (tidptr & 0x3u) return;
    // Defensive: tidptr was validated at SYS_SET_TID_ADDRESS time
    // (alignment + bound), so this store should succeed. If userspace
    // munmap'd the page in between, uaccess_store_u32 returns -1; we
    // skip the wake (no waiter could be blocked on a torn-down page
    // sanely) and consider it a userspace bug, not ours.
    if (uaccess_store_u32(tidptr, 0u) != 0) return;
    (void)sys_torpor_wake_for_proc(p, tidptr, (u32)~0u);
}

// PTY-1f: the death-side orphan-rule hook (defined with the job-stop
// machinery below; forward-declared because the ZOMBIE chokepoint precedes
// it in the file).
static void proc_orphan_rule_locked(struct Proc *dying);

// The parent's side of p's exit (proc.h). Everything here runs UNDER
// g_proc_table_lock, which keeps the parent alive through it.
VISIBLE_IF_KERNEL_TESTS
void proc_exit_notify_parent_locked(struct Proc *p) {
    struct Proc *par = p->parent;
    if (!par) return;
    // #344 multi-waiter: every Thread of the parent waiting in wait_pid_for
    // is woken to re-scan, by the walk this hold owes (proc_wake_or_owe).
    proc_wake_or_owe(&par->child_owed);
    // P6-pouch-signals-impl (sub-chunk 13a): the synthetic `child_exit` note.
    // notes_post takes the queue lock + the poll_list.lock + (after dropping
    // the queue lock) the queue's Rendez lock -- all compose with
    // proc_table_lock (no path takes those then proc_table_lock).
    // synthetic=true enables coalesce-on-full so the post is contractually
    // infallible (a queue-full parent may lose precise (pid, status) tuples
    // but will still observe "a child exited"; wait_pid re-discovers any
    // losses by walking p->children).
    notes_post_child_exit(par, p->pid, p->exit_status);
    // ARCH 8.8.3: notes_post leaves the caught-note wake to its poster. A
    // parent that catches child_exit (a SIGCHLD handler, a notes fd) and is
    // already asleep in an interruptible wait -- a socket read -- must be woken
    // to take it, or it sleeps on until something unrelated wakes it. No
    // terminate wake: child_exit's default is ignore, which never arms it.
    proc_caught_note_wake(par);
}

static void proc_launcher_rule_locked(struct Proc *p);

// Internal: common Proc-ZOMBIE transition body shared by exits() and
// thread_exit_self(). MUST be called UNDER g_proc_table_lock. The Proc
// must be ALIVE; transitions to ZOMBIE, captures exit_msg/exit_status,
// re-parents orphan children, notifies the parent
// (proc_exit_notify_parent_locked).
//
// status: 0 = clean exit ("ok"); non-zero = error.
// sig:    the POSIX signal a death by note records (0 for an exit); see
//         Proc.term_sig.
// msg:    captured by reference; caller-owned (typically a string
//         literal). NULL becomes "ok".
static void proc_become_zombie_locked(struct Proc *p, int status, int sig,
                                      const char *msg, struct pts_wakes *wakes) {
    if (p->as) extinction("proc_become_zombie_locked: the last thread left the Proc its space");
    pts_interaction_invalidate_locked(p, true, wakes);

    // A-4a (I-25): if p is a legate ROOT, tear down its scope as it dies. Placed
    // at this chokepoint (not in exits() alone) so the sweep fires on EVERY death
    // path -- a clean exit AND a kill / group-terminate (the path A-4b's CAP_KILL
    // drives, and the multi-thread-root SYS_EXIT_GROUP path). A-4a audit F1.
    proc_legate_teardown_if_root(p);

    // arm-6 (I-24/IDENTITY-DESIGN §9.9.1): if p is a hangup-armed session
    // leader, terminate the rest of its session -- the legate-teardown sibling
    // at the same chokepoint, so logout reclaims the user's session (no
    // orphaned Proc keeps the per-user encrypted home mounted). Same held-lock
    // contract as the legate teardown above.
    proc_session_hangup_if_leader(p);

    // A-4c-1: if p is the kernel console owner, clear the owner pointer so it
    // never dangles to a zombie/freed Proc. Same chokepoint discipline as the
    // legate teardown above -- fires on every death path. (caller holds
    // g_proc_table_lock, which proc_set_console_owner / proc_console_post_-
    // interrupt also take, so the clear is race-free w.r.t. those readers.)
    if (g_console_owner == p) {
        g_console_owner = NULL;
    }
    // IM-1: the saved pre-SAK owner dying leaves nothing to restore. Before
    // the trusted block below so a dying Proc is never the one handed back.
    if (g_console_owner_pre_sak == p) {
        g_console_owner_pre_sak = NULL;
    }
    // A-4c-2: likewise clear the trusted login authority (corvus) on its death,
    // so a SAK fired after it exits falls back to revoke-only rather than
    // re-granting the console to a freed Proc. IM-1: an episode the dying
    // authority left open ends here, fail-safe -- the untrusted world
    // unfreezes, and no secret is in flight because its only reader is dead
    // -- and the ARM dies with its holder. cons's leaf lock nests under
    // g_proc_table_lock (a new edge, no reverse: cons queries the table only
    // with its own lock released); the parked-waiter wakes are the
    // child_waiters precedent below.
    // The compositor is an untrusted client: losing it mid-episode fails the
    // episode, losing it in NORMAL fails nothing and frees the slot.
    if (g_seat.client == p) {
        if (g_seat.phase != SEAT_NORMAL) proc_seat_fail_locked();
        g_seat.client = NULL;
        seat_moved_locked();
    }
    // The service is the seat's only owner, and nothing replaces it: warden
    // leaves a persistent service unsupervised once it is READY. A seat left
    // FAILED could never be restored, and it would refuse the serial BREAK for
    // the boot. So its death fails the seat (cancelling the grant, scrubbing
    // the secrets, closing the episode the seat opened) and then ends it as
    // RESTORED from FAILED does, releasing nothing. A seat with no service
    // routes no input and no frame, so NORMAL lends the client nothing.
    if (g_seat.service == p) {
        proc_seat_fail_locked();
        g_seat.service = NULL;
        g_seat.phase = SEAT_NORMAL;
        seat_retire_generation_locked();
        seat_zero(g_seat.held, sizeof(g_seat.held));
        g_seat.masked_len = 0;
    }
    if (g_console_trusted_proc == p && g_seat.phase != SEAT_NORMAL)
        proc_seat_fail_locked();
    if (g_console_trusted_proc == p) {
        g_console_trusted_proc = NULL;
        cons_episode_disarm();
        if (cons_episode_abandon()) proc_console_owner_restore_locked();
    }
    // G-4: clear the bound console renderer (Aurora) on its death -- the same
    // never-dangle chokepoint. The renderer's drain fid disarms via its own
    // handle close (#926/#68 close-at-exit -> devdev close hook); this clear
    // only frees the ROLE so a future respawn can re-claim it.
    if (g_console_renderer == p) {
        g_console_renderer = NULL;
    }

    // 2B-F3: clear init on its own death, BEFORE the reparent below --
    // same never-dangle chokepoint discipline as the console clears, and
    // the ordering makes a dying init's own children fall back to kproc
    // (a self-adopt here would loop the reparent forever). Not a v1.0
    // success path (init never exits; a failed init extincts the boot in
    // joey_run), but the death path must be sound regardless.
    if (g_init_proc == p) {
        __atomic_store_n(&g_init_proc, NULL, __ATOMIC_RELEASE);
    }

    // PTY-1f (POSIX 2.4.3, the orphan rule): a death can newly-orphan a
    // process group it anchored (its children's groups; its own). A
    // newly-orphaned group with job-stopped members gets tty:hup then
    // tty:cont per member -- no stopped job strands when its shell dies
    // (the F8 residual's load-bearing leg). MUST run BEFORE the reparent
    // (the children list is consumed there); `p` is excluded from every
    // membership/anchor walk as already-dead, so evaluating pre-flip is
    // exactly "the world once p is gone".
    proc_orphan_rule_locked(p);

    // The children that end with their launcher. One still held (DEBUG-FS-DESIGN 5f)
    // has no one left who asked for the hold, and would park under its adopter forever.
    // A confined one was given what it may do by the Proc that is gone, and nobody else
    // is left to end it. Before the reparent, for the same reason as the rule above: the
    // children list is consumed there.
    proc_launcher_rule_locked(p);

    if (p->children) {
        proc_reparent_children(p);
    }
    p->exit_msg    = msg ? msg : "ok";
    p->exit_status = status;
    p->term_sig    = (u8)sig;
    p->state       = PROC_STATE_ZOMBIE;
    proc_exit_notify_parent_locked(p);
}

// #926 (U-6f command-substitution prerequisite): close + free a SINGLE-thread
// Proc's handle table at process exit, NOT deferred to reap. A process's
// inherited file descriptors -- pipe write ends, sockets, /srv connections --
// thus close when the PROCESS terminates, which is the correct Unix / Plan 9
// semantics: a peer reading the dying process's pipe sees EOF immediately,
// instead of blocking until the (possibly much later) parent wait_pid reaps
// it. Before this, a shell draining `$(cmd)`'s stdout to EOF would hang --
// the child's pipe write end stayed open in the zombie until reap, so
// write_eof was never delivered (kernel/pipe.c).
//
// CALLED FROM two places, both BEFORE the ZOMBIE transition and both gated
// on live_threads == 1 under p->threads_lock (round-2 F2 retired the old
// thread_count==1 gate -- thread_count counts unreaped EXITING peers):
//   (1) exits() (the voluntary-exit last live thread -- single-thread
//       Procs AND joined-then-exits native multi-thread Procs);
//   (2) thread_exit_self(), by the LAST live Thread out of a group
//       terminate (#68 -- multi-thread exit_group and the killed paths).
// Three properties make these the sound places:
//   - t is still RUNNING (EXITING not yet set), so a sleep-capable close
//     hook (a 9P clunk's Tclunk/Rclunk wait, srvconn teardown) is LEGAL --
//     sleeping while EXITING trips sched()'s "current is not RUNNING"
//     assertion. (Site (2) additionally sets t->exit_close_active so
//     thread_die_pending() reads false for the closer: group_exit_msg is
//     set on every SYS_EXIT_GROUP, and without the flag the write-behind
//     flush + Tclunk sends would short-circuit -- the #68 F1 data-loss/
//     fid-leak class. See the thread_exit_self call site.)
//   - p is still ALIVE (not yet ZOMBIE), so wait_pid cannot reap it -- there
//     is no risk that the reaper thread_free's this Thread while it sleeps
//     mid-close (a UAF). The reaper only ever touches ZOMBIE Procs.
//   - The table has exactly ONE potential toucher: at site (1)
//     thread_count == 1 (no peers exist); at site (2) every peer has
//     committed THREAD_EXITING under p->threads_lock, and an EXITING
//     peer's remaining execution (clear-child-tid handoff + sched()) never
//     touches the handle table, while no new peer can appear (spawning
//     requires a RUNNING thread in this Proc and the closer is the only
//     one).
//
// ORDERING vs the space's vma_drain (right after this, when the last thread out
// leaves the space: proc_leave_space_at_exit): SAFE by the #847
// per-Burrow dual refcount -- a Burrow frees only when BOTH handle_count==0
// AND mapping_count==0, so dropping handle_count here while a VMA still maps
// it (mapping_count>0) does not free it; the drain drops the last
// mapping ref and frees. The handle-before-notes order (devnotes_close
// before notes_queue_free) is preserved: this close happens-before
// proc_free's notes_queue_free (exit precedes reap).
//
// IDEMPOTENT: a Proc that does NOT pass through here (a direct
// `state=ZOMBIE; proc_free()` orphan/rollback path) keeps p->handles set and
// proc_free's handle_table_free closes it; this path NULLs p->handles so
// proc_free's handle_table_free(NULL) no-ops. No double-free either way.
static void proc_close_handles_at_exit(struct Proc *p) {
    if (!p) return;
    if (p->handles) {
        // #68 F1 (round-2): the whole close runs under exit_close_active so
        // thread_die_pending() reads false for the closer at BOTH call sites.
        // exits()'s site is reachable with the LS-5 interrupt-terminate latch
        // DELIBERATELY still armed (the default-terminate path leaves the
        // note queued -- notes.c), and thread_exit_self's site always has
        // group_exit_msg set (every SYS_EXIT_GROUP) -- either would
        // short-circuit the dev9p write-behind close-flush (silent data
        // loss) and the close-time Tclunk (a server-side fid leak per fd).
        // The closer is always current_thread() (both sites are the dying
        // thread's own straight-line code); the flag is cleared before
        // return on the same line-of-control, so it cannot leak. A kill
        // that finds this Proc already terminating lifts the hold
        // (proc_group_kill): the close's waits then unwind as a death, and
        // what it cannot finish goes to the closer (ARCH 7.9.1 parts B, C).
        // PROC_FLAG_EXIT_CLOSING is how a kill finds an exits() close, which
        // set no group_exit_msg, terminating; exits() publishes it first,
        // under g_proc_table_lock, so no kill falls between its commitment
        // and this line.
        struct Thread *closer = current_thread();
        __atomic_or_fetch(&p->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
        closer->exit_close_active = true;
        // As long as what the Proc holds, and a thread that dies on its way back to EL0
        // comes here with interrupts masked. Its mounts below, too.
        const struct sched_body step = sched_body_begin();
        // RW-7 R3-F1: stop this Proc's virtio devices before its fds (and the
        // KObj_DMA pages they hold) close -- the at-exit leg of the
        // device-death quiesce. proc_free covers the orphan/rollback paths.
        proc_quiesce_owned_devices(p);
        handle_table_free(p->handles);
        p->handles = NULL;
        // The Linux socket rows go with the fds they describe, and with them the
        // Spoors the rows hold (NP-5's readiness cache, the ctl identity): each
        // holds a netd fid, which a zombie must not pin until its parent reaps
        // it -- the reason the handle table itself closes here. Inside exit_close_active for the same
        // close-time Tclunk. NULL-safe (a native Proc has no table).
        viv_socktab_reset(__atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE));
        sched_body_end(step);
        closer->exit_close_active = false;
    }
}

#ifdef KERNEL_TESTS
// Test hook: the at-exit close, driven on a Proc a test built and never ran. The closer
// flag lands on the calling test thread and is cleared before return, as at a
// real exit.
void proc_close_handles_at_exit_for_test(struct Proc *p) {
    proc_close_handles_at_exit(p);
}
#endif

// The window between a last thread's commit to exit and its final close: a
// kill landing there must find the close marked (ARCH 7.9.1 part B). A test
// runs a function there, on the exiting thread that set it (NULL clears it).
// Compiled out of production.
#ifdef KERNEL_TESTS
static void (*g_exit_close_test_window)(void);
static struct Thread *g_exit_close_test_owner;

void proc_exit_close_test_set_window_hook(void (*fn)(void)) {
    __atomic_store_n(&g_exit_close_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_exit_close_test_window, fn, __ATOMIC_RELEASE);
}

static inline void exit_close_test_window(void) {
    void (*fn)(void) = __atomic_load_n(&g_exit_close_test_window, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_exit_close_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn();
}
#else
static inline void exit_close_test_window(void) {}
#endif

// The exiting tail: after a thread's commit to THREAD_EXITING, before its last
// switch-out. A test runs a function there, on the exiting thread that set it
// (NULL clears it). Compiled out of production.
#ifdef KERNEL_TESTS
static void (*g_exit_tail_test_hook)(void);
static struct Thread *g_exit_tail_test_owner;

void proc_exit_tail_test_set_hook(void (*fn)(void)) {
    __atomic_store_n(&g_exit_tail_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_exit_tail_test_hook, fn, __ATOMIC_RELEASE);
}

static inline void exit_tail_test_hook(void) {
    void (*fn)(void) = __atomic_load_n(&g_exit_tail_test_hook, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_exit_tail_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn();
}
#else
static inline void exit_tail_test_hook(void) {}
#endif

// Part D (arm-6, IDENTITY-DESIGN 9.9.1): release the Proc's Territory at EXIT,
// not deferred to reap -- the direct analog of #68/#926 moving the handle-table
// close to exit, so an exited/zombie Proc stops pinning its inherited 9P mount
// sessions (the per-user home --single-session proxy) the instant it dies rather
// than when its (possibly much later, or deadlocked) parent reaps it.
//
// The FOOTGUN this avoids: devproc's ns read (which takes its weak Territory
// ref there) and format_cwd read p->territory under g_proc_table_lock (the #57a
// F2 envelope), so the free cannot run lock-free the way the #926 handle-table
// free does (ARCHITECTURE.md the #66c note). Hence the LOCKED-DETACH +
// UNLOCKED-FREE split: NULL p->territory UNDER the lock (a concurrent ns read
// then observes NULL and renders empty -- territory_format_ns(NULL) and
// format_cwd's `if(!p->territory)` are both NULL-safe; one that took its weak
// ref first renders from the struct it holds, and its second look, finding
// NULL, answers the empty file), THEN territory_unref the detached
// pointer with the lock DROPPED
// (territory_unref's spoor_clunk may sleep on a 9P Tclunk, and nothing is held
// here, so the sleep is safe). No new reader can reach the detached pointer, and
// one that took its weak ref before the detach keeps only the struct: the
// namespace is released here, at death, on this thread.
//
// CALLED with g_proc_table_lock HELD (*s = the saved irq state); on return the
// lock is re-held with *s refreshed. CALLED only from the last-live-thread exit
// window (exits() / thread_exit_self, live_peers == 0, t still RUNNING so the
// sleeping unref is legal) -- the same soundness envelope proc_close_handles_-
// at_exit documents. IDEMPOTENT with proc_free's territory_unref: this NULLs
// p->territory, so proc_free's territory_unref(NULL) no-ops on every path that
// reaches here (the direct state=ZOMBIE;proc_free orphan/rollback paths, which
// skip this, keep p->territory and free it at reap as before).
static void proc_release_territory_at_exit(struct Proc *p, irq_state_t *s) {
    struct Territory *dead = p->territory;
    if (!dead) return;
    p->territory = NULL;                                  // detach UNDER the lock
    proc_table_lock_release(*s);
    const struct sched_body step = sched_body_begin();
    territory_unref(dead);                                // sleep-legal, lock dropped
    sched_body_end(step);
    *s = proc_table_lock_acquire();
}

// The release above, driven on a Proc a test built and never ran: the ns
// read's window test exits its target between the read's two looks.
#ifdef KERNEL_TESTS
void proc_release_territory_at_exit_for_test(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    proc_release_territory_at_exit(p, &s);
    proc_table_lock_release(s);
}
#endif

#ifdef KERNEL_TESTS
static u64 g_peer_waits;
u64 proc_peer_waits_for_test(void) {
    return __atomic_load_n(&g_peer_waits, __ATOMIC_ACQUIRE);
}
#endif

// The live-peer count is blind to a peer that has committed THREAD_EXITING but is
// still on another CPU, between its commit and its last switch-out. Its tail stores
// the clear-child-tid word through this Proc's translation
// (thread_clear_child_tid_handoff): into a page addrspace_destroy frees, by a stale
// TLB entry, or, by a fault that demand-pages through p->as, into the image an exec
// has installed. So who is about to leave the space waits until the caller is the
// only thread on the list (F-1, ARCH 7.3.2): a peer leaves the list only when the
// resume path of its last switch-out frees it, so none is on a CPU. The wait ends
// because a tail runs straight to its own sched(): sleep extincts on a thread that is
// not RUNNING (seam-exiting-tails-never-sleep), and preempt_check_irq does not switch
// one out.
static void proc_wait_alone(struct Proc *p) {
    for (;;) {
        irq_state_t s = proc_threads_lock(p);
        int n = __atomic_load_n(&p->thread_count, __ATOMIC_RELAXED);
        proc_threads_unlock(p, s);
        if (n == 1) return;
#ifdef KERNEL_TESTS
        __atomic_fetch_add(&g_peer_waits, 1u, __ATOMIC_RELEASE);
#endif
        __asm__ __volatile__("yield" ::: "memory");
    }
}

// `p`, whose one thread is the caller, leaves its address space for `nas`, or for none when
// it dies. *out is what it left, for addrspace_destroy with no lock held when this returns
// true: nobody else has it. One hold of g_proc_table_lock, which the caller has:
//   - whoever looks a Proc's space up under that lock finds the old one, still owned, the new
//     one, or none;
//   - this CPU translates through the old one no more, by the time its count drops. Every user
//     PTE is nG and the ASID is another, so no TLB entry of it can be matched either. That is
//     the whole of what a drop asks (addrspace.h);
//   - a parent suspended by vfork watches exactly this field (vfork_child_released), so the
//     wake belongs here. The count drops in the same hold, or the parent would find its image
//     still shared and be refused an elevation. Waking without asking whether it is suspended
//     costs a re-scan; asking would be a second place that has to agree with the park.
static bool proc_leave_space_locked(struct Proc *p, struct AddrSpace *nas, struct AddrSpace **out) {
    struct Thread *self = current_thread();
    struct AddrSpace *old = p->as;
    // The image may be tainted where the Proc's own word is not (votes 120 + 122: shared memory
    // debugged through another member of its share family, or tainted memory it unmapped). The
    // taint survives an exec, so it goes on the word first.
    if (proc_image_tainted_locked(p))
        __atomic_fetch_or(&p->proc_flags, PROC_FLAG_DEBUG_TAINTED, __ATOMIC_RELAXED);
    if (!nas) {
        struct ProcImageJoin had;
        proc_image_join_locked(p, &had);
        p->left_caps = had.caps;
        p->left_peak = __atomic_load_n(&old->page_peak, __ATOMIC_ACQUIRE);
        __atomic_fetch_or(&p->proc_flags, had.flags & PROC_IMAGE_GUARDS, __ATOMIC_RELAXED);
    }
    addrspace_record_holder(old, p);
    p->as = nas;
    if (nas) sched_activate_addrspace(self);
    else     sched_leave_addrspace(self);
    if (p->parent) proc_wake_or_owe(&p->parent->child_owed);
    *out = old;
    return addrspace_release(old);
}

// Right after the hold in which `p` left its space, at its exit or its exec, on the thread that
// left it, before anything of the space is freed. Compiled out of production.
#ifdef KERNEL_TESTS
static void (*g_left_space_test_hook)(void);
static struct Proc *g_left_space_test_proc;
void proc_left_space_test_set_hook(struct Proc *p, void (*fn)(void)) {
    __atomic_store_n(&g_left_space_test_proc, p, __ATOMIC_RELAXED);
    __atomic_store_n(&g_left_space_test_hook, fn, __ATOMIC_RELEASE);
}
static inline void left_space_test_hook(struct Proc *p) {
    void (*fn)(void) = __atomic_load_n(&g_left_space_test_hook, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_left_space_test_proc, __ATOMIC_RELAXED) == p) fn();
}
#else
static inline void left_space_test_hook(struct Proc *p) { (void)p; }
#endif

// ARCH 7.9: the last thread out leaves the address space before the Proc is a ZOMBIE, so a dead
// Proc holds no memory whether or not anybody waits for it. Called in the same window as the
// closes before it (proc_exit_last_out: RUNNING, ALIVE, no live peer, no lock), so the drain may
// sleep. Its own clear-child-tid word goes first, while there is something to write it to: who
// waits on it is in another Proc on this space, and reads nothing of this thread's state.
// Nothing after this may touch user memory.
static void proc_leave_space_at_exit(struct Thread *t, struct Proc *p) {
    if (!p->as) return;
    if (t->clear_child_tid) {
        addrspace_hold_copies(p->as);    // or a fault of one that is to die is refused
        thread_clear_child_tid_handoff(t, p);
        addrspace_let_copies(p->as);
        t->clear_child_tid = 0;
    }
    proc_wait_alone(p);
    struct AddrSpace *old;
    irq_state_t s = proc_table_lock_acquire();
    const bool last = proc_leave_space_locked(p, NULL, &old);
    proc_table_lock_release(s);
    left_space_test_hook(p);
    if (!last) return;
    const struct sched_body step = sched_body_begin();
    addrspace_destroy(old);
    sched_body_end(step);
}

// Internal: count peer Threads that are NOT in THREAD_EXITING state
// (i.e. still live — RUNNING / RUNNABLE / SLEEPING / etc.) AND are not
// `self`. MUST be called UNDER p->threads_lock. The decisions read
// p->live_threads; this walk is thread_commit_exiting_locked's KERNEL_TESTS
// cross-check of it.
//
// What the lock buys: synchronization with the THREAD_EXITING write
// path — thread_commit_exiting_locked, its one writer, runs under this
// lock. Holding the lock here means the
// `state != THREAD_EXITING` check is sound: an EXITING peer was
// committed before any reader holding the lock could observe it as
// non-EXITING.
//
// What the lock does NOT buy: synchronization with RUNNING ↔ RUNNABLE
// ↔ SLEEPING transitions, which run under per-CPU sched cs->lock
// (sched.c) NOT under threads_lock. The plain reads here can
// observe stale RUNNING/RUNNABLE/SLEEPING values — and that's fine,
// because all three compare-equal as "live" (!= THREAD_EXITING) and
// the check doesn't distinguish them. F5 audit close: any future
// check that DOES distinguish them (e.g. RUNNING vs SLEEPING) MUST
// add its own synchronization; the lock here is NOT sufficient for
// that. Also: the link/unlink of p->threads itself runs under this
// lock (F1 audit close), so the list walk is coherent.
int proc_count_live_peers_locked(struct Proc *p, struct Thread *self) {
    ASSERT_TL_HELD(p);
    int n = 0;
    for (struct Thread *peer = p->threads; peer; peer = peer->next_in_proc) {
        if (peer == self) continue;
        if (peer->state != THREAD_EXITING) n++;
    }
    return n;
}

// p->threads is head-inserted (thread_link_into_proc), so the oldest thread not
// exiting is the last one on the list. The plain state reads are sound for the
// reason above: every thread is marked EXITING under its Proc's threads_lock.
// It walks rather than trusting live_threads because the test fixtures splice
// threads in without the link that counts them.
struct Thread *proc_main_thread_locked(struct Proc *p) {
    ASSERT_TL_HELD(p);
    struct Thread *main_t = NULL;
    for (struct Thread *x = p->threads; x; x = x->next_in_proc)
        if (x->state != THREAD_EXITING) main_t = x;
    return main_t;
}

// P6 hardening #3a (scripture e45a571 -- docs/ERRORS.md + the snare:*
// note family + the user-authorized 2026-05-26 design): terminate the
// faulting Proc instead of extincting the kernel on EL0 unhandled
// fault. Called from arch/arm64/exception.c::exception_sync_lower_el
// for every EL0 sync exception that previously called
// extinction_with_addr (FAULT_UNHANDLED_USER, FAULT_FATAL,
// EC_PC_ALIGN, EC_SP_ALIGN, EC_BTI, EC_BRK, default), and from the
// two syscall paths where a Proc chooses a snare death for itself
// (SYS_POSTNOTE's self arm; the phenotype's viv_kill). A chosen death
// prints the same `user fault:` line -- the gates that watch for a
// userspace death key on it -- with the SVC's ELR as its addr.
//
// CONTRACT:
//   - `name` MUST be one of the snare:* string-literal constants from
//     <thylacine/notes.h> (NOTE_NAME_SNARE_SEGV, etc.). The kernel
//     forwards it verbatim to exits_note(), so the uart log names the
//     fault and the parent's packed wait reports its signal.
//   - `faulting_addr` is the FAR_EL1 (data abort) or ELR_EL1 (PC
//     alignment / BTI / BRK / unknown EC) value at the fault; printed
//     in the diagnostic for forensics.
//   - NEVER returns. Calls exits() which transitions the calling
//     Thread's Proc to ZOMBIE and yields; the scheduler picks
//     another thread.
//
// DEFENSE-IN-DEPTH:
//   - If current_thread() / its Proc is corrupted or NULL, extincts
//     (the fault path is itself broken; can't safely call exits).
//   - If the calling Proc is kproc, extincts (kproc runs at EL1; an
//     EL0 fault tagged to kproc means the exception handler's
//     current_thread()/proc bookkeeping is broken).
//   - The Proc may have live peer Threads (thread_count > 1): exits()
//     (below) routes a multi-thread Proc through the #809/#811 group
//     cascade, so a userspace fault terminates the whole Proc, not the
//     kernel. (Pre-#809 this branch extincted because exits() could not
//     yet shoot down peers; that dependency has landed -- RW-1 C-F1.)
//
// The uart line preserves the visibility the prior `extinction_with_addr`
// call provided: a faulting userspace binary still announces itself on
// boot logs, so test failures + production diagnostics surface the
// pid + reason + address without requiring a debugger.
__attribute__((noreturn))
void proc_fault_terminate(const char *name, uintptr_t faulting_addr) {
    // F2 audit close: defense-in-depth on `name` itself. The contract
    // says `name` MUST be a NOTE_NAME_SNARE_* string literal; every
    // caller passes one (exception.c's literals; the syscall paths'
    // table rows), so the NULL case is latent. But the function downstream passes `name`
    // to the console emit and to exits (which strcmp's against "ok").
    // A NULL passed in via a future caller bug would NULL-deref the
    // kernel from the console layer -- cons_diag_line_puts happens to guard
    // NULL, but exits' strcmp does not, so the guard stays load-bearing.
    // Cheap to guard here; matches the surrounding extinction-on-
    // contract-violation pattern.
    if (!name)                       extinction_with_addr(
                                         "proc_fault_terminate with NULL name (contract violation)",
                                         faulting_addr);

    struct Thread *t = current_thread();
    if (!t)                          extinction("proc_fault_terminate with no current thread");
    if (t->magic != THREAD_MAGIC)    extinction("proc_fault_terminate from corrupted current thread");

    struct Proc *p = t->proc;
    if (!p)                          extinction("proc_fault_terminate from thread with no proc");
    if (p->magic != PROC_MAGIC)      extinction("proc_fault_terminate from thread with corrupted proc");
    if (p == g_kproc)                extinction_with_addr(
                                         "proc_fault_terminate routed to kproc (impossible at EL0)",
                                         faulting_addr);

    // Terminate the faulting Proc -- single OR multi-thread (RW-1 C-F1).
    // exits() runs the standard teardown for a peerless Proc (child_exit
    // note to parent, ZOMBIE, sched) AND, for a Proc with live peer
    // Threads, routes through the #809/#811 group cascade
    // (proc_group_terminate flags the group + wakes/IPIs every peer;
    // thread_exit_self self-exits this faulting Thread; the last Thread out
    // reaps with this snare:* status). So a userspace fault in a
    // multi-thread Proc (stratumd, the virtio-blk driver running DMA
    // pointer arithmetic) terminates the PROC, not the kernel -- the exact
    // snare:* per-Proc-termination contract the pre-#809 thread_count>1
    // extinction predated and violated. The dependency that branch waited
    // on (cross-thread shootdown) has landed; the branch is now retired.
    // The one exception is a thread an exec has doomed: exits_term lets it
    // leave alone, and the Proc lives on (ARCH 7.3.3).
    //
    // The uart line preserves pre-#3a visibility: a faulting binary
    // announces pid + reason + addr on the boot log. The death records the
    // snare's signal (gcpark-b): a raw wait reads exit_status 1, a packed one
    // reads the signalled word (docs/ERRORS.md "Exit-status semantics").
    //
    // #126 (the sibling of the orphan-diagnostic fix, NOT the same defect):
    // this site is NOT under g_proc_table_lock -- it runs before exits() takes
    // it -- so it never held a global lock across a stall. But it is the same
    // CLASS: a steady-state, EL0-reachable diagnostic on the direct uart_* path,
    // where the #67 bound is 20 ms PER BYTE, so a stalled host consumer made a
    // ~100-byte line cost seconds on a fault path reached with IRQs masked. It
    // was also invisible to the framebuffer console (#76). The cons_diag_line
    // API fixes both, keeps this file's emits on one sanctioned path, and lands
    // the line as ONE push (ARCH 23.5.2 "UNIT ATOMICITY").
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line dl;
    cons_diag_line_init(&dl, bytes, sizeof(bytes));
    cons_diag_line_puts(&dl, "user fault: pid=");
    cons_diag_line_putdec(&dl, (u64)p->pid);
    cons_diag_line_puts(&dl, " reason=\"");
    cons_diag_line_puts(&dl, name);
    cons_diag_line_puts(&dl, "\" addr=");
    cons_diag_line_puthex64(&dl, (u64)faulting_addr);
    // The faulting EL0 PC (+ lr): debug_trapframe is recorded at the
    // EL0-sync entry choke point (#88), so on this path -- reached only
    // from an EL0 exception -- it names the fault frame. A static
    // non-PIE pouch binary's PC symbolizes directly against its ELF;
    // without this line every userspace segv is a blind addr.
    if (t->debug_trapframe) {
        cons_diag_line_puts(&dl, " pc=");
        cons_diag_line_puthex64(&dl, t->debug_trapframe->elr);
        cons_diag_line_puts(&dl, " lr=");
        cons_diag_line_puthex64(&dl, t->debug_trapframe->regs[30]);
    }
    // A thread an exec by another thread has doomed dies alone, and the Proc
    // goes on into the new image (ARCH 7.3.3), so the line names the thread
    // (docs/ERRORS.md).
    bool alone = __atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) == NULL &&
                 proc_exec_dooms(p, t);
    cons_diag_line_puts(&dl, alone ? " -- terminating thread (an exec holds the Proc)\n"
                                   : " -- terminating Proc\n");
    cons_diag_line_emit(&dl);

    exits_note(name);
    /* UNREACHABLE -- exits_note is noreturn (the last live thread: sched;
       otherwise thread_exit_self, after the group cascade or, when an exec
       dooms this thread, alone) */
}

// #91: the string-only wrapper preserving the native Plan 9 exits(string)
// contract (msg=="ok" -> exit_status 0; every other string -> 1). The in-kernel
// callers (exits("ok") / exits("boom") / ...) keep the boolean mapping; the
// SYS_EXITS syscall entry calls exits_code directly with the real byte.
void exits(const char *msg) {
    exits_code((msg && msg[0] == 'o' && msg[1] == 'k' && msg[2] == 0) ? 0 : 1, msg);
    extinction("exits: exits_code returned (impossible)");
}

static void group_terminate(struct Proc *p, int code, int sig, const char *msg,
                            bool kill);
__attribute__((noreturn))
static void exits_term(int code, int sig, const char *msg);

void exits_code(int code, const char *msg) {
    exits_term(code, 0, msg);
}

void exits_signalled(int sig, const char *msg) {
    exits_term(1, sig, msg);
}

void exits_note(const char *name) {
    // Every caller passes a table row. A name that records no signal would reap
    // as an exit 1 and hide the death, so it is a kernel bug, not a status.
    int sig = notes_death_signal(name);
    if (sig == 0) extinction("exits_note: a death by a note that records no signal");
    exits_signalled(sig, name);
}

void proc_vouchers_end(struct Proc *p) {
    struct voucher_maker *m = __atomic_exchange_n(&p->voucher_maker, NULL, __ATOMIC_ACQ_REL);
    if (!m) return;
    srvconn_vouchers_end(m);
    voucher_maker_unref(m);
}

// What a Proc's death owes before the ZOMBIE a reaper waits for, run by the
// last live thread once, on either exit path, in the RUNNING+ALIVE window.
// Never earlier: a thread that is not the last may leave a Proc that lives on,
// as a doomed thread leaves an exec's (ARCH 7.3.3). The Proc's /srv services
// are tombstoned and their backlogs drained to EOF (specs/corvus.tla
// ServiceTombstone); then its handles close
// (`close`); then the weft shares the kernel never claimed go with their I-30
// pins (weft.tla ShareBoundedByFlow). The weft release follows the close, whose
// first step quiesces the Proc's devices, because a pin can be a DMA or hostmem
// Burrow's last reference (RW-7 R3-F1). The registries take their own leaf locks and,
// for a refund, the process table's, so this runs with no lock held.
static void proc_exit_last_out(struct Proc *p, bool close) {
    srv_proc_exit_notify(p);
    if (close) {
        exit_close_test_window();
        proc_close_handles_at_exit(p);
    }
    proc_vouchers_end(p);
    weft_share_release_owner(p);
}

// The body every exit and every death by note shares: `code` and `sig` are the
// status the ZOMBIE records (Proc.exit_status / term_sig).
static void exits_term(int code, int sig, const char *msg) {
    struct Thread *t = current_thread();
    if (!t)                  extinction("exits with no current thread");
    if (t->magic != THREAD_MAGIC)
                             extinction("exits from corrupted current thread");

    struct Proc *p = t->proc;
    if (!p)                  extinction("exits from thread with no proc");
    if (p->magic != PROC_MAGIC)
                             extinction("exits from thread with corrupted proc");
    if (p == g_kproc)        extinction("exits from kproc (boot thread)");
    if (p->state != PROC_STATE_ALIVE)
                             extinction("exits from non-ALIVE proc (double exits?)");
    notes_let_copies(t);        // the death may be one that the delivery of a note came upon

    // P3-A (R5-H F75 close): all lineage mutations + parent wakeup
    // happen UNDER g_proc_table_lock atomically. The previous code did
    // these without synchronization, allowing a parallel parent's
    // proc_reparent_children to rewrite p->parent between our read and
    // use of it for wakeup. Holding proc_table_lock through the wakeup
    // additionally prevents a self-audit-found variant: between lock
    // release and the wake, the parent could be reaped + freed by the
    // grandparent's wait_pid; our wake would access freed memory.
    // Holding the lock through the wake ensures the parent stays alive.
    //
    // Lock order: proc_table_lock → list → rendez (poll_waiter_list_wake
    // takes the list lock then signals each waiter's rendez). Sound iff no
    // path takes the rendez lock then acquires proc_table_lock — #344: a
    // wait_pid_for waiter's cond reads only pw->ready under its rendez lock
    // and touches NO lineage state, so the old r->lock → proc_table_lock
    // inversion candidate (wait_pid_cond) no longer exists.
    //
    // The EXITING commit runs under p->threads_lock nested in this hold, and
    // the ZOMBIE publish follows it in the same hold, so wait_pid's reap path
    // observes a consistent (p->state == ZOMBIE AND every thread EXITING).
    irq_state_t s = proc_table_lock_acquire();

    // A-4a (I-25) legate-root scope teardown is NOT inline here: it fires in
    // proc_become_zombie_locked (the shared ZOMBIE chokepoint), so a root that
    // dies via the group-terminate path (thread_exit_self below, when this Proc
    // has live peers; or a kill / SYS_EXIT_GROUP) sweeps its scope too -- not
    // only the clean single-thread exit. A-4a audit F1.

    // The decision reads the claim and the live count in one threads_lock
    // hold: both are written under it (the claim under g_proc_table_lock too).
    irq_state_t ts = proc_threads_lock(p);

    // I-24: a group's termination status is decided once, by the first claim.
    // A thread that reaches exits() after the claim -- an exit_group or a kill
    // it did not see, or a fault taken while the group was dying -- leaves as a
    // peer does, and thread_exit_self reaps with the claimed status; the
    // last-thread path below would record this call's status over it. A claim
    // made after this check finds this exit already decided.
    //
    // An exec by another thread holds the Proc the same way (ARCH 7.3.3): this
    // thread is doomed, and it leaves alone, as Linux's do_group_exit does
    // while group_exec_task is set; the Proc goes on into the new image. The
    // claim is written under this lock. Either way thread_exit_self never makes
    // this thread the ZOMBIE without a group claim: the execer stays live until
    // it swaps, and only a group death, read first here, ends a claim early.
    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) != NULL ||
        proc_exec_dooms(p, t)) {
        proc_threads_unlock(p, ts);
        proc_table_lock_release(s);
        thread_exit_self();
        extinction("exits: thread_exit_self returned for a thread leaving alone");
    }

    // live_threads counts t: any other live thread means peers to shoot down.
    if (p->live_threads != 1) {
        // #811 (ARCH §8.8.1, closes #809-audit F4): a whole-Proc exits() with
        // live peers is no longer a kernel extinction. Route through the SAME
        // universal cascade as exit_group -- flag + wake every sleeping peer +
        // IPI-kick running peers (group_terminate takes threads_lock itself,
        // under the g_proc_table_lock it requires) -- then self-exit. Each peer
        // dies at its EL0-return die-check; the last Thread out reaps the Proc
        // with this msg's status (thread_exit_self reads the recorded
        // group_exit_msg). A well-formed multi-thread program joins its peers
        // first and never reaches here.
        proc_threads_unlock(p, ts);
        group_terminate(p, code, sig, msg, false);
        proc_table_lock_release(s);
        thread_exit_self();
        extinction("exits: thread_exit_self returned after group terminate");
    }

    // #926/#68 (round-2 F2): the LAST live thread out closes the Proc's
    // handles HERE, in the same RUNNING+ALIVE window thread_exit_self uses --
    // so inherited pipe write ends deliver EOF at process TERMINATION, not at
    // reap (a shell draining `$(cmd)` sees EOF immediately). The gate is the
    // live count, NOT thread_count: thread_count counts EXITING peers until
    // the resume path of each one's last switch-out frees it (ARCH 7.3.2), so
    // a well-formed native multi-thread program that joins its workers then
    // calls exits() can arrive with thread_count > 1 and live_threads == 1 -- the
    // old thread_count==1 gate skipped its close entirely and the #926
    // drain-before-reap deadlock survived on that path. Window soundness is
    // the thread_exit_self argument verbatim: every peer has committed
    // EXITING (whose residual execution never touches the handle table), no
    // new peer can spawn without a RUNNING thread, p stays ALIVE (no reap),
    // and t stays RUNNING (sleep-capable close hooks legal).
    // proc_close_handles_at_exit sets exit_close_active internally (round-2
    // F1: this site is reachable with the LS-5 interrupt-terminate latch
    // still armed -- the default-terminate path calls exits() with the note
    // deliberately left queued -- and a racing cross-Proc kill can set
    // group_exit_msg mid-close; either would short-circuit the write-behind
    // flush + Tclunk without the flag).
    //
    // The final-close mark is published in the decision's threads_lock hold,
    // which a kill's claim also takes: a kill after this point finds the close
    // under way and forces it (ARCH 7.9.1 part B). Set inside the close too.
    bool close = p->handles != NULL;
    if (close)
        __atomic_or_fetch(&p->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    proc_threads_unlock(p, ts);
    proc_table_lock_release(s);
    proc_exit_last_out(p, close);
    proc_leave_space_at_exit(t, p);
    s = proc_table_lock_acquire();

    // Part D (arm-6, IDENTITY-DESIGN 9.9.1): release the namespace at exit, not
    // reap, so a zombie stops pinning its inherited per-user home 9P mount.
    // Same last-live-thread window as the handle close (drops + retakes the
    // lock to sleep in territory_unref).
    proc_release_territory_at_exit(p, &s);

    // The commit, re-checking that the window stayed closed, then the ZOMBIE
    // publish: proc_become_zombie_locked runs under g_proc_table_lock alone,
    // since it reaches other Procs' thread locks.
    ts = proc_threads_lock(p);
    if (p->live_threads != 1)
        extinction("exits: a peer appeared during the last-out close");
    thread_commit_exiting_locked(t);
    proc_threads_unlock(p, ts);

    struct pts_wakes wakes = { .n = 0 };
    proc_become_zombie_locked(p, code, sig, msg, &wakes);

    proc_table_lock_release(s);
    pts_interaction_wake(&wakes);

    // Yield. Will not return — we're EXITING, sched() doesn't re-insert,
    // and there's no future wake target for us.
    sched();
    extinction("exits: returned from sched (impossible)");
}

// P6-pouch-threads (sub-chunk 9): SYS_THREAD_EXIT body. See proc.h.
void thread_exit_self(void) {
    struct Thread *t = current_thread();
    if (!t)                  extinction("thread_exit with no current thread");
    if (t->magic != THREAD_MAGIC)
                             extinction("thread_exit from corrupted current thread");

    struct Proc *p = t->proc;
    if (!p)                  extinction("thread_exit from thread with no proc");
    if (p->magic != PROC_MAGIC)
                             extinction("thread_exit from thread with corrupted proc");
    if (p == g_kproc)        extinction("thread_exit from kproc (boot thread)");
    if (p->state != PROC_STATE_ALIVE)
                             extinction("thread_exit from non-ALIVE proc (race?)");
    // Defensive: current_thread() always returns the running thread (it
    // IS t since we just read it via current_thread()), so t->state ==
    // THREAD_RUNNING is the structural invariant. The check fires only
    // if kernel state is otherwise corrupted (TPIDR_EL1 pointing at a
    // freed Thread, scheduler bug, etc.). F6 audit close: documented as
    // defense-in-depth, not race-related — sched()'s preempt path may
    // transition prev to RUNNABLE momentarily but always restores RUNNING
    // before user code resumes; the read here is from the running CPU's
    // perspective so it always sees RUNNING.
    if (t->state != THREAD_RUNNING)
                             extinction("thread_exit from non-RUNNING thread (defensive — kernel state corruption?)");

    // The store after the commit may not sleep, so no fork copies the space until it is made
    // (ARCH 6.5). A thread that is to make one says so while it may still wait for a copy.
    const bool stores = t->clear_child_tid != 0 && p->as != NULL;
    if (stores) addrspace_hold_copies(p->as);

    // ARCH 7.3.1: the decision is one p->threads_lock hold. live_threads counts
    // t, so the last live thread reads 1. A non-last exit takes nothing else.
    irq_state_t s = proc_threads_lock(p);
    bool become_zombie = (p->live_threads == 1);
    if (!become_zombie) {
        thread_commit_exiting_locked(t);
        // ARCH 8.8.3: a designation ends at the exit commit; a family whose note
        // is still queued goes to another thread (caught_target.tla
        // BUGGY_EXIT_KEEPS).
        notes_exit_drop_locked(t);
        proc_threads_unlock(p, s);
    }

    // I-24 + ARCH 7.9.1 part B (dec-2026-10-13-exit-wins-final-close): the last
    // thread out reads the group claim HERE, under the lock a kill's claim is
    // written under, and marks its final close in the same hold, as exits()
    // does. A claim already made decides the status (an exit_group, a kill, a
    // fault in the dying group); with none, the SYS_THREAD_EXIT convention,
    // status 0 / "ok", stands, and a kill that lands later only forces the
    // close. Read after the close, such a kill reaped as SIGKILL; marked only
    // inside the close, a kill between this unlock and that store claimed first
    // and forced nothing, so a wedged server held the dying Proc until a second
    // kill. group_exit_code and group_term_sig are written by the claim's winner
    // under this lock, so the three fields are one claim's.
    const char *zmsg  = "ok";
    int         zcode = 0;
    int         zsig  = 0;
    if (become_zombie) {
        const char *gmsg = __atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE);
        if (gmsg) {
            zmsg  = gmsg;
            zcode = p->group_exit_code;
            zsig  = p->group_term_sig;
        }
        if (p->handles)
            __atomic_or_fetch(&p->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
        proc_threads_unlock(p, s);
        if (stores) addrspace_let_copies(p->as);    // the last one out stores while it may wait

        // #68 (completes the #926 multi-thread seam): the LAST Thread out closes
        // the Proc's handles HERE, in a deliberately-opened RUNNING+ALIVE window
        // BEFORE the ZOMBIE transition -- so inherited pipe write ends deliver
        // EOF at process termination, not at reap. Pre-#68 a multi-thread Proc
        // (every Go binary) kept its fds until proc_free, so a parent draining
        // the child's stdout to EOF BEFORE reaping deadlocked: EOF needed the
        // reap, the reap needed the parent's wait, the wait waited on EOF (the
        // nora gofmt-on-save hang; ut's `$(go ...)` substitution wedge).
        //
        // Why the window is sound with no lock held (specs/thread_reap.tla
        // CloseStable):
        //   - t is still RUNNING (EXITING is committed below), so a
        //     sleep-capable close hook is legal.
        //   - p is still ALIVE (the ZOMBIE transition is below), so wait_pid
        //     cannot reap + thread_free us mid-close.
        //   - live_threads == 1 means every peer has committed THREAD_EXITING
        //     under threads_lock -- an EXITING peer executes only its own
        //     tail (clear-child-tid handoff + sched()), which never touches the
        //     handle table; and no new peer can appear, because admission
        //     (proc_thread_admit) needs a RUNNING thread of this Proc to spawn
        //     and t -- here -- is the only one. The decision is therefore STABLE
        //     across the unlock; the recount below is a structural assert, not a
        //     retry.
        //
        // The close runs under exit_close_active (set INSIDE
        // proc_close_handles_at_exit -- round-2 F1 hoisted it so exits()'s site
        // is covered too): group_exit_msg is set on EVERY SYS_EXIT_GROUP -- a
        // clean exit_group(0) included -- and without the flag
        // thread_die_pending() reads true for the closer, so every
        // sleep-capable close hook short-circuited (SLEEP_INTR / the 9P
        // client_self_dying send refusal): the dev9p write-behind close-flush
        // silently DROPPED its staged bytes (data loss for a file left open at
        // a multi-thread exit -- accepted write()s must survive exit, the page
        // cache contract) and the close-time Tclunk was never sent (a
        // server-side fid leak per open dev9p fd). Pre-#68 both ran on the
        // REAPER's (non-dying) thread and worked; the flag restores exactly
        // that behavior inside the new window. The re-admitted wedged-server
        // strand is RELOCATED from the parent (where it hung the shell's
        // wait_pid) onto the already-dying Proc, where a kill breaks it: a
        // kill that finds the Proc terminating lifts the flag's hold
        // (proc_group_kill), the close's waits unwind as a death, and what it
        // cannot finish goes to the closer (ARCH 7.9.1 parts B and C). proc_free's
        // handle_table_free remains the fallback for orphan/rollback paths
        // (idempotent: p->handles is NULLed by the close).
        proc_exit_last_out(p, p->handles != NULL);
        proc_leave_space_at_exit(t, p);

        irq_state_t g = proc_table_lock_acquire();
        // Part D (arm-6, IDENTITY-DESIGN 9.9.1): release the namespace at exit
        // (detach-under-lock + unref-outside) BEFORE the zombie transition, so a
        // zombie stops pinning its inherited per-user home 9P mount. Same
        // last-live-thread window as the handle close above.
        proc_release_territory_at_exit(p, &g);
        // The commit and the ZOMBIE publish share this g_proc_table_lock hold,
        // so wait_pid_for (which checks under it) never sees a ZOMBIE whose last
        // thread has not committed (thread_reap.tla ZombieImpliesAllExiting).
        // The commit is under threads_lock, which proc_become_zombie_locked must
        // not run under: it reaches the parent's and other Procs' thread locks.
        s = proc_threads_lock(p);
        if (p->live_threads != 1)
            extinction("thread_exit: a peer appeared during the last-out close");
        thread_commit_exiting_locked(t);
        notes_exit_drop_locked(t);      // nobody is left to take a note over
        proc_threads_unlock(p, s);
        // The status read at the decision above (#91: a group claim carries the
        // REAL exit byte, so a phenotype exit_group(N) reaches the parent's wait
        // as WEXITSTATUS == N; gcpark-b: and the claim's signal).
        struct pts_wakes wakes = { .n = 0 };
        proc_become_zombie_locked(p, zcode, zsig, zmsg, &wakes);
        proc_table_lock_release(g);
        pts_interaction_wake(&wakes);
    }

    exit_tail_test_hook();

    // F3 audit close: the clear-child-tid handoff runs HERE, after the EXITING
    // commit, so a joiner that reads the zeroed word finds us EXITING -- every
    // live-peer decision relies on it --
    // and with no lock held (torpor_wake takes a bucket's lock). The store may
    // fault but never sleeps: demand_page_locked refuses a thread that is not
    // RUNNING the one page-in that would, and no fork copies the space. The last thread out
    // has done its own before it left the space.
    thread_clear_child_tid_handoff(t, p);
    if (stores && !become_zombie) addrspace_let_copies(p->as);

    sched();
    extinction("thread_exit_self: returned from sched (impossible)");
}

// ===========================================================================
// SYS_EXIT_GROUP / cross-Proc kill cross-thread shootdown (ARCH §7.9.1, I-24).
// ===========================================================================
//
// The flag-and-self-terminate model (Plan 9 / Linux / Zircon convergent): the
// caller flags the Proc + wakes/kicks its Threads, and each Thread kills
// ITSELF at its next EL0-return die-check (el0_return_die_check). No Thread is
// force-torn-down from outside; the IPI is a latency accelerant, not a
// synchronous stop. See proc.h for the contract + ARCH §7.9.1 for the design.
//
// CONTRACT: the caller MUST hold g_proc_table_lock and no threads_lock; the
// body takes p->threads_lock (ARCH 7.3.1) for the claim and the universal
// death-wake (#811, ARCH §8.8.1), whose walk of p->threads would otherwise race
// a concurrent thread_free into a use-after-free. All callers comply: the
// kill walk_cb runs under proc_for_each's lock; sys_exit_group_handler and
// exits() acquire it around this call. Holding it also serializes every
// group-termination, so the CAS below only guards idempotency for a serialized
// second caller (exit_group racing a kill).

// Menagerie step 5a / audit F1: install a new allowance pointer on p UNDER
// g_proc_table_lock, returning the displaced one for the caller to free OUTSIDE
// the lock. proc_confer_allowance runs in the child's spawn thunk, AFTER the
// child is proc-tree-linked (proc_link_child + ready) and thus reachable by a
// concurrent killer's proc_group_terminate -> proc_revoke_allowance, which locks
// the OLD allowance. A lockless swap+free there raced that revoke's
// spin_lock(&old->lock) -> UAF (on the narrowed-parent-spawns-child path, where
// the child inherits a non-NULL clone). Serializing the swap on g_proc_table_lock
// -- the same lock the revoke runs under (via proc_group_terminate) -- closes it:
// post-swap, the displaced pointer is unreferenced (any concurrent revoke either
// completed before the swap, done with old, or now reads the new pointer), so the
// caller's kfree outside the lock is safe. g_proc_table_lock is file-static here,
// so the swap must live in proc.c. The RELEASE store preserves the gate-read
// ACQUIRE pairing (allowance.c F4).
struct Allowance *proc_allowance_install_locked(struct Proc *p, struct Allowance *na) {
    if (!p) return NULL;
    irq_state_t s = proc_table_lock_acquire();
    struct Allowance *old = p->allowance;
    __atomic_store_n(&p->allowance, na, __ATOMIC_RELEASE);
    proc_table_lock_release(s);
    return old;
}

// =============================================================================
// LINEAGE L-2 (docs/LINEAGE.md section 5.2, invariant I-44): execve's address-space
// swap -- the one place in the tree where a LIVE Proc changes address space.
// =============================================================================

// A permanently-zero FP/SIMD save area. Restoring from it is how exec clears the
// live V registers + FPSR + FPCR (see proc_exec_replace). Read-only in practice
// -- nothing ever writes it -- so one shared BSS block serves every exec, and it
// costs no stack in a syscall frame.
static _Alignas(16) const u8 g_fp_zero_area[FP_AREA_SIZE];

// The death wake (#811, ARCH 8.8.1), run under p->threads_lock after a death
// is published -- group termination's claim, or an exec's (proc_exec_claim) --
// so that every thread of p asleep returns to the die-check that reads it.
// AFTER the publish: a thread that registers after the walk re-observes the
// death in its post-register check (register-then-observe; I-9).
//
// EVERY thread blocked in a sleep()/tsleep() Rendez sleep, a futex (torpor) waiter
// on its private rendez among them, so it returns *_INTR -- which closed the 7.9.1 residual where an indefinite
// poll(-1) / pipe / devnotes_read sleeper was never woken and its Proc never
// reaped (the #809-audit F1 hang). The only record of "Thread T sleeps on
// Rendez R" is t->rendez_blocked_on, read under T's wait_lock -- the SAME lock
// the sleeper's register-then-observe takes -- and wait_lock is HELD ACROSS
// wakeup (Option A, ARCH 8.8.1) so a torpor waiter's stack-allocated rendez
// cannot be popped from under the waker. A RUNNING thread reads NULL and is
// skipped (it reaches its own die-check); wakeup re-validates r->waiter under
// r->lock, so one already woken is a no-op. Order: threads_lock -> wait_lock ->
// (wakeup: r->lock); only the owner writes
// rendez_blocked_on.
static void proc_death_wake_locked(struct Proc *p) {
    ASSERT_TL_HELD(p);
    for (struct Thread *peer = p->threads; peer; peer = peer->next_in_proc) {
        irq_state_t ws = spin_lock_irqsave(&peer->wait_lock);
        struct Rendez *r = peer->rendez_blocked_on;
        if (r) wakeup(r);
        spin_unlock_irqrestore(&peer->wait_lock, ws);
    }
}

static int proc_exec_turn_free_cond(void *arg) {
    const struct Proc *p = arg;
    return __atomic_load_n(&p->exec_builder, __ATOMIC_ACQUIRE) == NULL;
}

int proc_exec_turn_take(struct Proc *p) {
    struct Thread *self = current_thread();
    if (!p || p->magic != PROC_MAGIC || !self || self->proc != p)
        extinction("proc_exec_turn_take: not a thread of the Proc");
    for (;;) {
        struct Thread *none = NULL;
        if (__atomic_compare_exchange_n(&p->exec_builder, &none, self, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return 0;
        // Registered before the condition is read: a turn given back in between is either
        // read here or wakes this hook (I-9, as srvconn.c's roles). Several may wake; one
        // swaps itself in and the others come round again.
        struct Rendez      r;
        struct poll_waiter w;
        rendez_init(&r);
        poll_waiter_init(&w, &r);
        poll_waiter_list_register(&p->exec_waiters, &w);
        int rc = sleep(&r, proc_exec_turn_free_cond, p);
        poll_waiter_list_unregister(&w);
        if (rc != SLEEP_OK) return -(int)T_E_INTR;
    }
}

void proc_exec_turn_give(struct Proc *p) {
    if (__atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED) != current_thread())
        extinction("proc_exec_turn_give: not the thread that took it");
    __atomic_store_n(&p->exec_builder, NULL, __ATOMIC_RELEASE);
    poll_waiter_list_wake(&p->exec_waiters);
}

// ARCH 7.3.3 (thread-model C5, LINEAGE L-2b; specs/thread_reap.tla ExecClaim,
// ExecAbort). The cond of the execer's sleep: it is the only live thread.
// Lock-free, as a sleep cond must be: live_threads changes under the thread
// lock, and each decrement that leaves one calls wakeup after it.
static int proc_exec_alone_cond(void *arg) {
    const struct Proc *p = arg;
    return __atomic_load_n(&p->live_threads, __ATOMIC_RELAXED) == 1;
}

int proc_exec_claim(struct Proc *p) {
    struct Thread *self = current_thread();
    if (!p || p->magic != PROC_MAGIC || !self || self->proc != p)
        extinction("proc_exec_claim: not a thread of the Proc");

    // The group claim is written under this lock too, so both reads are exact.
    // A held claim is another exec's, which has doomed this thread. A committed
    // death (ARCH 8.8.2) is set by a lock-free swap, so this read is not exact:
    // one landing after it crosses the exec, since no latch write may clear it,
    // and the new image dies of it at its first EL0 return.
    irq_state_t s = proc_threads_lock(p);
    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) != NULL ||
        notes_death_committed(p) || p->exec_task != NULL) {
        proc_threads_unlock(p, s);
        return -1;
    }
    // RELEASE pairs with proc_exec_dooms's ACQUIRE at each die-check.
    __atomic_store_n(&p->exec_task, self, __ATOMIC_RELEASE);
    bool alone = p->live_threads == 1;
    if (!alone) proc_death_wake_locked(p);
    proc_threads_unlock(p, s);
    if (alone) return 0;

    // A doomed thread running at EL0 elsewhere takes its die-check at the IPI
    // rather than at its next tick, as group termination kicks.
    smp_resched_others();

    // Only group death ends this early (sleep_death_only): a terminate latch is
    // the new image's to meet, its handler reset to the default. The decrement
    // of live_threads that leaves one wakes us (proc_exec_live_dropped_locked).
    if (sleep_death_only(&p->exec_rendez, proc_exec_alone_cond, p) == SLEEP_OK)
        return 0;

    s = proc_threads_lock(p);
    if (p->exec_task == self)
        __atomic_store_n(&p->exec_task, NULL, __ATOMIC_RELEASE);
    proc_threads_unlock(p, s);
    return -1;
}

void proc_exec_live_dropped_locked(struct Proc *p) {
    ASSERT_TL_HELD(p);
    if (p->exec_task != NULL && p->live_threads == 1)
        wakeup(&p->exec_rendez);
}

// The note-side half of "drop everything that names the OUTGOING image",
// factored out of proc_exec_replace so it can be driven directly by a test --
// the exec path itself cannot be, since it demands current_thread()->proc == p
// and performs a real TTBR0 swap. Its caller supplies the single-live-thread
// guarantee (proc_exec_claim, re-checked under the lock at the swap); nothing
// here re-establishes it.
//
// Keep this the ONE place the note-side reset happens. Splitting it -- an
// in_handler clear here and a mask clear at the call site, say -- is how the
// next field gets missed, which is exactly how #247 happened.
static void proc_exec_drop_image_state(struct Proc *p, struct Thread *self,
                                       u32 pheno) {
    __atomic_store_n(&p->handler_va, 0ull, __ATOMIC_RELEASE);
    // ARCH 8.8.3: the table's governance over a native Proc is the image's, as
    // its handler is. A Linux image's table governs by its phenotype. Atomic AND:
    // the word is multi-writer (the SAK kthread).
    __atomic_and_fetch(&p->proc_flags, ~PROC_FLAG_NOTE_TABLE, __ATOMIC_RELEASE);

    // VIVARIUM V-6b Linux dispositions, reset IN PLACE -- the table is NOT
    // freed here (#254). It used to be, with the pointer NULLed, under no lock:
    // g_proc_table_lock is released well above this, and `p->sigtab` is loaded
    // and dereferenced from OTHER Procs' CPUs by notes_post's SIG_IGN hook, by
    // notes_arm_intr_terminate_locked, and by the ^Z fan's disposition gate --
    // all three take an arbitrary Proc. That made this a use-after-free read.
    //
    // The free's old justification named ONE reader ("notes_deliver_at_el0_
    // return, which runs on a thread of THIS Proc") and concluded from
    // the sole-live-thread gate that there was nobody else. The single-THREAD half was
    // true; the single-READER half was not, and the gap is invisible from the
    // free's own line. Resetting IN PLACE loses nothing (a reset row reads
    // SIG_DFL by the SIG_DFL==0 argument in viv_sigtab_reset), so keeping the
    // object alive costs nothing, and an immortal-per-Proc table is safe as
    // the reader set GROWS rather than safe while everyone remembers a rule.
    //
    // A cross-Proc post racing this reset may observe either the old or the new
    // disposition. That is not a defect: it is the same latitude POSIX gives a
    // sigaction racing a signal already in flight, which proc.h's sigtab
    // paragraph already states as the standing rule for this field.
    //
    // The reset table is indistinguishable from the kzalloc'd one viv_sigtab_of
    // hands out ONCE SETTLED. "Once settled" is load-bearing: the reset is NOT
    // a snapshot -- a lock-free reader on another CPU can see an arbitrary mix
    // of pre- and post-reset entries. That mix is sound (POSIX leaves the
    // exec-vs-signal race undefined and every entry it sees was either
    // genuinely installed or the default), but it is a per-FIELD guarantee,
    // not a whole-table one, and it holds only because viv_sigtab_reset writes
    // 8-byte fields rather than bytes -- see its comment: the earlier byte
    // loop compiled to halfword stores and could publish a handler nobody
    // wrote.
    //
    // WHAT resets is phenotype-conditional (the fork/exec signal-state rule,
    // ARCH 7.6, 2026-08-17). POSIX execve(2): "signals set to be caught ...
    // shall be set to the default action; ... signals set to be ignored shall
    // be set to be ignored by the new process image; ... the signal mask is
    // inherited." So a PHENO_LINUX image keeps its SIG_IGN rows and its
    // note_mask (nohup, a non-interactive `cmd &` whose SIGINT/SIGQUIT the
    // shell ignored before exec, `trap '' INT; exec prog` all depend on it) and
    // resets only the caught rows. The sentence this used to carry -- "Zeroing
    // is exact POSIX" -- was true of the caught rows and false of the rest. A
    // native Proc keeps the Plan 9 rule: everything clears.
    //
    // Design D (VIVARIUM 13.10.4, review F1 Leg A): the arm is chosen by the NEW
    // image's phenotype -- the `pheno` PARAMETER, never `p->phenotype`. execve
    // re-decides the phenotype at every image load, and this reset is the one
    // consumer that runs after the address-space commit: read the field here
    // and a Linux git exec'ing the native nora would take the Linux arm, keep
    // git's blocked-note mask, and hand native nora notes it never masked
    // (notes_peek_locked reads note_mask ungated by phenotype).
    if (pheno == PHENO_LINUX) {
        viv_sigtab_reset_caught(p->sigtab);
    } else {
        viv_sigtab_reset(p->sigtab);
        self->note_mask = 0u;
        // Design D audit F2 (the constructed-states sweep, VIVARIUM 13.10.4):
        // a NATIVE image has no sockets, so the socktab -- the Linux socket
        // state of the image this exec replaced -- is reset in place. Native
        // close() never reaches this table (the drop lives only in the Linux
        // dispatcher's close hook), so a row left here would outlive its fd
        // and greet the NEXT Linux image's recycled fd number as a live
        // (proto, n) connection: connect() dials BY PATH into whatever
        // stranger now holds /net/<proto>/<n> (I-1). Before D this state was
        // unconstructible (a Linux Proc never became native); D constructs
        // it. A socket fd carried through the native interlude is a plain
        // Spoor on the /net data file to the next Linux image, never a row.
        // The table object stays (#254: cross-Proc-reachable, proc_free is
        // the only free); NULL-safe for a Proc that was never Linux.
        viv_socktab_reset(__atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE));
    }

    // Design D audit F1 (the same sweep): the self-managing-notes mark belongs
    // to the IMAGE that opened its notes fd, not to the Proc, so exec resets
    // it -- in BOTH arms. It was "never cleared" because, before D, no image
    // that set it could be followed by a Linux image in the same Proc
    // (SYS_NOTE_OPEN has no translation row): "a PHENO_LINUX Proc is never
    // self-managing" held by construction, and notes.c's Linux delivery
    // branch is gated on exactly that. D makes the state constructible -- a
    // native Proc opens its notes fd, then execs a /viv/bin binary -- and a
    // Linux image carrying the mark has its whole signal delivery switched
    // OFF: every non-kill note stranded, the ring filling, the caught bit
    // armed and never drained. A native image that wants the mark re-opens
    // its fd (the Plan 9 "exec resets" rule the mask clear above follows).
    // rfork does not copy THIS bit (the publication copies only the debug
    // taint), so only a DIRECT execve by a self-managing Proc changes
    // behaviour, and only toward the default disposition. A future bit added to
    // that inherit set would need this sufficiency argument re-made. Atomic AND: the word is multi-writer (the SAK kthread).
    __atomic_and_fetch(&p->proc_flags, ~PROC_FLAG_SELF_MANAGING_NOTES,
                       __ATOMIC_RELAXED);

    // #247: and the in-handler LATCH, which the reset above missed until it was
    // audited. It is not a disposition, so it does not read as one -- but
    // notes_deliver_at_el0_return returns early on it, ABOVE both the phenotype
    // and handler_va branches, so a thread that execs from inside a note handler
    // carries the latch into the new image and that image never receives another
    // note. `kill` is the one exception, checked above the gate (the R2-F7 fix),
    // which is the only reason this was a deafness bug rather than an
    // unkillable-process bug.
    //
    // exec from a handler is an ordinary shape, not a contrivance: execve is
    // async-signal-safe and "catch the hangup, re-exec myself" is the standard
    // supervisor idiom.
    //
    // Clearing this ONE flag is the whole fix -- note_handling_name and the
    // note_saved_* block are unreachable while in_handler is false (the
    // invariant notes_noted_restore states when it deliberately leaves the name
    // buffer intact), so they need no separate scrub.
    self->in_handler = false;

    // main#243 F8: the set_tid_address slot names a VA in the OLD image. Linux
    // clears it in mm_release at exec; left alone, a new image that never calls
    // set_tid_address (a native image, or anything not musl-shaped) would get a
    // 4-byte zero stored at exit into whatever it mapped at that VA -- bounds-
    // checked, so contained, but a write the image never asked for.
    self->clear_child_tid = 0;

    // ARCH 8.8.3: a caught-note unwind claim is cleared only by the thread that
    // took it, at the tail of the call that took it. None should be held here:
    // exec runs alone, its peers exited through a call that cannot claim, and
    // execve is not a call a note interrupts. A claim left by a path that broke
    // that argument would have no owner in the new image and would refuse its
    // family's unwind in every wait, so the sub-field is cleared regardless.
    // A designation may be held (the walk can pick a thread in any call), and
    // the walk sets one under this thread's wait_lock, so both are cleared
    // under it: a designation made after the clear has its claim bit too.
    irq_state_t ws = spin_lock_irqsave(&self->wait_lock);
    __atomic_and_fetch(&p->note_caught, ~CAUGHT_CLAIM_MASK, __ATOMIC_RELEASE);
    __atomic_store_n(&self->note_claim, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&self->note_target, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&self->wait_lock, ws);

    // A frozen console read's unwind mark (cons.c) belongs to a read of the
    // outgoing image; carried across, it would make the new image's first
    // console read wait for a slot the single-reader guard should refuse.
    self->cons_frozen_unwound = false;

    // The queue survives and the dispositions just changed, so what is pending is
    // judged by the new image's (ARCH 8.8.3). A note the old image caught is the
    // default's now, and arms what a post now would.
    (void)notes_disposition_reread(p);
}

#ifdef KERNEL_TESTS
// Test hook. The precondition is unenforced here and therefore stated: `p` must have no live
// thread but `t` -- exec establishes that (proc_exec_claim, re-checked under
// g_proc_table_lock at the swap); the table is written without a lock, so
// driving this on a RUNNING Proc would interleave a whole-table reset with that
// Proc's own viv_sigtab_set. The test drives it on a Proc it built and never
// scheduled.
void proc_exec_drop_image_state_for_test(struct Proc *p, struct Thread *t, u32 pheno) {
    proc_exec_drop_image_state(p, t, pheno);
}
#endif

void proc_exec_replace(struct Proc *p, struct AddrSpace *nas, u32 new_pheno) {
    if (!p || p->magic != PROC_MAGIC) extinction("proc_exec_replace: bad Proc");
    if (!nas)                         extinction("proc_exec_replace: NULL address space");
    struct Thread *self = current_thread();
    if (!self || self->proc != p)
        extinction("proc_exec_replace: not the execing thread");

    // Every peer is EXITING: proc_exec_claim returned once this thread was the
    // only live one, and while the claim holds only a live thread could admit
    // another. Wait until each is freed: the new image starts as this thread
    // alone, with its whole thread budget, as Linux's de_thread leaves it.
    proc_wait_alone(p);

    struct AddrSpace *old;
    bool last;
    struct pts_wakes wakes = { .n = 0 };
    {
        irq_state_t s = proc_table_lock_acquire();
        // The single-thread precondition is re-checked HERE, inside the same
        // critical section as the swap, rather than trusted from the caller's
        // earlier probe. A peer cannot actually appear in between -- creating one
        // needs a running thread of this Proc and we are the only one -- but
        // proving that from the code, at the moment it matters, is cheaper than
        // asking a future reader to reconstruct it.
        irq_state_t ts = proc_threads_lock(p);
        bool alone = p->live_threads == 1 &&
                     __atomic_load_n(&p->thread_count, __ATOMIC_RELAXED) == 1;
        // The claim ends with the old image: nothing is left for it to doom,
        // and the new image may spawn. The new image's main thread is this
        // one, so it takes the pid as its tid (ARCH 7.3.4); its old tid is
        // retired. The old main has left the list (thread_count is 1; its
        // free may still be running on its reaper's CPU), so the pid names one
        // thread ON THE LIST, and every lookup of a thread by tid walks the
        // list under this lock (thread_reap.tla PidNamesOne).
        if (alone) {
            __atomic_store_n(&p->exec_task, NULL, __ATOMIC_RELEASE);
            self->tid = p->pid;
        }
        proc_threads_unlock(p, ts);
        if (!alone) {
            proc_table_lock_release(s);
            extinction("proc_exec_replace: a peer thread appeared");
        }
        pts_interaction_invalidate_locked(p, true, &wakes);
        // Latch every private ring shut before the image it was admitted against
        // stops being this Proc's. Infallible and leaf-only: the descriptors are
        // removed, and their waiters woken, by handle_close_on_exec outside this
        // lock -- nothing here may sleep or fail, because the swap below cannot
        // be unwound.
        handle_private_exec_latch(p);
        last = proc_leave_space_locked(p, nas, &old);
        proc_table_lock_release(s);
    }
    left_space_test_hook(p);
    pts_interaction_wake(&wakes);
    proc_vouchers_end(p);       // their numbers went with the old image

    // Design D (VIVARIUM 13.10.4): the ONE store of the new image's phenotype,
    // here in the infallible commit region and nowhere earlier. Before the
    // swap above the load could still fail and return the caller to its OLD
    // image, which must keep decoding its own calls under its own ABI (review
    // F1 Leg B); after it, the new image is committed.
    //
    // What the ordering does and does not promise (audit F4). RELEASE orders
    // the accesses BEFORE this store (the address-space swap, the cloexec
    // sweep) ahead of it for an ACQUIRE reader; it says nothing about the
    // signal reset BELOW, whose plain and RELAXED stores a lock-free
    // cross-Proc reader (notes.c's SIG_IGN hook, the default-disposition
    // query, the ^Z fan) may observe before OR after this one. So all four
    // (phenotype, reset-state) combinations are observable, and each is a
    // legitimate state of ONE image: (NATIVE, either) -- the sigtab is never
    // consulted for a native Proc; (LINUX, reset table) -- reads as
    // all-SIG_DFL, the new image's own initial state; (LINUX, old table) --
    // the old image's dispositions, the latitude POSIX gives a sigaction
    // racing a signal already in flight (the standing rule for this Proc's
    // sigtab, above). The note MASK is not a cross-Proc concern at all: it is
    // re-read by this thread's own EL0-return scan under its final value, and
    // a note deferred by the old mask is released by the clear. No note is
    // lost, doubled, or mis-tabled in any combination. An earlier version of
    // this comment claimed the store kept the (phenotype, mask) pair
    // coherent for cross-Proc readers; a RELEASE store cannot order a later
    // write, so it did not, and it never needed to. RELEASE stays: it is
    // free, and it keeps the commit above visible to an ACQUIRE reader of the
    // phenotype.
    __atomic_store_n(&p->phenotype, new_pheno, __ATOMIC_RELEASE);

    // Every cross-Proc reader of `->as` resolves its target under
    // g_proc_table_lock. /ctl/procs finishes with it inside that walk, so after
    // the section above it is not holding `old`. /proc/<pid>/maps, the weft
    // reaper and /proc/<pid>/mem (when it found the space's lock busy) PIN the
    // space they found there and use only that pointer afterwards, never
    // re-reading ours: the pin keeps the descriptor and its page table past the
    // drop below. maps reads and the reaper unmaps under `old`'s lock, which the
    // drain takes too, so each sees the list whole or drained (and the reaper,
    // finding the drain's quiesce flag, does not unmap at all); mem only takes
    // and releases that lock, then resolves the Proc afresh. That is what makes
    // the drop safe rather than a race.

    // If this Proc's reference to the outgoing address space was the last,
    // addrspace_destroy drains the VMA list -- dropping each Burrow's mapping ref,
    // which is what actually frees the old image's anonymous pages and releases its
    // Image-cache text -- and destroys the page table.
    //
    // "If it was the last" is load-bearing rather than pedantic, and the case is
    // the ordinary one rather than an exotic corner: a vfork child execs while
    // its parent is suspended on exactly this address space, which is what
    // posix_spawn does every time. Until L-3 this call site drained the list
    // itself, unconditionally, which would have unmapped the parent.
    //
    // The image's devices go with it, as they do at death (RW-7 R3-F1). A driver's
    // DMA buffer whose fd it closed after mapping it is held only by that mapping,
    // so the drain frees it while the device it was handed to may still be armed,
    // and the device then writes into recycled memory. Death's two walks run
    // before the drain: (a) over the handle table here, when our drop is the last
    // (which is when the drain frees anything; a holder that remains -- a vfork
    // parent, an RFMEM sibling, a sibling not yet reaped -- keeps the mappings),
    // and (b) over `old` inside addrspace_destroy. Deciding by the drop itself,
    // rather than by reading the count first, keeps a sharer's concurrent reap
    // from taking the last reference after we read 2. sys exec sweeps the
    // close-on-exec descriptors after this function returns, so walk (a) still
    // sees the ones about to close.
    //
    // It is death's reset, so a device whose descriptor survives into the new image
    // arrives reset: a virtio-mmio device initializes again from status 0, and a PCI
    // function is revoked (pci_quiesce is terminal), and its claim frees for a new
    // one only once the new image has closed that descriptor and every IRQ
    // descriptor of the function and no hostmem client still maps one of its
    // BARs.
    if (last) {
        int reset = quiesce_fd_devices(p->handles);
#ifdef KERNEL_TESTS
        __atomic_fetch_add(&g_exec_device_resets, (u64)reset, __ATOMIC_RELEASE);
        __atomic_store_n(&g_exec_walk_a_seq, addrspace_teardown_stamp(), __ATOMIC_RELEASE);
#else
        (void)reset;
#endif
        addrspace_destroy(old);
    }

    // POSIX: a successful exec resets the caught-signal dispositions to default
    // (an inherited handler would be an address in an image that no longer
    // exists). The note QUEUE survives -- pending notes are the process's, not
    // the image's -- and so does the fd-shaped delivery path; only the
    // registered handler entry points go. The sigtab is reset IN PLACE, never
    // freed here (#254: cross-Proc readers reach `p->sigtab` lock-free, so the
    // object is immortal per Proc; proc_free is the only free), and WHAT resets
    // is phenotype-conditional -- both live in proc_exec_drop_image_state.
    proc_exec_drop_image_state(p, self, new_pheno);

    // L-7 F2: hardware breakpoints and watchpoints are addresses in the OLD
    // image, for exactly the reason the handler entry points above are. Nothing
    // else disarms them -- debug_hw lives until proc_free -- and
    // hwdebug_switch_in re-arms unconditionally from bp_count/wp_count at every
    // context switch, so a surviving slot fires on whatever now occupies that VA
    // and delivers a stop in a program the debugger never set a breakpoint in.
    // The ATTACHMENT survives (Linux keeps it too: begin_new_exec calls
    // flush_ptrace_hw_breakpoint, which clears the slots, not the tracer); only
    // the per-image slots go. Cleared under the same single-thread guarantee as
    // the sigtab -- the debugger can only have armed these while the target was
    // fully-stopped, and we are the only live thread.
    if (p->debug_hw) {
        hwdebug_bp_clear_all(p->debug_hw);
        hwdebug_wp_clear_all(p->debug_hw);
    }
    __atomic_store_n(&self->debug_ss_armed, false, __ATOMIC_RELEASE);

    // TLS is per-image: musl's __pthread_self reads TPIDR_EL0, and a value
    // pointing into the old image's thread-control block would be read as a live
    // pointer by the new one. Written under the same IRQ mask as the TTBR0 swap
    // above, for the same reason -- context.S saves the LIVE tpidr_el0 into ctx
    // at switch-out, so a preemption between the two writes would resurrect it.
    {
        irq_state_t s = spin_lock_irqsave(NULL);
        self->ctx.tpidr_el0 = 0;
        __asm__ __volatile__("msr tpidr_el0, xzr" ::: "memory");
        spin_unlock_irqrestore(NULL, s);
    }

    // FP/SIMD is per-image too, and here the hardware is what matters: we are
    // returning to EL0 through the exception frame, not through a context
    // switch, so zeroing ctx.fp_v alone would leave the LIVE V registers (and,
    // more consequentially, FPCR's rounding mode and trap enables) carrying the
    // old image's state into the new one. Restoring from a zeroed area sets both
    // halves at once; the next switch-out then saves the zeroed hardware back
    // into ctx, so the two cannot disagree.
    fp_restore_area(g_fp_zero_area);
}

// #91: the string-only wrapper. The kill / legate / debugger callers keep the
// boolean status they always had (msg=="ok" -> 0, else 1; a NULL msg becomes
// "killed" inside the core -> 1, correct for a kill). The two real-code callers
// (SYS_EXIT_GROUP and exits_code's live-peers cascade) call the _code core
// directly with the true exit byte.
void proc_group_terminate(struct Proc *p, int sig, const char *msg) {
    int code = (msg && msg[0] == 'o' && msg[1] == 'k' && msg[2] == 0) ? 0 : 1;
    group_terminate(p, code, sig, msg, false);
}

static void group_terminate(struct Proc *p, int code, int sig, const char *msg,
                            bool kill) {
    if (!p || p->magic != PROC_MAGIC) return;   // fail-safe; caller validates
    if (p == g_kproc) return;   // #809 P3a: kproc runs at EL1 + never group-exits
    if (!msg) msg = "killed";

    // Menagerie build-arc step 5 / #160: revoke this Proc's hardware allowance
    // as the FIRST teardown step (I-34). For a warden-spawned driver this is
    // the DeviceRemoved revoke -- folding it here makes "killgrp the driver"
    // revoke-then-terminate atomically, so an in-flight SYS_*_CREATE racing the
    // removal observes `revoked` at its CreateCommit re-check and aborts
    // (allowance.tla revoke_race), rather than slipping a fresh MMIO/IRQ/DMA
    // handle through onto a device that is gone. NULL-safe (a non-driver Proc
    // has no allowance -> no-op), so this is universal + harmless. Lock order:
    // we hold g_proc_table_lock here; proc_revoke_allowance takes al->lock (a
    // near-leaf), so g_proc_table_lock -> al->lock is the new, acyclic edge.
    proc_revoke_allowance(p);

    // ARCH 7.3.1: the claim is written under p->threads_lock as well as the
    // caller's g_proc_table_lock, so a reader holding either reads it exactly
    // -- the spawn admit and the exit decision hold only the former, rfork's
    // refusal and the orphan rule only the latter. The death-wake walk below
    // needs the same lock.
    irq_state_t ts = proc_threads_lock(p);

    // Flag the Proc for group termination. Set-once via CAS: the first
    // caller's msg wins; a racing second group-terminate (two threads both
    // exit_group, or exit_group racing a kill) is a no-op for the flag but
    // still re-runs the wake + kick below (idempotent). __ATOMIC_RELEASE so a
    // peer's __ATOMIC_ACQUIRE load at its die-check sees a fully-published msg.
    const char *expected = NULL;
    bool        first    = false;
    if (__atomic_compare_exchange_n(&p->group_exit_msg, &expected, msg,
                                    false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        // #91: record the companion exit code EXACTLY ONCE, in the set-once
        // winner branch, so group_exit_code always corresponds to the winning
        // group_exit_msg. A plain store: threads_lock, held here, is the
        // ordering vs thread_exit_self's read, which holds it too. A racing
        // loser (a second exit_group, or a kill racing the exit) writes
        // NEITHER field, so no torn (msg, code) pair can be observed.
        // gcpark-b: the signal is the same claim's third field.
        p->group_exit_code = code;
        p->group_term_sig  = (u8)sig;
        first = true;
    }
    // A kill that finds the Proc already terminating -- its group exiting, or
    // its last thread in the final close of an exits() -- forces that close
    // (ARCH 7.9.1 part B). A confined Proc's is forced by whatever ends it from
    // outside, at once: the server it would wait for can be itself, and nobody
    // else would kill it again. Published before the wake below, so the closing
    // thread re-checks into it (register-then-observe, I-9).
    bool ended = sig == NOTE_SIG_KILL && proc_confined(p);
    if (ended ||
        (kill && (!first || (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) &
                             PROC_FLAG_EXIT_CLOSING))))
        __atomic_or_fetch(&p->proc_flags, PROC_FLAG_EXIT_CLOSE_FORCED,
                          __ATOMIC_RELEASE);

    // The death wake: every futex sleeper and every Rendez sleeper of p
    // returns to its die-check. After the flag set, so a peer that registers
    // after the walk re-observes the flag (register-then-observe; I-9).
    proc_death_wake_locked(p);
    proc_threads_unlock(p, ts);

    // Kick any peer RUNNING in userspace on another CPU so it traps + hits its
    // IRQ-from-EL0 die-check without waiting for a timer tick (Linux
    // kick_process). Broadcast to other online CPUs (rare path; <= ncpus-1
    // IPIs); a CPU not running a peer of p simply no-ops its die-check. The
    // periodic preemption timer is the floor if the IPI is somehow missed.
    smp_resched_others();
}

void proc_group_terminate_code(struct Proc *p, int code, const char *msg) {
    group_terminate(p, code, 0, msg, false);
}

void proc_group_kill(struct Proc *p) {
    group_terminate(p, 1, NOTE_SIG_KILL, "killed", true);
}

void el0_return_die_check(void) {
    // NO interrupt-state assert here. Every EL0 path calls it masked -- the
    // EL0-return tail (both lower-EL vectors and every first entry since
    // thread-model C7), the birth tail, and the notes leg's re-pass -- but the
    // kernel tests call it from kernel-entry threads with IRQs on. The
    // property belongs to the PATH: el0_return_stop_check and the notes leg
    // assert it on the way to KERNEL_EXIT under an INHERITED mask.
    struct Thread *t = current_thread();
    if (!t || t->magic != THREAD_MAGIC) return;
    struct Proc *p = t->proc;
    if (!p || p->magic != PROC_MAGIC)   return;

    // #361 (audit-360 F2): no lock is legally held across the kernel->EL0
    // boundary, so a nonzero preempt count here is definitionally a leak (a
    // counted acquire whose release went through the raw variant, or none at
    // all). Undetected it pins this CPU non-preemptible forever -- the sched()
    // assert needs a sleep, and a CPU-bound EL0 loop never sleeps. Checked
    // FIRST: the die path below calls thread_exit_self -> sched(), which would
    // report the leak as a misleading "lock-across-sleep". Runs on every EL0
    // return (sync, IRQ, and each thread's first entry; vectors.S). One load
    // on an already-hot line + a predictable branch.
    if (t->preempt_count != 0u)
        sched_report_el0_leak();

    // A-4a (I-25) trigger 2: legate scope time-expiry. Cheap guard FIRST -- the
    // common case is not-a-legate (scope_id == 0), which short-circuits before
    // any timer read or lock. If this Proc is in a legate scope whose deadline
    // has passed, tear down the ENTIRE scope INCLUDING self (except = NULL):
    // proc_group_terminate flags each member's group_exit_msg, and the
    // fall-through check below then observes self's own flag and self-terminates
    // (so the elevated ROOT never executes more EL0 work past valid_until). This
    // tail is LOCKLESS, so the lock-TAKING proc_for_each is correct here (unlike
    // exits()'s already-locked walk). Re-entrant-safe: once flagged, a second
    // expiry pass is a CAS no-op. scope_id read ACQUIRE (pairs with
    // proc_become_legate's RELEASE); valid_until is its coherent companion.
    u32 scope = __atomic_load_n(&p->legate_scope_id, __ATOMIC_ACQUIRE);
    // IM-2: the deadline is loaded atomically -- a peer thread's FURTHER redeem
    // (proc_become_legate) may be shortening it concurrently.
    u64 until = (scope != 0u)
              ? __atomic_load_n(&p->legate_valid_until, __ATOMIC_RELAXED) : 0u;
    if (scope != 0u && until != 0u && timer_now_ns() > until) {
        struct legate_teardown_ctx tctx = { .scope_id = scope, .except = NULL };
        proc_for_each(legate_teardown_cb, &tctx);
    }

    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) != NULL ||
        proc_exec_dooms(p, t)) {
        // The Proc is group-terminating, or another thread's exec holds it
        // (ARCH 7.3.3); self-terminate. thread_exit_self
        // marks self EXITING and, if this is the last live Thread, transitions
        // the Proc to ZOMBIE with the recorded group_exit_msg status (never an
        // exec's victim: the execer stays live until it swaps). NEVER
        // returns (sched() away) -- so on the sync tail the subsequent
        // notes_deliver is skipped, and on the IRQ tail the eret is never
        // reached (#713-safe: no interruptible ELR-set..eret window is entered
        // on the die path).
        thread_exit_self();
    }

    // ARCH 8.8.2 (vote 35): a committed death ends the Proc by the note it names,
    // before this tail stops or delivers a note.
    const char *committed = notes_death_committed(p);
    if (committed) exits_note(committed);
}

// =============================================================================
// 8a-1b-beta: the debugger stop / resume state machine (I-39; specs/debug_stop.
// tla). Composes with the death path (#811/#68) -- the most bug-prone lineage in
// the tree -- so DeathWinsOverStop is load-bearing: the EL0-return tail runs this
// stop-check AFTER el0_return_die_check, and this loop re-checks group death on
// every wake, so a kill/exit_group racing the stop terminates the thread here,
// never eret-ing to EL0.
// =============================================================================

// The park wake-cond (specs/debug_stop.tla RegisterObserve; PTY-1f widens it
// to specs/pty_stop.tla's stopOwners): proceed when BOTH stop owners have
// cleared -- the debugger's resume clears debug_stop_req, a job-control
// resume clears job_stop_req, and a thread woken by EITHER resume re-checks
// this cond and re-parks while the OTHER owner still holds (the per-owner
// clear; a tty:cont can never run a debugger-stopped thread --
// StopCompatI39 / BUGGY_DOUBLE_STOP). Death ends the park too:
// sleep_death_only returns SLEEP_INTR on it, and this cond itself reads true
// in a dying group (proc_stop_requested answers false once group_exit_msg is
// set), which is the ONLY way an exit-close closer's nested park ends on
// death -- its sleep sees no death (DEBUG-FS-DESIGN 5g). So it must stay the
// park predicate, never the owners' flags alone:
// rendez.exit_close_park_ends_on_death fails if it is narrowed.
// el0_stop_park's loop terminates on either.
static int stop_park_wake_cond(void *arg) {
    const struct Proc *p = (const struct Proc *)arg;
    return !proc_stop_requested(p);
}

// The park both EL0-entry stop legs share: the EL0-return tail's stop-check
// below, and the birth park of a held spawn (DEBUG-FS-DESIGN 5f). They differ
// only in what may hold the thread, so `wake_cond` names it: true once nothing
// does (stop_park_wake_cond -- both stop owners clear; birth_park_wake_cond --
// the birth hold as well). Returns only to proceed -- into the notes leg on the
// synchronous and birth tails, which park before they deliver, or to the eret on
// the IRQ tail (DEBUG-FS-DESIGN 4.2); group death does not return. A latched
// interrupt does neither: the thread stays parked, and meets the note as the
// park returns, or on the IRQ tail at its next checkpoint (DEBUG-FS-DESIGN 5g).
// The stop park's death check: group death and an exec's doom end the thread,
// a committed death (ARCH 8.8.2) ends the Proc by the note it names. A resume
// lets a parked thread go on to the eret, so the park must meet a commit that
// landed after the tail's die check, as it meets group death.
static void el0_stop_park_death(struct Thread *t, struct Proc *p) {
    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) != NULL ||
        proc_exec_dooms(p, t)) {
        t->debug_trapframe = NULL;   // 8a-1c holotype F2: don't die with a dangling frame pointer
        thread_exit_self();          // noreturn
    }
    const char *committed = notes_death_committed(p);
    if (committed) {
        t->debug_trapframe = NULL;
        exits_note(committed);       // noreturn
    }
}

static void el0_stop_park(struct exception_context *ctx, struct Thread *t,
                          struct Proc *p, int (*wake_cond)(void *)) {
    // 8a-1c: publish the EL0-entry trapframe pointer (== the current SP at the
    // vector tail; see thread.h debug_trapframe) so /proc/<pid>/regs reads THIS
    // entry's saved GPR frame -- its kstack offset is not fixed. Set BEFORE the
    // park; a concurrent debug reader only trusts it once the thread is parked
    // (rendez_blocked_on == &debug_rendez + on_cpu==false), which happens below.
    t->debug_trapframe = ctx;

    for (;;) {
        // DEATH WINS (DeathWinsOverStop). A group termination (kill /
        // SYS_EXIT_GROUP / a multi-thread interrupt-terminate, all via
        // proc_group_terminate) that races the stop terminates the thread HERE
        // -- thread_exit_self is el0_return_die_check's core (noreturn), so we
        // never eret to EL0. Re-checked at the top every iteration: a death
        // flagged while we were parked woke debug_rendez (proc_group_terminate's
        // cascade reads rendez_blocked_on == &debug_rendez under wait_lock), so
        // we resume here and die rather than re-parking. group_exit_msg is the
        // model's `gflag`. An exec by another thread kills a parked thread the
        // same way (ARCH 7.3.3); its claim woke debug_rendez too. A committed
        // death wakes no park itself; the group termination its committer runs
        // at its own tail does.
        el0_stop_park_death(t, p);

        // Resumed (specs/debug_stop.tla ResumeThread -> proceed): start / detach
        // / ctl-fd close cleared the debug flag via proc_debug_resume, AND/OR
        // the job-control resume (tty:cont / SYS_TTY_CONT / the F8-orphan
        // paths) cleared the job flag -- BOTH owners must be clear to proceed
        // (pty_stop.tla stopOwners = {}; a woken thread whose OTHER owner
        // still holds re-parks below -- the per-owner clear). Each clear is a
        // RELEASE ordered before its cascade's per-peer wake (the I-9 close).
        // At the birth park the hold must be clear too (5f).
        // Proceed to the eret. (Also the fast-path re-observe under no death.)
        if (wake_cond(p)) {
            // Death re-checked AFTER the wake condition (specs/debug_stop.tla
            // BUGGY_NO_DEATH_RECHECK). The EXITKILL release terminates the
            // group and only then clears the stop, and a start after a kill
            // clears after the kill, so a thread that passed the check above
            // just before the terminate reads the cleared flags here. The
            // terminate is ordered before the clear wake_cond ACQUIRE-read
            // (both RELEASE), so this load sees it: a dying thread never erets.
            // A committed death reads as no stop at all (proc_stop_requested),
            // so a parked thread that wakes under one ends here too.
            el0_stop_park_death(t, p);
            // 8a-2b-2 (specs/debug_step.tla Tail->stepping): a step-resume arms the
            // arm64 SS machine in the frame the eret restores -- SPSR.SS (bit 21) =
            // active-not-pending, so exactly ONE EL0 instruction executes before
            // the EC 0x32. MDSCR.SS is armed per-thread by hwdebug_switch_in (so it
            // survives a mid-step migration); this sets the frame's SPSR.SS. `ctx`
            // is the on-stack trapframe the KERNEL_EXIT eret restores from (== SP).
            // A step-resume is IRQ-masked from here to the eret (KERNEL_EXIT masks
            // DAIF), so no preempt lands between arming SPSR.SS and the eret.
            if (t->debug_ss_armed && ctx)
                ctx->spsr |= SPSR_EL1_SS;
            t->debug_trapframe = NULL;   // 8a-1c: no longer parked -> stop pointing at the (about-to-be-live) frame
            return;
        }

        // Park (specs/debug_stop.tla Acquire+RegisterObserve). The sleep
        // registers rendez_blocked_on = &t->debug_rendez under t->wait_lock,
        // re-checks wake_cond under wait_lock+r->lock (serialized against BOTH
        // resumes' clear-before-walk -- the register-then-observe I-9 close),
        // and returns on group death: SLEEP_INTR, or SLEEP_OK when wake_cond
        // already reads true (stop_park_wake_cond does in a dying group);
        // either way the loop's death check fires next iteration. Only a
        // resume or death wakes it: the latch, caught-note and stop walks pass
        // a thread on its own debug_rendez by, a stray wake is absorbed, and a
        // latched note stays queued until the stop clears (DEBUG-FS-DESIGN 5g;
        // ParkEndsOnlyInDeath). The rendez
        // is THIS thread's own (single-waiter
        // -- a multi-thread target parks each thread on its own debug_rendez,
        // never a shared one).
        (void)sleep_death_only(&t->debug_rendez, wake_cond, p);
    }
}

void el0_return_stop_check(struct exception_context *ctx) {
    // ARCH 8.12. THE #713 GUARD. KERNEL_EXIT installs ELR/SPSR and erets under
    // an INHERITED mask, so every leg of an EL0-return tail runs masked and each
    // tail's LAST C call asserts it (DEBUG-FS-DESIGN 4.2): this check, then the
    // notes leg after it on .Lel0_return, which asserts again and calls this
    // once more to park for a stop that leg applied. That is
    // the one surviving #713-class window
    // that does not mask locally; #713 was the year-long AEGIS corruption,
    // 3-13% of boots, never at -smp 1.
    //
    // Since syscall bodies run with interrupts ON, this is the assert that
    // catches an unmask leaking past syscall_dispatch's re-mask -- the single
    // way this chunk could resurrect it.
    ASSERT_IRQS_MASKED("an EL0-return tail runs masked to KERNEL_EXIT, "
                       "which inherits its mask (#713)");
    struct Thread *t = current_thread();
    if (!t || t->magic != THREAD_MAGIC) return;
    struct Proc *p = t->proc;
    if (!p || p->magic != PROC_MAGIC)   return;

    // Fast path: no stop pending from EITHER owner -- the overwhelmingly common
    // case. Two ACQUIRE loads off one already-hot cache line (job_stop_req
    // occupies debug_stop_req's pad slot) + a predictable not-taken branch. The
    // ACQUIRE pairs with proc_debug_stop_deliver's / proc_job_stop's RELEASE
    // sets (specs/debug_stop.tla: the tail observes a set sflag; PTY-1f: the
    // job owner rides the same tail). The birth hold is deliberately not read
    // here: it can only be set before a thread's first instruction, and the
    // birth park is the one place that consults it (DEBUG-FS-DESIGN 5f). The
    // owners' flags, not the park predicate: proc_stop_requested reads false in
    // a dying group, which would send a thread killed since the die check
    // straight to the eret; the park's own death check ends it instead.
    if (!proc_stop_owned(p))
        return;

    el0_stop_park(ctx, t, p, stop_park_wake_cond);
}

// The birth park's wake condition (DEBUG-FS-DESIGN 5f): the birth hold AND both
// stop owners clear. The hold is read FIRST, with ACQUIRE. A conversion stores
// debug_stop_req (proc_debug_stop_deliver) and only then clears the hold, both
// RELEASE, so a read that sees the hold cleared also sees the stop -- the park
// can never observe neither and let a held child run. Reading the stop flags
// first would lose exactly that.
static int birth_park_wake_cond(void *arg) {
    const struct Proc *p = (const struct Proc *)arg;
    if (__atomic_load_n(&p->debug_birth_hold, __ATOMIC_ACQUIRE) != BIRTH_HOLD_NONE)
        return 0;
    return !proc_stop_requested(p);
}

void el0_birth_frame_init(struct exception_context *ctx, u64 entry, u64 sp) {
    // Every field zero first, so every GPR the eret loads is zero -- the
    // guarantee userland_enter's register sweep gives a fresh image: no kernel
    // register state crosses into EL0.
    u8 *b = (u8 *)ctx;
    for (size_t i = 0; i < sizeof(*ctx); i++)
        b[i] = 0;
    ctx->elr  = entry;   // the image's first instruction
    ctx->spsr = 0;       // EL0t, DAIF clear: userland_enter's SPSR exactly
    ctx->sp   = sp;      // SP_EL0
}

VISIBLE_IF_KERNEL_TESTS
void proc_birth_hold_mark_parked_locked(struct Proc *p);

void el0_birth_park(struct exception_context *ctx) {
    // The #713 guard, for the tail's reason: userland_enter_held masked before
    // entering the birth tail, which runs masked to KERNEL_EXIT; the notes leg
    // after this park asserts it again as the tail's last call.
    ASSERT_IRQS_MASKED("the birth tail runs masked to KERNEL_EXIT, "
                       "which inherits its mask (#713)");
    // Extinct rather than return: the tail can skip a stop for a corrupt
    // thread, but here a return erets a held child.
    struct Thread *t = current_thread();
    if (!t || t->magic != THREAD_MAGIC)
        extinction("el0_birth_park: corrupt thread");
    struct Proc *p = t->proc;
    if (!p || p->magic != PROC_MAGIC)
        extinction("el0_birth_park: corrupt proc");

    // The arrival: UNBORN -> PARKED releases the spawner's birth wait. A no-op
    // when the hold was released or converted before the child got here. The
    // thread is not yet registered on its rendez, so a debugger's stop can land
    // before it is; the stop's own wait covers that, because it waits for the
    // park to settle (5e).
    irq_state_t s = proc_table_lock_acquire();
    proc_birth_hold_mark_parked_locked(p);
    proc_table_lock_release(s);

    // Group death never returns from the park, and a latched interrupt does not
    // end it: a held child stays held until it is released, or converted and
    // resumed, and meets the note in the notes leg that follows this park
    // (DEBUG-FS-DESIGN 4.2, 5g).
    el0_stop_park(ctx, t, p, birth_park_wake_cond);
}

bool thread_stop_requested(const struct Thread *t) {
    return t->proc && !t->stop_held && proc_stop_requested(t->proc);
}

// 8c-2 stop-of-a-sleeper (DEBUG-FS-DESIGN 5c.2): the nested stop park a
// blocking sleep()/tsleep() detours into when a stop is pending on the
// caller's Proc -- a debugger stop OR (PTY-1f) a job-control stop; the detour
// gate reads proc_stop_requested's disjunction. This is el0_return_stop_-
// check's park reached from a blocking syscall instead of the EL0-return tail
// -- sleep on THIS thread's own debug_rendez until BOTH owners clear
// (stop_park_wake_cond), then return SLEEP_OK so the caller re-checks its
// ORIGINAL wait condition and re-blocks in place (the syscall is preserved on
// the stack; no unwind, no restart). Returns SLEEP_INTR when the Proc starts
// group-terminating while stop-parked, so the caller unwinds and the thread
// dies at its EL0-return tail: DEATH WINS over a stop, exactly as at the tail
// (pty_stop.tla DeathWinsOverJobStop on the job axis). SLEEP_OK can also mean
// the group is dying: a death published before the park's first cond read,
// which the caller's own die-check meets on its re-check, or an exit-close
// closer, whose sleeps and die-checks see no death (5g) and which carries on
// with its close. The park is death-only:
// a latched interrupt waits for the stop to clear, and the caller's own wait,
// re-checking then, unwinds for it if it is one that does (DEBUG-FS-DESIGN
// 5g). A committed death (ARCH 8.8.2) reads as the stop cleared, and the group
// termination its committer runs at its own tail is the wake. sleep()'s `r != &debug_rendez` detour gate skips the
// stop-check for this nested park (r == debug_rendez here), so there is no
// recursion. specs/debug_stop.tla: the sleeper's register-then-observe park
// (StopWakesSleeper -> the handshake -> "stopped"); NoLostStop +
// DeathWinsOverStop + the EventuallyStopSettles liveness.
int proc_stop_sleeper_park(struct Thread *t) {
    // t is always current_thread() (magic-validated by sleep() before the detour
    // reaches here), so a corrupt t is a real invariant violation -- extinct
    // rather than return SLEEP_OK, which would make the sleep() detour re-invoke
    // this on the same corrupt t forever (a busy livelock). Matches sleep()'s own
    // "corrupted current" guard. (8c-2 close F3.)
    if (!t || t->magic != THREAD_MAGIC)
        extinction("proc_stop_sleeper_park: corrupt thread");
    return sleep_death_only(&t->debug_rendez, stop_park_wake_cond, t->proc);
}

// The stop-delivery wake cascade, shared by BOTH stop owners (the debugger's
// proc_debug_stop_deliver and PTY-1f's job stop): wake every SLEEPING peer so
// it returns from its blocking sleep()/tsleep(), re-observes the now-set stop
// flag under its wait_lock, and DETOURS to park on its own debug_rendez
// (8c-2 stop-of-a-sleeper, DEBUG-FS-DESIGN 5c.2 -- the multi-thread-Go-target
// fix: an idle futex-parked M never reaches the EL0-return tail on its own).
// This is proc_group_terminate's death-wake cascade: the per-peer wait_lock rendez
// wake for every blocking sleep, a futex (torpor) waiter among them. It sets no
// futex mark, so that waiter's cond stays false and it reparks with its wait and its
// original deadline (#19: a completed wait here made a time::sleep job "finish" the
// instant fg resumed it). The caller's RELEASE
// store of its stop flag happens-before each wake AND before each peer's
// wait_lock acquire here, so the woken sleeper's ACQUIRE-read of the flag
// under its wait_lock observes the stop -- no stop-wake is lost between the
// wake and the sleeper's detour re-park (register-then-observe, I-9;
// specs/debug_stop.tla StopWakesSleeper). A RUNNING peer reads NULL
// rendez_blocked_on and is skipped -- it stops at its tail via the IPI kick.
// A peer already in its stop park is skipped too: a second stop changes nothing
// the park waits on (a resume or group death ends it, and each wakes it
// itself), so the wake could only be absorbed, with the cost the latch walk's
// skip describes (proc_interrupt_terminate_wake). wakeup() re-validates
// r->waiter under r->lock, so a peer already woken is
// a safe no-op; wait_lock held across wakeup pins a torpor waiter's stack
// rendez. LOCK CONTRACT: caller holds p->threads_lock (pins p->threads); order
// threads_lock -> wait_lock -> (wakeup: r->lock). The EL0-running-peer IPI kick
// is SEPARATE (smp_resched_others below) -- it is group-GLOBAL (a broadcast to
// every online CPU), so a fan-out over N members issues it ONCE after the walk
// (audit F2), not per-member.
static void proc_stop_wake_sleepers_locked(struct Proc *p) {
    ASSERT_TL_HELD(p);
    for (struct Thread *peer = p->threads; peer; peer = peer->next_in_proc) {
        irq_state_t ws = spin_lock_irqsave(&peer->wait_lock);
        struct Rendez *r = peer->rendez_blocked_on;
        if (r && r != &peer->debug_rendez) wakeup(r);
        spin_unlock_irqrestore(&peer->wait_lock, ws);
    }
}

// The full single-target cascade: wake this Proc's sleepers, then kick any
// peer RUNNING at EL0 on another CPU so it traps to its IRQ-from-EL0 tail
// (0x480 -> el0_return_stop_check) and parks without waiting for a timer tick
// (broadcast; the periodic tick is the floor if an IPI is missed --
// proc_group_terminate step (4)'s proven delivery vehicle). Used by the
// single-target debugger deliver. The per-member job-stop fan uses
// proc_stop_wake_sleepers_locked + one trailing smp_resched_others (F2).
static void proc_stop_wake_cascade_locked(struct Proc *p) {
    proc_stop_wake_sleepers_locked(p);
    smp_resched_others();
}

// proc_debug_cancel_steps_locked -- see proc.h. Under p->threads_lock, so
// p->threads is stable; the RELEASE store pairs with hwdebug_switch_in's and
// el0_return_stop_check's ACQUIRE reads of debug_ss_armed. (v1.0 arms only the
// focus thread, so this is usually a one-element clear.)
void proc_debug_cancel_steps_locked(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    ASSERT_TL_HELD(p);
    for (struct Thread *peer = p->threads; peer; peer = peer->next_in_proc) {
        __atomic_store_n(&peer->debug_ss_armed, false, __ATOMIC_RELEASE);
        peer->debug_stepover_va = 0;
    }
}

// The deliver's body: the caller holds g_proc_table_lock (debug_owner, the
// birth hold) and p->threads_lock (the walks, and the claim read exactly).
static bool proc_debug_stop_deliver_locked(struct Proc *p) {
    ASSERT_TL_HELD(p);

    // A dying Proc takes no new stop (DEBUG-FS-DESIGN 5g): death wins, so the
    // flag would serve no park and no report. The terminate's set-once CAS runs
    // under p->threads_lock, which the caller holds, so this read is exact.
    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) != NULL) return false;

    // Set the stop flag BEFORE the kick (the I-9 shape, mirror of
    // proc_group_terminate's flag-set-before-walk): a thread reaching the tail
    // after this store observes the set flag in its ACQUIRE load and parks. A
    // thread already heading to the tail (returning from a syscall/handler)
    // observes it too. RELEASE pairs with el0_return_stop_check's ACQUIRE.
    __atomic_store_n(&p->debug_stop_req, 1u, __ATOMIC_RELEASE);

    // A whole-Proc stop SUPERSEDES any in-flight single-step (8a-2c F1): a step
    // that a peer's bp/wp fire interrupted before its own EC 0x32 must not leave
    // debug_ss_armed set -> a spurious SPSR.SS armed into the NEXT resume -> an
    // unexpected one-instruction stop after a `continue`. Idempotent with the
    // normal step completion, which already cleared debug_ss_armed at its EC 0x32
    // (hwdebug_singlestep_from_el0) before reaching this deliver.
    proc_debug_cancel_steps_locked(p);

    // The 8c-2 sleeper-wake + EL0 IPI kick, shared with the PTY-1f job stop
    // (proc_stop_wake_cascade_locked above carries the full rationale).
    proc_stop_wake_cascade_locked(p);
    return true;
}

bool proc_debug_stop_deliver(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return false;
    if (p == g_kproc) return false;   // kproc is never debuggable (undebuggable at the gate too)
    irq_state_t ts = proc_threads_lock(p);
    bool ok = proc_debug_stop_deliver_locked(p);
    proc_threads_unlock(p, ts);
    return ok;
}

// proc_debug_fault_stop -- see proc.h. The EC-path (hardware fire) counterpart
// of proc_debug_stop_deliver: it takes g_proc_table_lock so it serializes with a
// concurrent detach / ctl-fd close (devproc_debug_walk_cb / devproc_debug_release
// _cb, which clear debug_owner + the hw table + proc_debug_resume under the same
// lock) and delivers the stop ONLY while a debugger still owns the slot. That
// closes SA-1: a fire that raced a detach and set debug_stop_req AFTER the
// detach's resume cleared it would park the target with no debugger left to
// resume it (specs/debug_stop.tla StopImpliesOwned). The debug_owner read is a
// plain field read under the lock (the same discipline as attach/detach); a NULL
// owner (detached in the window) is reported as "not delivered" so the caller
// falls back to the benign STALE-arm path, and so is a dying Proc, which takes
// no new stop (its thread dies at the tail's die check). smp_resched_others()
// runs under the lock exactly as the ctl `stop` verb already does it
// (proc_for_each -> callback -> proc_debug_stop_deliver -> smp_resched_others).
bool proc_debug_fault_stop(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return false;
    if (p == g_kproc) return false;
    irq_state_t s = proc_table_lock_acquire();
    // The focus is threads_lock state, stored in the deliver's own hold.
    irq_state_t ts = proc_threads_lock(p);
    bool deliver = (p->debug_owner != NULL) && proc_debug_stop_deliver_locked(p);
    if (deliver) {
        // 8c-2 #95: the firing M becomes the debug-fs FOCUS, so
        // /proc/<pid>/{regs,kregs,kstack} + step report the M at the stop, not
        // main. Every bp/step/wp fire routes through here, so this one store covers
        // all three; cleared by proc_debug_resume. The `ct->proc == p` guard pins
        // "the focus is always a thread of p" AT THE STORE (#95-audit F2): the EC
        // handlers already pass `p == current->proc`, but a foreign current_thread()
        // -- e.g. a kproc-driven test fault_stop on a thread-less synthetic -- must
        // never become p's focus, so the reader's in-list validation stays
        // belt-and-suspenders, not the sole net.
        struct Thread *ct = current_thread();
        if (ct && ct->proc == p)
            __atomic_store_n(&p->debug_focus_thread, ct, __ATOMIC_RELEASE);
    }
    proc_threads_unlock(p, ts);
    proc_table_lock_release(s);
    return deliver;
}

void proc_debug_resume(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;

    // PTY-1f (pty_stop.tla ResumeDebug): this clears ONLY the debug owner.
    // A woken thread whose Proc is ALSO job-stopped re-checks the park cond
    // (both flags) and re-parks -- job_stop_req is proc_job_resume's to
    // clear, never this path's (the per-owner separation StopCompatI39 /
    // BUGGY_DOUBLE_STOP pin).

    // Clear the stop flag BEFORE the wake walk (specs/debug_stop.tla StartResume:
    // sflag' = FALSE armed before the wake). This is the register-then-observe
    // I-9 close mirrored on the CLEAR: a thread that registers on its debug_rendez
    // at the tail AFTER this walk re-observes the cleared flag under its wait_lock
    // (via the wait_lock release/acquire sync with this walk) and proceeds without
    // parking; a thread that registered BEFORE the walk is found + woken below.
    // The focus and the walk are threads_lock state (ARCH 7.3.1).
    irq_state_t ts = proc_threads_lock(p);
    __atomic_store_n(&p->debug_stop_req, 0u, __ATOMIC_RELEASE);

    // 8c-2 #95: the FOCUS is valid only for the stop we are leaving -- clear it so
    // the next stop re-establishes it (a bp/step/wp fire via proc_debug_fault_stop,
    // or a manual ctl `stop` which then reads NULL -> main). A resume implies the
    // target runs, so no debug-fs reader (fully-stopped-gated) observes a stale
    // focus after this.
    __atomic_store_n(&p->debug_focus_thread, NULL, __ATOMIC_RELEASE);

    // Wake every thread parked on its OWN debug_rendez -- the #811 death-cascade
    // shape (walk p->threads, per-peer wait_lock -> read rendez_blocked_on ->
    // wakeup), but waking ONLY debug-parked peers (rendez_blocked_on ==
    // &peer->debug_rendez), never a peer legitimately sleeping in a syscall.
    // wait_lock is held across wakeup (Option A, ARCH 8.8.1): it pins the peer so
    // its debug_rendez cannot be resumed + reused under the waker. Lock order
    // g_proc_table_lock (caller-held) -> threads_lock -> wait_lock -> (wakeup)
    // r->lock; acyclic (only the owner WRITES
    // rendez_blocked_on).
    for (struct Thread *peer = p->threads; peer; peer = peer->next_in_proc) {
        irq_state_t ws = spin_lock_irqsave(&peer->wait_lock);
        if (peer->rendez_blocked_on == &peer->debug_rendez)
            wakeup(&peer->debug_rendez);
        spin_unlock_irqrestore(&peer->wait_lock, ws);
    }
    proc_threads_unlock(p, ts);
}

// The birth hold (DEBUG-FS-DESIGN 5f). Once published by rfork_internal, the
// mark is written only here, under g_proc_table_lock, and every write wakes
// the parent's child_waiters: a held spawn waits there until the child is no
// longer UNBORN, and a write that did not wake it would strand that wait. The
// parent is alive through the wake because the lock is held (the
// proc_become_zombie_locked discipline). The wake is unconditional -- a
// spurious one costs the waiter a re-scan, while a test would be a second
// place that has to agree with the waiter about whether it is waiting.
static void proc_birth_hold_set_locked(struct Proc *p, u32 v) {
    __atomic_store_n(&p->debug_birth_hold, v, __ATOMIC_RELEASE);
    if (p->parent)
        proc_wake_or_owe(&p->parent->child_owed);
}

void proc_birth_hold_convert_locked(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (__atomic_load_n(&p->debug_birth_hold, __ATOMIC_RELAXED) == BIRTH_HOLD_NONE)
        return;
    // A conversion turns the hold into the stop just delivered. With no stop
    // pending there is nothing to turn it into, and clearing the hold would let
    // the child run, so it stands -- which also makes a conversion written
    // before its delivery visible as a hold that outlives the stop verb,
    // instead of an instant no test can catch. The clear is RELEASE, after
    // proc_debug_stop_deliver's store of debug_stop_req, and the birth park
    // reads the hold before the stop flags (birth_park_wake_cond), so a park
    // that observes NONE also observes the stop: it never sees neither.
    if (__atomic_load_n(&p->debug_stop_req, __ATOMIC_RELAXED) == 0)
        return;
    proc_birth_hold_set_locked(p, BIRTH_HOLD_NONE);
}

void proc_birth_hold_release_locked(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (__atomic_load_n(&p->debug_birth_hold, __ATOMIC_RELAXED) == BIRTH_HOLD_NONE)
        return;
    // Before proc_debug_resume's wake walk, so the woken thread observes NONE.
    proc_birth_hold_set_locked(p, BIRTH_HOLD_NONE);
}

VISIBLE_IF_KERNEL_TESTS
void proc_birth_hold_mark_parked_locked(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    if (__atomic_load_n(&p->debug_birth_hold, __ATOMIC_RELAXED) != BIRTH_HOLD_UNBORN)
        return;
    proc_birth_hold_set_locked(p, BIRTH_HOLD_PARKED);
}

static void proc_launcher_rule_locked(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC) return;
    for (struct Proc *c = p->children; c; c = c->sibling) {
        if (c->state != PROC_STATE_ALIVE) continue;
        if (__atomic_load_n(&c->debug_birth_hold, __ATOMIC_RELAXED) == BIRTH_HOLD_NONE &&
            !proc_confined(c))
            continue;
        // Idempotent over a child already dying (the set-once message), and
        // safe under this lock (the devproc_kill_walk_cb idiom). Its #811
        // cascade wakes the parked thread to die at the birth park's death
        // check; a child still in exec_setup dies at its next sleep or at the
        // birth tail's die-check.
        proc_group_terminate(c, NOTE_SIG_KILL, "launcher exited");
    }
}

// =============================================================================
// PTY-1f: the job-control stop (I-20 stop leg; PTY-DESIGN.md section 4;
// specs/pty_stop.tla). The SECOND stop owner beside the debugger's -- the
// SAME park (debug_rendez + el0_return_stop_check + the sleep/tsleep detour,
// whose predicate is proc_stop_requested's disjunction), its OWN flag
// (job_stop_req), per-owner set/clear (StopCompatI39 / BUGGY_DOUBLE_STOP).
// All helpers run under g_proc_table_lock (the fan-outs take it; the
// notes_post_pgrp precedent covers every nested edge: q->lock for the posts,
// wait_lock -> r->lock for the cascade, the poll-waiter list
// for the parent wake).
// =============================================================================

// Stop ONE member: set the job owner + latch the PTY-1e stop report + run the
// stop-delivery cascade + wake the parent's wait. Idempotent on an already-
// job-stopped Proc (a second Ctrl-Z on a stopped process is discarded --
// POSIX; the report latch is NOT re-armed). The report latches are mutated
// under g_proc_table_lock -- the same lock wait_pid_for's report arm consumes
// them under -- and each stop supersedes any unreported cont (latest-state
// reporting: a parent that never saw the cont sees only the current stop).
// A dying Proc takes no new stop (DEBUG-FS-DESIGN 5g; pty_stop.tla's StopJob is
// guarded ~gflag): death wins, and a stop report for a child about to become a
// zombie would be false. The terminate's set-once CAS runs under
// g_proc_table_lock (and m's threads_lock), so the check is exact. The sleeper
// walk takes m->threads_lock, one member at a time (ARCH 7.3.1).
// Returns true iff it stopped `m` (a fresh stop -- the caller issues ONE
// group-global reschedule IPI after the fan if any member stopped, F2).
static bool proc_job_stop_one_locked(struct Proc *m, const char *name) {
    if (!m || m->magic != PROC_MAGIC) return false;
    if (m == g_kproc) return false;   // the boot Proc is never a job-stop target
    if (__atomic_load_n(&m->group_exit_msg, __ATOMIC_ACQUIRE) != NULL) return false;
    if (notes_death_committed(m)) return false;     // its thread is on the way to the tail
    if (__atomic_load_n(&m->job_stop_req, __ATOMIC_ACQUIRE) != 0) return false;
    __atomic_store_n(&m->job_stop_req, 1u, __ATOMIC_RELEASE);
    m->stop_report = notes_stop_signal(name);
    m->cont_report_pending = false;
    irq_state_t ts = proc_threads_lock(m);
    proc_stop_wake_sleepers_locked(m);   // the IPI is hoisted to the fan (F2)
    proc_threads_unlock(m, ts);
    // The PTY-1e WAIT_UNTRACED edge: a parent parked in wait_pid_for
    // re-scans on any child_waiters wake (the latch was set above under the
    // SAME lock its re-scan takes -- register-then-observe holds exactly as
    // for the zombie wake).
    if (m->parent) proc_wake_or_owe(&m->parent->child_owed);
    return true;
}

#ifdef KERNEL_TESTS
static void (*g_job_resume_hook)(struct Proc *m);
static void (*g_job_behind_hook)(struct Thread *t);
void proc_job_hooks_for_test(void (*resume)(struct Proc *m), void (*behind)(struct Thread *t)) {
    __atomic_store_n(&g_job_resume_hook, resume, __ATOMIC_RELEASE);
    __atomic_store_n(&g_job_behind_hook, behind, __ATOMIC_RELEASE);
}
static void job_resume_test_window(struct Proc *m) {
    void (*fn)(struct Proc *) = __atomic_load_n(&g_job_resume_hook, __ATOMIC_ACQUIRE);
    if (fn) fn(m);
}
static void job_behind_test_window(struct Thread *t) {
    void (*fn)(struct Thread *) = __atomic_load_n(&g_job_behind_hook, __ATOMIC_ACQUIRE);
    if (fn) fn(t);
}
#else
static inline void job_resume_test_window(const struct Proc *m) { (void)m; }
static inline void job_behind_test_window(const struct Thread *t) { (void)t; }
#endif

// Resume ONE member: the job owner's OWN clear (pty_stop.tla ResumeJob) +
// the PTY-1e cont report + the debug_rendez wake walk. A member ALSO
// debugger-stopped is woken but re-parks on the still-set debug flag (the
// park cond checks both owners) -- a job resume can NEVER run a
// debugger-stopped thread (StopCompatI39; the BUGGY_DOUBLE_STOP
// counterexample is exactly a resume that clears both). No-op for a Proc
// that is not job-stopped (the cont note still gets posted by the fan-out;
// only the resume machinery is stop-gated).
static void proc_job_resume_one_locked(struct Proc *m) {
    if (!m || m->magic != PROC_MAGIC) return;
    // #240: BEFORE the not-stopped early return, never after. A cont aimed at
    // a target that has NOT yet stopped is not a no-op -- it is the whole
    // defect. Post-#15 a susp routed to a handler leaves a stop decision in
    // flight for the length of an EL0 handler; a cont arriving in that window
    // (the pts teardown's hup-then-cont, the PTY-1 close's named carrier-loss
    // rescue) finds job_stop_req still 0 and would fall out below, after which
    // SYS_NOTED(NDFLT) applies the stop the cont was meant to cancel and the
    // job strands. Disarming here is what the cont means in that state.
    __atomic_store_n(&m->susp_stop_armed, 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&m->job_stop_req, __ATOMIC_ACQUIRE) == 0) return;
    m->cont_report_pending = true;
    m->stop_report = 0;               // an unreported stop is superseded
    // Every sleeper and not only the parked: a wait that ends at a continue
    // (Thread.job_continued) can be one that the stop never reached, woken for it
    // and back in its sleep before it looked. For any other the wake is a hint.
    // The marks go before the stop is lifted: a thread that sees neither has met no
    // stop since it last cleared its own (client_stop_came). The walk that wakes comes
    // after (the I-9 register-then-observe close on the CLEAR -- proc_debug_resume's
    // discipline verbatim, on the job owner).
    irq_state_t ts = proc_threads_lock(m);
    for (struct Thread *peer = m->threads; peer; peer = peer->next_in_proc)
        __atomic_store_n(&peer->job_continued, true, __ATOMIC_RELEASE);
    job_resume_test_window(m);
    __atomic_store_n(&m->job_stop_req, 0u, __ATOMIC_RELEASE);
    for (struct Thread *peer = m->threads; peer; peer = peer->next_in_proc) {
        irq_state_t ws = spin_lock_irqsave(&peer->wait_lock);
        if (peer->rendez_blocked_on) wakeup(peer->rendez_blocked_on);
        spin_unlock_irqrestore(&peer->wait_lock, ws);
    }
    proc_threads_unlock(m, ts);
    if (m->parent) proc_wake_or_owe(&m->parent->child_owed);
    // A held spawn that m waits in asks again: a child stopped with m, and not
    // resumed with it, ends the wait (spawn_birth_released).
    proc_wake_or_owe(&m->child_owed);
}

// The catchability gate of tty:susp and tty:ttin (round-2 R2-F3; the LS-5
// notes_interrupt_should_terminate_locked analog, evaluated at POST time
// because the stop -- unlike the terminate -- is applied post-side, not at
// the tail): the default STOP fires only when the target's disposition IS the
// default (notes_proc_default_applies -- no native handler, and for a
// phenotyped Proc no sigtab handler and no SIG_IGN either), is not
// self-managing (no notes fd -- it would read + act on the susp itself), and
// at least one thread leaves NOTE_BIT_TTY unmasked (the POSIX
// any-thread-unblocked delivery shape; all-masked defers to a note-only post,
// whose stop is then applied at delivery -- see the NOTE_DFL_STOP arm in
// notes_deliver_at_el0_return -- at the start of a wait whose mask lets it in, by the
// poster's second answer, in job_stop_cb, or by proc_job_stop_queued).
//
// A thread that has exited, or that an exec has doomed, looks at no note again, so
// its mask lets nothing in. With `alone` a thread that lets a fatal note in beside
// the stop does not count either: the stop is left to it (proc_job_stop_queued).
// The poster weighs no fatal note: an interrupt waits for a stop to end
// (DEBUG-FS-DESIGN 5g).
//
// The disposition test is DELEGATED rather than spelled here, and that is the
// whole point of the round-2 F1 fix: this function used to load handler_va
// directly, which reads a Linux guest -- whose SIGTSTP disposition lives in
// the sigtab with handler_va at 0 -- as having no disposition at all. Both a
// phenotype handler and a phenotype SIG_IGN were therefore stopped. The
// sibling site (notes_arm_intr_terminate_locked) had already been corrected
// for exactly this at V-8 F2; this one was missed because the fix existed
// there. Route every disposition question through the shared predicate so a
// third site cannot repeat it.
//
// handler_va / proc_flags are read lock-free -- a handler
// registered concurrently with the decision orders before-or-after it,
// indistinguishable from the signal arriving a moment earlier (the POSIX
// signal race; the LS-5c latch coherence concern does not apply since no
// latch is armed here). The thread walk holds m->threads_lock; note_mask is
// owner-written once the thread is linked (thread.h), so the cross-thread load
// is the same benign-race read, made explicit atomic.
static bool proc_tty_would_stop_locked(struct Proc *m, const char *name, bool alone) {
    if (!notes_proc_default_applies(m, name)) return false;
    if (proc_is_self_managing_notes(m)) return false;
    bool any = false;
    irq_state_t ts = proc_threads_lock(m);
    for (struct Thread *th = m->threads; th; th = th->next_in_proc) {
        if (th->state == THREAD_EXITING || proc_exec_dooms(m, th)) continue;
        if ((__atomic_load_n(&th->note_mask, __ATOMIC_RELAXED) &
             (1ull << NOTE_BIT_TTY)) == 0 &&
            !(alone && notes_lets_a_fatal_in(m, th))) {
            any = true;
            break;
        }
    }
    proc_threads_unlock(m, ts);
    return any;   // false: every thread masks the tty family (or no threads)
}

// The POSIX orphaned-pgrp predicate: `pgid` is orphaned iff NO ALIVE member
// has a parent that is ALIVE, in the SAME session, and in ANOTHER group --
// i.e. no shell-shaped process remains that could resume it. `excl` (may be
// NULL) is a Proc treated as ALREADY DEAD, both as a member and as a parent
// -- the proc_become_zombie_locked caller evaluates "orphaned once I am
// gone" BEFORE its state flip + reparent (a child whose parent is the dying
// Proc counts as parentless, exactly what the init-reparent makes true).
// Caller holds g_proc_table_lock (membership + parent edges stable).
struct pgrp_orphan_ctx { u32 pgid; const struct Proc *excl; bool anchored; };
static int pgrp_orphan_cb(struct Proc *q, void *arg) {
    struct pgrp_orphan_ctx *c = arg;
    if (q->state != PROC_STATE_ALIVE || q->pgid != c->pgid) return 0;
    if (q == c->excl) return 0;
    const struct Proc *par = q->parent;
    if (par && par != c->excl && par->state == PROC_STATE_ALIVE &&
        par->sid == q->sid && par->pgid != c->pgid) {
        c->anchored = true;
        return 1;   // an anchor exists -- not orphaned; stop the walk
    }
    return 0;
}
static bool pgrp_orphaned_locked(u32 pgid, const struct Proc *excl) {
    struct pgrp_orphan_ctx ctx = { .pgid = pgid, .excl = excl,
                                   .anchored = false };
    proc_for_each_walk(g_kproc, pgrp_orphan_cb, &ctx);
    return !ctx.anchored;
}

// Any ALIVE member of `pgid` (excluding `excl`) currently job-stopped?
// The orphan rule fires only for groups with stopped members. A dying member is
// not one: it takes no stop and will never need a cont (DEBUG-FS-DESIGN 5g),
// and counting it would hup the group's running members. Lock held -- the
// terminate CAS's lock, so the death read is exact.
struct pgrp_stopped_ctx { u32 pgid; const struct Proc *excl; bool stopped; };
static int pgrp_stopped_cb(struct Proc *q, void *arg) {
    struct pgrp_stopped_ctx *c = arg;
    if (q->state == PROC_STATE_ALIVE && q->pgid == c->pgid && q != c->excl &&
        __atomic_load_n(&q->job_stop_req, __ATOMIC_ACQUIRE) != 0 &&
        __atomic_load_n(&q->group_exit_msg, __ATOMIC_ACQUIRE) == NULL) {
        c->stopped = true;
        return 1;
    }
    return 0;
}
static bool pgrp_has_job_stopped_locked(u32 pgid, const struct Proc *excl) {
    struct pgrp_stopped_ctx ctx = { .pgid = pgid, .excl = excl,
                                    .stopped = false };
    proc_for_each_walk(g_kproc, pgrp_stopped_cb, &ctx);
    return ctx.stopped;
}

// The orphan rule's delivery half (POSIX 2.4.3 / _exit(): a newly-orphaned
// pgrp with stopped members gets SIGHUP followed by SIGCONT, per process):
// per ALIVE member (excluding `excl`), post tty:hup (which arms the
// terminate latch for an uncaught target -- notes_arm_intr_terminate_locked
// inside notes_post -- and the terminate-wake unwinds its blocked threads to
// die at their tails; a stop-parked thread keeps its stop with the latch armed,
// DEBUG-FS-DESIGN 5g), then post tty:cont + job-resume it (so a hup-catching
// survivor actually runs, and a stopped one resumes into the hup: its outer
// wait unwinds for the latch, or its next syscall's tail delivers it).
// The hup-then-cont per-member order is POSIX's. Lock held by caller.
struct pgrp_hupcont_ctx { u32 pgid; const struct Proc *excl; };
static int pgrp_hupcont_cb(struct Proc *q, void *arg) {
    struct pgrp_hupcont_ctx *c = arg;
    if (q->state != PROC_STATE_ALIVE || q->pgid != c->pgid || q == c->excl)
        return 0;
    (void)notes_post(q, NOTE_NAME_TTY_HUP, 0u, NULL, true);
    proc_interrupt_terminate_wake(q);
    (void)notes_post(q, NOTE_NAME_TTY_CONT, 0u, NULL, true);
    // item 11: after BOTH posts -- a Proc that ignores SIGHUP may still catch
    // SIGCONT, and a wake between the two would have missed it.
    proc_caught_note_wake(q);
    proc_job_resume_one_locked(q);
    return 0;
}
static void pgrp_orphan_hup_cont_locked(u32 pgid, const struct Proc *excl) {
    struct pgrp_hupcont_ctx ctx = { .pgid = pgid, .excl = excl };
    proc_for_each_walk(g_kproc, pgrp_hupcont_cb, &ctx);
}

// The death-side orphan-rule hook (POSIX 2.4.3), called from
// proc_become_zombie_locked BEFORE the reparent (the children list is still
// `dying`'s; `dying` is excluded from every walk as already-dead). A death
// can newly-orphan (a) each distinct group among its ALIVE children -- iff
// the dying Proc itself anchored that group (same session, another group;
// a non-anchoring parent's death changes nothing, and re-signalling an
// ALREADY-orphaned group would deliver a spurious, possibly lethal hup) --
// and (b) its OWN group, iff the dying Proc's own parent-edge anchored it.
// For each candidate that is orphaned-once-dying-is-gone AND has a
// job-stopped member: the hup+cont fan. Children are deduped by
// first-sibling-with-this-pgid (no allocation; children counts are
// PROC_CHILD_MAX-bounded). The table walks are O(procs) per candidate --
// death is not a hot path, and the fan itself is the rare case.
static void proc_orphan_rule_locked(struct Proc *dying) {
    if (!dying) return;
    // (a) the children's groups.
    for (struct Proc *c = dying->children; c; c = c->sibling) {
        if (c->state != PROC_STATE_ALIVE) continue;
        u32 g = c->pgid;
        if (g == 0) continue;
        // The dying Proc anchored this group? (Same session, another group.)
        if (dying->sid != c->sid || dying->pgid == g) continue;
        // Dedup: only the FIRST child carrying this pgid does the work.
        bool seen = false;
        for (struct Proc *prev = dying->children; prev != c;
             prev = prev->sibling) {
            if (prev->state == PROC_STATE_ALIVE && prev->pgid == g) {
                seen = true;
                break;
            }
        }
        if (seen) continue;
        if (pgrp_orphaned_locked(g, dying) &&
            pgrp_has_job_stopped_locked(g, dying))
            pgrp_orphan_hup_cont_locked(g, dying);
    }
    // (b) the dying Proc's own group: its removal severs the (dying,
    // dying->parent) anchoring edge -- newly-orphaning iff that edge
    // anchored and no other member's does.
    const struct Proc *par = dying->parent;
    if (par && par->state == PROC_STATE_ALIVE && par->sid == dying->sid &&
        par->pgid != dying->pgid && dying->pgid != 0) {
        if (pgrp_orphaned_locked(dying->pgid, dying) &&
            pgrp_has_job_stopped_locked(dying->pgid, dying))
            pgrp_orphan_hup_cont_locked(dying->pgid, dying);
    }
}

// The TSTP fan-out (SYS_TTY_SIGNAL's suspend class routes here from
// pts_tty_signal, with g_pts_lock RELEASED). Full contract in proc.h.
struct job_stop_ctx { u32 pgid; const char *name; bool orphaned; int affected; bool any_stopped; };

// A held child short of its birth park, in its spawner's group, whose spawner
// the fan has left running. The spawner's thread is inside the spawn and waits
// for this child, so a stop here has nobody to end it: the key went to the
// spawner's handler, the shell has no stopped job to continue, and the handler
// itself may need the thread that waits. The walk is pre-order and an ancestor
// comes first, so the parent's own verdict is already on it.
static bool job_stop_waits_for_spawner_locked(const struct Proc *q) {
    const struct Proc *par = q->parent;
    return __atomic_load_n(&q->debug_birth_hold, __ATOMIC_RELAXED) == BIRTH_HOLD_UNBORN &&
           par && par->state == PROC_STATE_ALIVE && par->pgid == q->pgid &&
           __atomic_load_n(&par->job_stop_req, __ATOMIC_ACQUIRE) == 0;
}

// Between the fan's first answer for a member and its post, and between the post and the
// second answer: where a thread of that member may let the class in, look at the queue, or
// take the note. A test runs a function there, on the thread that set it (NULL clears it),
// with g_proc_table_lock held.
#ifdef KERNEL_TESTS
static void (*g_job_stop_test_window)(struct Proc *q, bool posted);
static struct Thread *g_job_stop_test_owner;

void proc_test_set_job_stop_window(void (*fn)(struct Proc *q, bool posted)) {
    __atomic_store_n(&g_job_stop_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_job_stop_test_window, fn, __ATOMIC_RELEASE);
}

static inline void job_stop_test_window(struct Proc *q, bool posted) {
    void (*fn)(struct Proc *, bool) =
        __atomic_load_n(&g_job_stop_test_window, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_job_stop_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn(q, posted);
}
#else
static inline void job_stop_test_window(const struct Proc *q, bool posted) {
    (void)q; (void)posted;
}
#endif

static int job_stop_cb(struct Proc *q, void *arg) {
    struct job_stop_ctx *c = arg;
    if (q->state != PROC_STATE_ALIVE || q->pgid != c->pgid) return 0;
    if (job_stop_waits_for_spawner_locked(q)) return 0;
    bool stops = proc_tty_would_stop_locked(q, c->name, false);
    if (!stops) {
        // CAUGHT (handler / self-managing / all-masked): the note delivers
        // on the target's own terms; NO stop (round-2 R2-F3 -- tmux/bash
        // catch SIGTSTP to save terminal state; an uncatchable susp would
        // fail PTY-4's own gate).
        job_stop_test_window(q, false);
        bool posted = notes_post(q, c->name, 0u, NULL, true) == 0;
        job_stop_test_window(q, true);
        // Asked again (specs/pty_stop_post.tla). A wait with a mask of its own may have
        // let the class in since the first answer, looked at the queue before the post,
        // and gone to sleep, and a queued default stop wakes nobody. That look and the
        // post are ordered by the queue's lock, so the mask it was made with is seen
        // here. What was queued is taken back, and the stop is applied here if there
        // was something. Else a thread has taken it, at its tail or at the start of a
        // wait, and applies it; or a wait or a notes fd that asked for the note has it,
        // or the post dropped it for a row that ignores, and there is no stop.
        stops = proc_tty_would_stop_locked(q, c->name, false) &&
                (notes_discard_name(q, c->name) != 0 || !posted);
        if (!stops) {
            if (posted) c->affected++;
            proc_caught_note_wake(q);   // ARCH 8.8.3: the handler runs now, not a wait late
        }
    }
    if (stops && !c->orphaned) {
        // UNCAUGHT + resumable: the default STOP consumes the signal.
        if (proc_job_stop_one_locked(q, c->name)) c->any_stopped = true;
        c->affected++;
    }
    // UNCAUGHT + orphaned: discarded entirely (the POSIX orphan rule's
    // stop-suppression half -- nobody could resume it).
    return 0;
}
static int job_stop_fan_locked(u32 pgid, const char *name) {
    struct job_stop_ctx ctx = { .pgid = pgid, .name = name,
                                .orphaned = pgrp_orphaned_locked(pgid, NULL),
                                .affected = 0, .any_stopped = false };
    proc_for_each_walk(g_kproc, job_stop_cb, &ctx);
    // ONE group-global reschedule IPI after every member's job_stop_req is set
    // (F2): a peer RUNNING at EL0 on another CPU traps to its tail and observes
    // the set flag. Issued only if a member actually stopped (a pure note fan
    // needs no kick). Every stopped member's OWN sleepers were already woken
    // per-member inside proc_job_stop_one_locked.
    if (ctx.any_stopped) smp_resched_others();
    return ctx.affected;
}
int proc_job_stop_pgrp(u32 pgid) {
    if (pgid == 0) return 0;
    irq_state_t s = proc_table_lock_acquire();
    int affected = job_stop_fan_locked(pgid, NOTE_NAME_TTY_SUSP);
    proc_table_lock_release(s);
    return affected;
}

// Contract in proc.h. The reader's own mask is asked, as POSIX has it ("the reading
// thread"), where the fan asks whether any thread would take the note.
int proc_job_read_behind(struct Thread *t, struct Spoor *sp) {
    struct Proc *p = t->proc;
    const char *name = NOTE_NAME_TTY_TTIN;
    job_behind_test_window(t);
    irq_state_t s = proc_table_lock_acquire();
    if (pts_reader_of(p, sp) != PTS_READ_BEHIND) {
        proc_table_lock_release(s);
        return 0;
    }
    if (notes_direct_ignored(p, name) || (t->note_mask & (1ull << NOTE_BIT_TTY)) != 0 ||
        pgrp_orphaned_locked(p->pgid, NULL)) {
        proc_table_lock_release(s);
        return -T_E_IO;
    }
    bool stops   = proc_tty_would_stop_locked(p, name, false);
    bool handled = !stops && !notes_proc_default_applies(p, name);
    (void)job_stop_fan_locked(p->pgid, name);
    proc_table_lock_release(s);
    // A stop that has already ended is found ended.
    if (stops) (void)proc_stop_sleeper_park(t);
    if (thread_die_pending(t)) return -T_E_INTR;
    if (stops) return 0;
    // The mark says that the call may start again, if this thread runs the handler.
    if (handled) { (void)thread_caught_note_unwinds(t); return -T_E_INTR; }
    return -T_E_IO;
}

// #15: the SELF stop -- SYS_NOTED(NDFLT) on a note whose default action is
// STOP. Full contract in proc.h.
//
// This is proc_job_stop_pgrp's UNCAUGHT arm applied to one Proc, and it is
// deliberately the same code rather than a lookalike: NDFLT means "do what
// would have happened had no handler been installed", so any rule the
// no-handler path applies must apply here too or the two spellings of "the
// default" diverge.
//
// It keeps the ORPHAN rule and drops the CATCHABILITY gate, and both halves
// matter. The orphan rule is kept because a stop nobody can resume is a hang
// -- POSIX discards a stop signal for an orphaned group precisely because no
// shell-shaped process remains to continue it, and a group already orphaned
// when it stops never gets the hup+cont rescue that proc_become_zombie_locked
// fires for a group orphaned LATER. The catchability gate
// (proc_tty_would_stop_locked) is dropped because it has already run and
// already answered: it is what routed this note to the handler in the first
// place. Re-asking it here would read `handler_va != 0`, conclude "caught",
// and refuse the very stop the handler just asked for -- which is the ignore
// behaviour #15 exists to remove.
//
// `stops`: the notes that were taken. One is applied, the first in the table's order that
// no cont has overtaken: asked for one name alone, the answer may be about an old one,
// and the fresh one is gone from the queue (specs/pty_stop_pair.tla).
static bool proc_job_stop_self_locked(struct Proc *m, u32 stops) {
    // #240: the SECOND premise. The orphan re-check below covers the shell-
    // DEATH variant of "nobody can resume this"; nothing covered carrier
    // loss, where the shell is alive and the terminal is gone. Both are the
    // same root property -- a disposition decided at POST is applied here,
    // an EL0 handler later, and the world may have moved. Read under
    // g_proc_table_lock, the same lock proc_job_resume_one_locked's clear
    // runs under, so a cont cannot land between this load and the stop.
    u32 fresh = __atomic_load_n(&m->susp_stop_armed, __ATOMIC_ACQUIRE) & stops;
    return fresh != 0 && !pgrp_orphaned_locked(m->pgid, NULL) &&
           proc_job_stop_one_locked(m, notes_stop_name((u32)__builtin_ctz(fresh)));
}

bool proc_job_stop_self(struct Proc *m, u32 stops) {
    if (!m || m->magic != PROC_MAGIC) return false;
    irq_state_t s = proc_table_lock_acquire();
    bool stopped = proc_job_stop_self_locked(m, stops);
    // The peers, not the caller: this thread parks at its own EL0-return tail
    // a few instructions from here, or in the wait it is about to begin
    // (notes_wait_mask_begin), but a peer RUNNING at EL0 on another CPU
    // only reaches its tail when something traps it. Sleeping peers were woken
    // inside the one_locked helper.
    if (stopped) smp_resched_others();
    proc_table_lock_release(s);
    return stopped;
}

// job_stop_cb's second answer, for a stop that somebody else let out. A thread that lets a
// fatal note in as well keeps its stop, as at its own look (notes_stop_take_locked): asked
// thread by thread, since another one may sleep with the stop alone let in. Full contract in
// proc.h.
bool proc_job_stop_queued(struct Proc *m) {
    if (!m || m->magic != PROC_MAGIC) return false;
    irq_state_t s = proc_table_lock_acquire();
    // One stop, whichever and however many of its notes were there.
    u32 stops = 0;
    const char *name;
    for (u32 i = 0; (name = notes_stop_name(i)) != NULL; i++) {
        if (proc_tty_would_stop_locked(m, name, true) && notes_discard_name(m, name) != 0)
            stops |= notes_stop_bit(name);
    }
    bool stopped = proc_job_stop_self_locked(m, stops);
    if (stopped) smp_resched_others();
    proc_table_lock_release(s);
    return stopped;
}

// The tty:cont fan-out (SYS_TTY_CONT / the F8 teardown resume). Full
// contract in proc.h.
struct job_cont_ctx { u32 pgid; int visited; };
static int job_cont_cb(struct Proc *q, void *arg) {
    struct job_cont_ctx *c = arg;
    if (q->state != PROC_STATE_ALIVE || q->pgid != c->pgid) return 0;
    (void)notes_post(q, NOTE_NAME_TTY_CONT, 0u, NULL, true);
    proc_caught_note_wake(q);   // ARCH 8.8.3: a SIGCONT handler interrupts a blocked wait
    proc_job_resume_one_locked(q);
    c->visited++;
    return 0;
}
int proc_job_cont_pgrp(u32 pgid) {
    if (pgid == 0) return 0;
    struct job_cont_ctx ctx = { .pgid = pgid, .visited = 0 };
    irq_state_t s = proc_table_lock_acquire();
    proc_for_each_walk(g_kproc, job_cont_cb, &ctx);
    proc_table_lock_release(s);
    return ctx.visited;
}

// prowl-4: job-stop / job-cont a SINGLE Proc by pointer -- the /proc/<pid>/ctl
// monitor path (a `suspend` / `resume` verb, I-26-gated in devproc exactly as the
// `kill` verb). Reuse the PTY-1f per-member helpers: STOP sets job_stop_req +
// wakes the target's own sleepers (proc_job_stop_one_locked) then issues the ONE
// group-global reschedule IPI (the F2 hoist) so a peer RUNNING at EL0 traps to its
// stop checkpoint; CONT clears job_stop_req + wakes the parked threads
// (proc_job_resume_one_locked, which does its own wake walk). Caller holds
// g_proc_table_lock (devproc's proc_for_each). A second stop is idempotent via
// the one_locked guard.
//
// A cont-of-a-RUNNING Proc is NO LONGER a no-op (round-2 F6). #240 moved the
// susp_stop_armed clear ABOVE proc_job_resume_one_locked's `job_stop_req == 0`
// early return -- deliberately, since a cont aimed at a not-yet-stopped target
// is the whole case that fix exists for. The side effect reaches here: a
// monitor that periodically writes `resume` to /proc/N/ctl, previously
// harmless, now disarms any tty:susp decision in flight, so a user's ^Z on
// that Proc silently does nothing. The behaviour is correct -- an explicit
// resume SHOULD cancel a pending suspend -- but it is not idempotent, and the
// comment that said so sat directly above the two functions a reader reasons
// from.
//
// UNCONDITIONAL -- unlike the pts SIGTSTP fan (proc_job_stop_pgrp) there is NO
// tty:susp/tty:cont note and NO catchability gate (proc_tty_would_stop_-
// locked): a /proc stop is the Plan-9 `stop`, uncatchable exactly as the /proc
// `kill` is, and stopping is strictly weaker than the killing the same I-26 gate
// already authorizes. The stop_report/cont_report latches still fire, so the
// target's PARENT sees the WAIT_UNTRACED / WAIT_CONTINUED edge -- correct: whoever
// stops a process, its parent's wait reports the stop (the external-SIGTSTP shape;
// a non-opt-in parent simply ignores the latch). A /proc-stopped process that is
// later orphaned is cleaned by the existing POSIX orphan rule (hup+cont at the
// parent's zombie flip) -- no new hazard. Composes I-20's stopOwners
// (StopCompatI39): a target ALSO debugger-stopped stays parked on debug_stop_req
// after a job resume, and vice-versa.
bool proc_job_stop_proc(struct Proc *m) {
    if (proc_job_stop_one_locked(m, NOTE_NAME_TTY_SUSP)) { smp_resched_others(); return true; }
    return false;
}
void proc_job_cont_proc(struct Proc *m) {
    proc_job_resume_one_locked(m);
}

// child_wait_ready_cond — wait_pid_for's sleep predicate (#344). Returns 1
// iff the caller's OWN stack `poll_waiter` has its `ready` flag set, i.e. a
// child of this Proc entered ZOMBIE (or was adopted ZOMBIE) and the wake site
// (proc_become_zombie_locked / proc_reparent_children) ran poll_waiter_list_-
// wake on `child_waiters`. Reads ONLY `pw->ready` (a flag) -- it touches NO
// lineage state, so unlike the retired `wait_pid_cond` it adds nothing to the
// lock order and cannot invert proc_table_lock (the deadlock the old design
// fought; see the g_proc_table_lock declaration block).
//
// Called under the caller's OWN private rendez lock (sleep's discipline). The
// producer's set-ready runs under `child_waiters`' list lock, but its
// intervening wakeup(rendez) takes THIS rendez lock -- so the release/acquire
// on the rendez lock makes `ready` visible to this cond re-check. That is the
// poll.c register-then-observe chain verbatim (specs/poll.tla; <thylacine/
// poll.h>). `ready` is the wake RELAY only; the authoritative reapable-zombie
// decision is wait_pid_for's re-scan of p->children under proc_table_lock, so
// a spurious or non-matching wake simply re-scans and re-parks.
static int child_wait_ready_cond(void *arg) {
    const struct poll_waiter *pw = (const struct poll_waiter *)arg;
    return pw->ready ? 1 : 0;
}

// vfork_await_release — LINEAGE L-3c-2. Park the caller until the child it just
// forked with RFMEM has left the caller's address space. Called from
// rfork_internal's tail, after the child is runnable and every lock is
// released.
//
// THE RELEASE CONDITION IS NOT A RECORD OF THE RELEASE, IT IS THE RELEASE.
// "The child is off my frame" means "the child no longer maps my address
// space", and that is a fact already written down: `child->as`. At an RFMEM
// fork the two are equal by construction; proc_exec_replace swaps the child's
// to a freshly-allocated one; death removes the child from ALIVE. Those two --
// exec and death -- are the ONLY writers of the child's `->as` after the fork,
// which is what makes the comparison exhaustive. A fork the child ITSELF issues
// (RFPROC alone has been served since L-5, and a PHENO_LINUX vfork child forks
// via option B) does not reassign `child->as`: it allocates the GRANDCHILD a
// private space and leaves the child's own pointer untouched. So a busy child
// spawning its own children cannot spuriously release the parked parent.
//
// A flag would have been the obvious design and is strictly worse: it records
// the release somewhere other than where the release happens, so a third
// release path added later would silently strand every vfork parent. This
// cannot drift from reality because it IS reality.
//
// The pointer comparison is sound only because the parent still holds a
// reference to the shared AddrSpace -- so the outgoing object cannot be freed
// while we are parked, and its address cannot be recycled underneath the
// comparison. That is a direct dividend of L-3a having moved the VMA drain into
// addrspace_unref's last drop; before it, this comparison would have been an
// ABA waiting to happen.
//
// The park is wait_pid_for's, verbatim in discipline: register the stack waiter
// on `child_waiters` UNDER g_proc_table_lock, atomic with the scan that found
// the child still here, so a release that happens after our unlock finds the
// waiter and wakes it (I-9 register-then-observe, specs/poll.tla). Reusing
// `child_waiters` rather than adding a rendez is what makes the DEATH release
// free: proc_become_zombie_locked already wakes it. Only the exec release
// needed a new wake, and it is one line, under the same lock, at the swap.
//
// #811: a caller killed while parked returns via SLEEP_INTR and unwinds to its
// EL0-return die-check. It does NOT loop -- re-sleeping would re-INTR forever --
// and it leaves nothing behind, because it registered no state anywhere but its
// own stack. Only death does that. The sleep is death-only (DEBUG-FS-DESIGN 5g):
// the caller's terminate latch is a wake hint a peer thread can revoke (a
// handler, the notes fd) after it wakes us, and the suspend must not return
// alive while the child still holds the parent, so the note waits for the
// release and is taken at the caller's tail.
// vfork_child_released — LINEAGE L-3c-2's whole decision, extracted so a kernel
// test can reach it. `child` NULL means "not in the parent's children list".
//
// Three ways a vfork child stops being able to touch its parent's frame, and
// this is all of them: it exec'd (proc_exec_replace gave it a different
// AddrSpace), it died (no longer ALIVE), or it is gone from the list entirely.
//
// That last one counts as RELEASED, deliberately. It would mean some path took
// the child out of our children list without passing either release site, and
// the only two dispositions available here are "resume" and "hang forever". A
// parent that resumes a little early corrupts a frame the child has already
// stopped using; a parent that hangs looks unkillable and never recovers. Fail
// towards the one that terminates.
//
// Caller holds g_proc_table_lock: `state` and `as` are both written under it,
// and the list walk that produced `child` needs it anyway.
VISIBLE_IF_KERNEL_TESTS
bool vfork_child_released(const struct Proc *parent, const struct Proc *child) {
    if (!parent || parent->magic != PROC_MAGIC)
        extinction("vfork_child_released: bad parent");
    if (!child)
        return true;
    if (child->magic != PROC_MAGIC)
        extinction("vfork_child_released: bad child");
    return (child->state != PROC_STATE_ALIVE) || (child->as != parent->as);
}

// The park both parent suspends share -- the vfork suspend and the held spawn's
// birth wait (DEBUG-FS-DESIGN 5f). They differ only in the release decision,
// which each reads under g_proc_table_lock from the child it found in the scan;
// the waiting discipline above is the same for both, so it lives once.
static void await_child_release(struct Proc *p, int child_pid,
                                bool (*released)(const struct Proc *parent,
                                                 const struct Proc *child)) {
    struct Rendez self_rendez;
    rendez_init(&self_rendez);
    struct poll_waiter pw;
    poll_waiter_init(&pw, &self_rendez);

    for (;;) {
        irq_state_t s = proc_table_lock_acquire();

        struct Proc *child = NULL;
        for (struct Proc *c = p->children; c; c = c->sibling) {
            if (c->pid == child_pid) { child = c; break; }
        }
        if (released(p, child)) {
            proc_table_lock_release(s);
            break;
        }

        // Re-init per park: poll_waiter_init clears `ready`, so a wake left
        // over from the previous iteration cannot make this park spin.
        poll_waiter_init(&pw, &self_rendez);
        poll_waiter_list_register(&p->child_waiters, &pw);
        proc_table_lock_release(s);

        int sl = sleep_death_only(&self_rendez, child_wait_ready_cond, &pw);
        poll_waiter_list_unregister(&pw);
        if (sl == SLEEP_INTR)
            break;
    }

    // Defensive, exactly as wait_pid_for's out: path is -- every break above
    // leaves pw->list NULL already, but no stack waiter may outlive this frame
    // if a future edit adds an exit from inside the registered window
    // (poll.tla NoStaleHook).
    poll_waiter_list_unregister(&pw);
}

static void vfork_await_release(struct Proc *p, int child_pid) {
    if (!p || p->magic != PROC_MAGIC)
        extinction("vfork_await_release: bad Proc");
    await_child_release(p, child_pid, vfork_child_released);
}

#ifdef KERNEL_TESTS
// Test hook: the vfork parent's park, which only a user fork reaches, taken by
// a kernel-entry thread of the Proc under test for a child it made with
// RFPROC|RFMEM.
void vfork_await_release_for_test(struct Proc *p, int child_pid) {
    vfork_await_release(p, child_pid);
}
#endif

// The held spawn's release decision (DEBUG-FS-DESIGN 5f): the child reached its
// birth park or had its hold released (anything but UNBORN), died, or left the
// list. Unlike the vfork release this IS a record -- nothing else already
// written down says "the child has finished exec_setup" -- so every write of
// the mark wakes child_waiters under the lock (proc_birth_hold_*_locked), and
// death wakes it through proc_become_zombie_locked as it does for vfork.
// Not-found counts as released for vfork_child_released's reason: hanging a
// parent that cannot recover is the worse of the two dispositions. The predicate
// reads both job stops too, and a stop and a resume wake for those.
VISIBLE_IF_KERNEL_TESTS
bool spawn_birth_released(const struct Proc *parent, const struct Proc *child) {
    if (!parent || parent->magic != PROC_MAGIC)
        extinction("spawn_birth_released: bad parent");
    if (!child)
        return true;
    if (child->magic != PROC_MAGIC)
        extinction("spawn_birth_released: bad child");
    // A job stop of the child alone ends the wait too: it sleeps short of the
    // birth park until somebody continues it, and that is for the spawner to do
    // or to hear of (WAIT_UNTRACED). The hold stands; continued, it still parks.
    // Stopped with its spawner it is continued with it, in one hold of this lock,
    // so the wait goes on: a debugger's launch would get a pid with no EL0 frame
    // to read. A spawner that is resumed by itself is woken to ask again.
    bool stopped_alone = __atomic_load_n(&child->job_stop_req, __ATOMIC_ACQUIRE) != 0 &&
                         __atomic_load_n(&parent->job_stop_req, __ATOMIC_ACQUIRE) == 0;
    return (child->state != PROC_STATE_ALIVE) || stopped_alone ||
           (__atomic_load_n(&child->debug_birth_hold, __ATOMIC_ACQUIRE) !=
            BIRTH_HOLD_UNBORN);
}

void spawn_await_birth(struct Proc *p, int child_pid) {
    if (!p || p->magic != PROC_MAGIC)
        extinction("spawn_await_birth: bad Proc");
    await_child_release(p, child_pid, spawn_birth_released);
}

int wait_pid_for(int want_pid, int flags, int *status_out) {
    struct Thread *t = current_thread();
    if (!t)                  extinction("wait_pid with no current thread");
    struct Proc *p = t->proc;
    if (!p)                  extinction("wait_pid with no proc");
    if (p->magic != PROC_MAGIC)
                             extinction("wait_pid with corrupted proc");

    const bool nohang = (flags & WAIT_WNOHANG) != 0;
    // PTY-1e: either job-control flag opts the caller into the packed
    // status encoding (a plain wait keeps the raw exit status -- full
    // compatibility for every pre-PTY caller); gcpark-b's WAIT_PACKED opts in
    // without asking for stop or continue reports.
    const bool want_stops = (flags & WAIT_UNTRACED)  != 0;
    const bool want_conts = (flags & WAIT_CONTINUED) != 0;
    const bool packed     = want_stops || want_conts || (flags & WAIT_PACKED) != 0;
    // The pgrp selector's group, computed in s64 so want_pid == INT_MIN
    // cannot overflow the negation.
    const u32 want_pgid_sel = (want_pid < -1) ? (u32)(-(s64)want_pid) : 0u;

    // #344 multi-waiter wait. THIS Thread's OWN private rendez + stack
    // poll_waiter. ANY number of a Proc's Threads may be in wait_pid_for
    // concurrently -- each registers its own waiter on `child_waiters` and
    // parks on its own rendez, the wake fans out to all, exactly one reaps each
    // zombie. This RETIRES the RW-2 2B-F1/F2 `wait_active` guard that refused a
    // 2nd concurrent waiter (-1) -- the refusal that broke multi-threaded Go's
    // parallel `go build` (#342). rendez_init once; poll_waiter_init is re-done
    // per park to clear `ready` (the wake-RELAY flag) before each sleep.
    struct Rendez self_rendez;
    rendez_init(&self_rendez);
    struct poll_waiter pw;
    poll_waiter_init(&pw, &self_rendez);

    int ret;
    for (;;) {
        // P3-A: walk + unlink + state capture under g_proc_table_lock.
        // Atomic with concurrent exits() on our children — they hold the
        // same lock during their ZOMBIE transition, so we either see
        // the pre-transition state (no zombie yet → sleep) or the post-
        // transition state (zombie ready to reap).
        irq_state_t s = proc_table_lock_acquire();

        // Single scan: find a MATCHING zombie to reap (exit outranks the
        // PTY-1e reports) + the first reportable latched child; also note
        // whether any matching child exists at all. No matching child ->
        // -1; matching-but-nothing-ready -> sleep (or 0 under WNOHANG).
        //
        // The selectors (PTY-1e): -1 = any; > 0 = that child; 0 = any
        // child in the CALLER's group (p->pgid read here, under the same
        // lock setpgid mutates it -- the POSIX at-each-check reading);
        // < -1 = any child in group -want_pid. A child setpgid-leaving the
        // waited group simply stops matching at this authoritative
        // re-scan (the R2-F6 mid-wait obligation).
        struct Proc *zombie   = NULL;
        struct Proc *reportee = NULL;
        bool report_cont = false;
        bool any_match   = false;
        for (struct Proc *c = p->children; c; c = c->sibling) {
            bool match;
            if      (want_pid > 0)   match = (c->pid == want_pid);
            else if (want_pid == -1) match = true;
            else if (want_pid == 0)  match = (c->pgid == p->pgid);
            else                     match = (c->pgid == want_pgid_sel);
            if (!match) continue;
            any_match = true;
            if (c->state == PROC_STATE_ZOMBIE) {
                zombie = c;
                break;                       // exit outranks every report
            }
            // A dying child reports neither latch: it is not stopped, and a
            // cont after the kill resumed nothing it will run (DEBUG-FS-DESIGN
            // 5g; POSIX reports a child that IS stopped, and Linux's group
            // exit drops both). Its zombie reports the death. The terminate's
            // set-once CAS runs under this lock, so the read is exact.
            if (!reportee && c->state == PROC_STATE_ALIVE &&
                __atomic_load_n(&c->group_exit_msg, __ATOMIC_ACQUIRE) == NULL) {
                // Continue outranks stop (proc.h precedence note); each
                // arm only fires when its flag requested it, so a plain
                // wait neither sees nor consumes a latch.
                if (want_conts && c->cont_report_pending) {
                    reportee = c; report_cont = true;
                } else if (want_stops && c->stop_report != 0) {
                    reportee = c; report_cont = false;
                }
            }
        }

        if (!any_match) {
            // No matching child (none at all, or none with want_pid).
            proc_table_lock_release(s);
            ret = -1;
            goto out;
        }

        if (zombie) {
            int pid    = zombie->pid;
            int status = !packed          ? zombie->exit_status
                       : zombie->term_sig ? WAIT_STATUS_SIGNALED(zombie->term_sig)
                       :                    WAIT_STATUS_EXITED(zombie->exit_status);

            // Every Thread still on zombie->threads must be EXITING (the
            // program-exit gate enforces this -- see exits() /
            // thread_exit_self()); the list may already be empty, each thread
            // freed by the resume path of its last switch-out (ARCH 7.3.2).
            // Checked under the zombie's threads_lock, nested in this hold:
            // the last commit and the ZOMBIE publish share one
            // g_proc_table_lock hold, so the observation is consistent
            // (thread_reap.tla ZombieImpliesAllExiting).
            irq_state_t zs = proc_threads_lock(zombie);
            for (struct Thread *ct = zombie->threads; ct; ct = ct->next_in_proc) {
                if (ct->state != THREAD_EXITING) {
                    proc_threads_unlock(zombie, zs);
                    proc_table_lock_release(s);
                    extinction("wait_pid: zombie thread not in EXITING state");
                }
            }
            if (zombie->live_threads != 0) {
                proc_threads_unlock(zombie, zs);
                proc_table_lock_release(s);
                extinction("wait_pid: zombie with live_threads != 0");
            }
            proc_threads_unlock(zombie, zs);

            proc_unlink_child(p, zombie);

            proc_table_lock_release(s);

            // wait_pid frees only the Proc, once its last thread is freed. A
            // zero read under the lock means the last reaper has dropped it,
            // its last touch of the Proc (thread_reap.tla ProcFreedLast). The
            // wait is bounded by one switch and one free per remaining thread,
            // each on its own CPU.
            for (;;) {
                zs = proc_threads_lock(zombie);
                int left = __atomic_load_n(&zombie->thread_count, __ATOMIC_RELAXED);
                proc_threads_unlock(zombie, zs);
                if (left == 0) break;
                __asm__ __volatile__("yield" ::: "memory");
            }
            proc_free(zombie);

            if (status_out) *status_out = status;
            ret = pid;
            goto out;
        }

        if (reportee) {
            // PTY-1e report-is-not-reap (R2-F6): return the pid + packed
            // status, consume the latch exactly once (under the same lock
            // the 1f setters take), run NONE of the reap teardown -- the
            // child stays linked + ALIVE, reapable by a later wait.
            int pid = reportee->pid;
            int stopsig = reportee->stop_report;
            if (report_cont) reportee->cont_report_pending = false;
            else             reportee->stop_report = 0;
            proc_table_lock_release(s);
            if (status_out)
                *status_out = report_cont ? WAIT_STATUS_CONTINUED
                                          : WAIT_STATUS_STOPPED_BY(stopsig);
            ret = pid;
            goto out;
        }

        // A matching child is alive but not yet a zombie.
        if (nohang) {
            // WAIT_WNOHANG: report "not ready" without blocking.
            proc_table_lock_release(s);
            ret = 0;
            goto out;
        }

        // #344 register-then-observe (the poll.c discipline; I-9). Install
        // THIS Thread's stack waiter on child_waiters BEFORE releasing
        // g_proc_table_lock -- atomic with the no-zombie scan above. A child
        // that becomes ZOMBIE *after* our release must take g_proc_table_lock
        // (after us), so it finds this registered waiter and sets pw->ready +
        // wakes; a child already ZOMBIE was seen by the scan. So no death-wake
        // is lost. The previous iteration's unregister (or the pre-loop init)
        // left pw->list == NULL, so this register is clean (no double-register);
        // the re-init clears `ready` so a stale wake from a prior iteration
        // cannot make this park spin.
        poll_waiter_init(&pw, &self_rendez);
        poll_waiter_list_register(&p->child_waiters, &pw);
        proc_table_lock_release(s);

        // Park on our OWN rendez; child_wait_ready_cond reads ONLY pw->ready.
        // On any wake we unregister + loop to re-scan under the lock -- the
        // re-scan is the authoritative readiness check, so a spurious or
        // non-matching wake simply re-parks.
        // #811 (ARCH §8.8.1): a death-interrupted sleep means THIS Proc is
        // group-terminating (a peer / kill flagged it while we waited on a
        // child). Unregister, then return so the waiting Thread unwinds to its
        // EL0-return die-check; do NOT loop (re-sleep would re-INTR = livelock).
        // A caught note (ARCH 8.8.3) ends the wait with nothing reaped: a
        // child's exit readies pw before its child_exit note posts, so a wait
        // that unwinds found no reportable child at its last scan.
        int sl = sleep_noteintr(&self_rendez, child_wait_ready_cond, &pw);
        poll_waiter_list_unregister(&pw);
        if (sl == SLEEP_INTR) {
            ret = -1;
            goto out;
        }
        if (sl == SLEEP_NOTEINTR) {
            ret = WAIT_PID_NOTEINTR;
            goto out;
        }
    }
out:
    // #344 defensive unregister (poll.tla NoStaleHook). Every out: path leaves
    // pw->list == NULL today (the no-match / zombie-reap / nohang paths never
    // registered; the SLEEP_INTR path unregistered above), so this is a no-op
    // -- but it guarantees no stack waiter outlives this frame even if a future
    // edit adds a goto from within the registered window. pw is always
    // initialized (poll_waiter_init before the loop), so this is safe.
    poll_waiter_list_unregister(&pw);
    return ret;
}

#ifdef KERNEL_TESTS
// wait_pid — reap ANY zombie child, blocking. The pervasive (any,
// blocking) case; thin wrapper over wait_pid_for. Plan 9 wait(2) shape.
int wait_pid(int *status_out) {
    return wait_pid_for(-1, 0, status_out);
}
#endif // KERNEL_TESTS

// =============================================================================
// Test support: the process-table fixtures, compiled only with the tests.
// =============================================================================
//
// A production Proc is spliced into the kproc-rooted process table by
// rfork (proc_link_child); a Proc the in-kernel test harness allocates
// directly with proc_alloc is not. proc_for_each / proc_find_by_pid only
// see linked Procs, so a test exercising proc_peer_snapshot_by_stripes against a
// bare proc_alloc'd Proc must link it first.

#ifdef KERNEL_TESTS
// proc_test_link — splice `p` in as a child of kproc.
void proc_test_link(struct Proc *p) {
    if (!p || p->magic != PROC_MAGIC)
        extinction("proc_test_link: NULL or corrupted Proc");
    irq_state_t s = proc_table_lock_acquire();
    __atomic_fetch_or(&p->proc_flags, PROC_FLAG_TEST_FIXTURE, __ATOMIC_RELEASE);
    proc_link_child(kproc(), p);
    proc_table_lock_release(s);
}

// proc_test_link_child -- link `p` as a child of `parent` (the PTY-1f
// orphan-rule tests fabricate the parent-edges the rule's anchor
// qualification reads: a group is anchored by an ALIVE same-session
// out-of-group PARENT of a member). Same discipline as proc_test_link; a
// synthetic child linked under a REAL parent is reparented to kproc by that
// parent's death, after which proc_test_unlink (which searches kproc's
// list) cleans it up.
void proc_test_link_child(struct Proc *parent, struct Proc *p) {
    if (!parent || !p || p->magic != PROC_MAGIC)
        extinction("proc_test_link_child: NULL or corrupted Proc");
    irq_state_t s = proc_table_lock_acquire();
    __atomic_fetch_or(&p->proc_flags, PROC_FLAG_TEST_FIXTURE, __ATOMIC_RELEASE);
    proc_link_child(parent, p);
    proc_table_lock_release(s);
}

// proc_test_orphan_rule -- run the orphaned-pgrp rule for `dying` exactly as
// its exit does (proc_become_zombie_locked), under g_proc_table_lock, without
// the rest of the exit.
void proc_test_orphan_rule(struct Proc *dying) {
    irq_state_t s = proc_table_lock_acquire();
    proc_orphan_rule_locked(dying);
    proc_table_lock_release(s);
}

// proc_test_set_init — point g_init_proc at `p` (NULL restores the
// pre-init fallback). Bypasses proc_publish_init's single-publish gate
// so the 2B-F3 reparent-to-init test can simulate a live init during
// the pre-joey test phase and restore afterward.
void proc_test_set_init(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    __atomic_store_n(&g_init_proc, p, __ATOMIC_RELEASE);
    proc_table_lock_release(s);
}

// proc_test_unlink — remove `p` from its parent's children list (kproc for
// a proc_test_link'd Proc; the fabricated parent for a
// proc_test_link_child'd one). The test MUST call this before freeing `p`
// so the table holds no dangling pointer.
void proc_test_unlink(struct Proc *p) {
    if (!p) return;
    irq_state_t s = proc_table_lock_acquire();
    struct Proc *par = p->parent ? p->parent : kproc();
    for (struct Proc **pp = &par->children; *pp; pp = &(*pp)->sibling) {
        if (*pp == p) {
            *pp = p->sibling;
            // #65 (I-32): keep the parent's child_count == list length
            // (proc_test_link / _link_child bumped it via proc_link_child).
            if (__atomic_load_n(&par->child_count, __ATOMIC_RELAXED) > 0)
                __atomic_fetch_sub(&par->child_count, 1u, __ATOMIC_RELEASE);
            break;
        }
    }
    p->parent  = NULL;
    p->sibling = NULL;
    poll_owed_cancel(&p->child_owed);   // as proc_unlink_child
    if (p->notes) poll_owed_cancel(&p->notes->owed);
    proc_table_lock_release(s);
}

// proc_test_release_leaked -- the runner's backstop for fixtures a failing test
// left linked (TEST_ASSERT returns before the test's own unlink). The two link
// helpers above mark every Proc they splice in and rfork never does, so the
// rule follows from how a Proc entered the table, not from its shape: a fixture
// with a hand-linked thread, or one fabricated a zombie, is caught as surely as
// a thread-less one. Left linked, it holds every later wait for any child
// for good (a live one never exits) or extincts it (a fabricated zombie has
// no exiting thread to reap). Unlink each
// marked child of kproc, its subtree with it, and return how many (the first
// `max` pids land in `pids`). The memory stays allocated, threads and all: the
// failed test may have left pointers to it anywhere.
u32 proc_test_release_leaked(int *pids, u32 max) {
    u32 n = 0;
    struct Proc *kp = kproc();
    irq_state_t s = proc_table_lock_acquire();
    for (struct Proc **pp = &kp->children; *pp; ) {
        struct Proc *c = *pp;
        if (!(__atomic_load_n(&c->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_TEST_FIXTURE)) {
            pp = &c->sibling;
            continue;
        }
        *pp = c->sibling;
        if (__atomic_load_n(&kp->child_count, __ATOMIC_RELAXED) > 0)
            __atomic_fetch_sub(&kp->child_count, 1u, __ATOMIC_RELEASE);
        c->parent  = NULL;
        c->sibling = NULL;
        if (n < max) pids[n] = c->pid;
        n++;
    }
    proc_table_lock_release(s);
    return n;
}

// proc_test_children -- the caller's children that nobody has reaped, by pid:
// how many, of which the first `max` land in `pids`.
u32 proc_test_children(int *pids, u32 max) {
    u32 n = 0;
    irq_state_t s = proc_table_lock_acquire();
    for (struct Proc *c = current_thread()->proc->children; c; c = c->sibling) {
        if (n < max) pids[n] = c->pid;
        n++;
    }
    proc_table_lock_release(s);
    return n;
}

// proc_test_kill_child -- kill one of the caller's children, asleep or stopped
// as it may be. False where there is none of that pid that still lives.
bool proc_test_kill_child(int pid) {
    bool killed = false;
    irq_state_t s = proc_table_lock_acquire();
    for (struct Proc *c = current_thread()->proc->children; c && !killed; c = c->sibling) {
        if (c->pid != pid || c->state != PROC_STATE_ALIVE) continue;
        proc_group_kill(c);
        killed = true;
    }
    proc_table_lock_release(s);
    return killed;
}

// proc_test_legate_teardown — run the A-4a legate-scope teardown walk for
// `scope_id`, excluding `except`. Exposes the lockless (proc_for_each) form of
// trigger 2 so the unit test can verify the walk flags every scope member's
// group_exit_msg + spares non-members / kproc -- the actual death step fires at
// the EL0-return die-check, which kernel test threads (EL1) never reach, so the
// flag is the unit-testable observable. No production caller.
void proc_test_legate_teardown(u32 scope_id, struct Proc *except) {
    struct legate_teardown_ctx tctx = { .scope_id = scope_id, .except = except };
    proc_for_each(legate_teardown_cb, &tctx);
}
#endif


// HI-1: a fresh process lookup and pts comparison share ONE lifecycle hold.
// Iterative parent/sibling traversal uses O(1) stack at arbitrary fork depth.
// Returned pointers are borrowed only within that hold, never retained by pts.
struct Proc *proc_pts_live_locked(u64 stripes) {
    if (!stripes) return NULL;
    struct Proc *root = kproc();
    for (struct Proc *q = root; q;) {
        if (q->state == PROC_STATE_ALIVE && proc_stripes(q) == stripes) return q;
        if (q->children) { q = q->children; continue; }
        while (q != root && !q->sibling) q = q->parent;
        if (q == root) break;
        q = q->sibling;
    }
    return NULL;
}

s64 proc_pts_interaction(struct Proc *p, u64 op, struct pts_interaction_call *call) {
    if (!p || !call) return -T_E_INVAL;
    struct pts_wakes wakes = { .n = 0 };
    irq_state_t irq = proc_table_lock_acquire();
    s64 result = proc_pts_live_locked(proc_stripes(p)) == p
        ? pts_interaction_locked(p, op, call, &wakes) : -T_E_NOENT;
    proc_table_lock_release(irq);
    pts_interaction_wake(&wakes);
    return result;
}

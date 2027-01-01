// Thread descriptor — Plan 9 Thread, Thylacine adaptation.
//
// Per ARCHITECTURE.md §7.3. A Thread owns its register context, a kernel
// stack, run state, and Proc backref. P2-A's minimal struct carries
// everything cpu_switch_context needs (struct Context, kstack); per-band
// EEVDF data + scheduler links land at P2-B.
//
// "current thread" is parked in TPIDR_EL1 — ARMv8's per-CPU register
// reserved for OS use. This makes the accessor SMP-correct without a
// per-CPU array indirection: each CPU has its own TPIDR_EL1.

#ifndef THYLACINE_THREAD_H
#define THYLACINE_THREAD_H

#include <thylacine/context.h>
#include <thylacine/types.h>
#include <thylacine/spinlock.h>
#include <thylacine/rendez.h>   // 8a-1b-beta: embedded per-Thread debug_rendez
#include <thylacine/poll.h>     // table_owed, lock_owed

struct CpuSched;
struct Proc;
struct Rendez;
struct exception_context;   // 8a-1c: /proc/<pid>/regs trapframe pointer (debug_trapframe)

// Thread states. P2-A primarily uses RUNNING and RUNNABLE (only those
// transition during context switches). SLEEPING and EXITING land at
// P2-B (wait/wake) and Phase 2 close (exit/reap) respectively.
//
// State values are non-zero so a zero-initialized Thread is detectably
// invalid — kmem_cache_alloc with KP_ZERO returns all-zero memory; the
// Thread is only usable after explicit initialization sets state.
enum thread_state {
    THREAD_STATE_INVALID  = 0,    // zero-initialized; not usable
    THREAD_RUNNING        = 1,
    THREAD_RUNNABLE       = 2,
    THREAD_SLEEPING       = 3,    // P2-B: wait/wake protocol
    THREAD_EXITING        = 4,    // P2 close: exit/reap path
};

_Static_assert(THREAD_STATE_INVALID == 0,
               "THREAD_STATE_INVALID == 0 is the invariant that makes "
               "zero-initialized Thread structs detectably invalid "
               "(P2-A audit R4 F46 close)");

// Thread.caught_wait (ARCH 8.8.3). NONE: not in a wait, or in one that only CPUs
// bound (sleep_brief), so the thread reaches an EL0-return tail soon. UNWINDS: in
// a wait a caught note unwinds, from the moment a table governs the Proc. HOLDS:
// in a wait that rides a caught note out, which the posting walk never designates.
enum caught_wait {
    CAUGHT_WAIT_NONE    = 0,
    CAUGHT_WAIT_UNWINDS = 1,
    CAUGHT_WAIT_HOLDS   = 2,
};

// Thread.queue_mark. NEVER: no run tree has held the thread since it was made
// (KP_ZERO). QUEUED: a run tree took it, and it may since have run, slept or been
// stolen. CLAIMED: a test's claim took it off the tree that held it, and nothing
// has readied it since, so no CPU can reach it.
enum thread_queue_mark {
    THREAD_QUEUE_NEVER   = 0,
    THREAD_QUEUE_QUEUED  = 1,
    THREAD_QUEUE_CLAIMED = 2,
};

// THREAD_MAGIC — sentinel set at thread_create / thread_init; checked at
// thread_free. At offset 0 so SLUB's freelist write naturally clobbers
// it on kmem_cache_free; subsequent thread_free reads the clobbered
// value and extincts (P2-A audit R4 F42 close).
#define THREAD_MAGIC 0x54485244C0DEFADEULL    // 'THRD' || 0xC0DE'FADE

enum { STOP_PARKS, STOP_GIVES_UP, STOP_GAVE_UP };   // Thread.stop_gives_up

struct Thread {
    u64                magic;     // THREAD_MAGIC
    int                tid;
    enum thread_state  state;
    struct Proc       *proc;

    // Saved register context. Valid only when this thread is NOT
    // currently running on any CPU; for the running thread the live
    // CPU registers are canonical and ctx is stale until the next
    // cpu_switch_context call saves into it.
    struct Context     ctx;

    // Kernel stack. 32 KiB of the stack range (mmu.h): the low 16 KiB are never
    // mapped and the high 16 KiB (THREAD_KSTACK_SIZE) are four pages, which may
    // sit anywhere in RAM, so kva_to_pa means nothing here. kstack_base is the
    // LOW address (guard base); ctx.sp is set to kstack_base +
    // THREAD_KSTACK_TOTAL_SIZE (the top) on thread_create and grows down
    // through the 16 KiB usable region, faulting into the guard on overflow.
    //
    // The per-thread guard page IS present (P2-Dc). Normal max kernel thread
    // depth is only ~6 KiB; a "kernel stack overflow" during rfork_stress was
    // NOT honest depth -- it was the #788 use-after-free (thread_free freeing
    // a SLEEPING-but-still-on_cpu thread whose sched() was mid-
    // cpu_switch_context on a host-stalled secondary -> buddy-LIFO recycle of
    // the slot+kstack -> the stalled CPU's late register-save corrupts the
    // recycled thread's ctx.sp -> wild SP faults in its own guard). Fixed by
    // the on_cpu gate in thread_free (DEBUGGING-PLAYBOOK 6.12). A kernel IRQ
    // builds its frame on the interrupted thread's own kstack; only a frame
    // that would land in the guard goes elsewhere (vectors.S el1h_sync).
    void              *kstack_base;
    size_t             kstack_size;

    // Linked-list links into Proc->threads (doubly-linked).
    struct Thread     *next_in_proc;
    struct Thread     *prev_in_proc;

    // P2-Ba: EEVDF / run-tree fields. The scheduler's per-CPU run tree
    // (sched.c) keys on `vd_t`, the timer_now_ns of the thread's last grant of
    // a slice; band selects which of three priority
    // tiers (INTERACTIVE / NORMAL / IDLE — sched.h SCHED_BAND_*) the
    // thread belongs to; weight is the EEVDF weight (default 1; higher
    // → more CPU share — full EEVDF math at P2-Bc).
    //
    // runnable_{next,prev} link the thread into its band's sorted-by-
    // vd_t doubly-linked list. Both NULL when the thread is NOT in any
    // run tree (RUNNING / SLEEPING / freshly-created).
    s64                vd_t;
    u32                weight;
    u32                band;            // SCHED_BAND_* (sched.h)
    struct Thread     *runnable_next;
    struct Thread     *runnable_prev;
    // The CPU whose run tree links this thread (in its band list or as its
    // head); NULL when none does. Written only under that CPU's run-tree lock,
    // by insert_sorted and unlink, so a match read under a CPU's lock is exact:
    // the links alone cannot say which CPU's tree holds a thread that has a
    // neighbour.
    struct CpuSched   *run_tree_owner;

    // P2-Bb + #811 (ARCH §8.8.1): rendez backref. NULL when not sleeping on a
    // Rendez. ONLY the owning Thread mutates it -- SET at register (in sleep /
    // tsleep, under the owner's `wait_lock` + r->lock, with state =
    // THREAD_SLEEPING) and CLEARED on resume (under the owner's `wait_lock`).
    // `wakeup(r)` does NOT clear it (it walks via `r->waiter`, not this field).
    // The group-terminate / interrupt-terminate cascade only READS it, under
    // the peer's `wait_lock` -- the read-only waker->sleeper edge that keeps the
    // #811 lock graph acyclic and lets the cascade `wakeup()` a sleeper's
    // stack-allocated Rendez (Option-A pin) without it being popped. Diagnostic
    // + invariant aid: a SLEEPING thread with rendez_blocked_on != NULL is
    // sleeping on that specific Rendez; a debugger / extinction dump can name
    // the wait condition. (poll/futex still register a single owning Rendez per
    // sleep; the per-fd hooks are a separate poll_waiter list.)
    struct Rendez     *rendez_blocked_on;

    // What is left of this thread's slice, in ns of running. Every charge
    // (switch-out and tick, where run_ns moves) comes off it, a sleep leaves it
    // as it is, and only a grant, which moves vd_t too, refills it to
    // THREAD_SLICE_NS (sched.c grant_slice). Written on the thread's own CPU
    // with IRQs masked, or, for one that has never run, by the ready() that
    // queues it.
    s64                slice_remaining;

    // P2-Cf: SMP wait/wake race close. True while this thread is
    // ACTIVELY RUNNING on some CPU (registers live; saved context in
    // ctx is stale). Set to true by sched() (or thread_switch) when
    // the thread is picked as `next`; cleared to false by the resume
    // path on the destination CPU AFTER cpu_switch_context completed
    // — meaning the thread is fully switched out, ctx is canonical,
    // and another CPU may safely pick this thread without racing
    // mid-save.
    //
    // wakeup() spins on this flag before transitioning a SLEEPING
    // waiter to RUNNABLE: if the waiter is mid-switch, ready() would
    // insert it into a runqueue while it's still being saved on
    // another CPU — peer pick + execution while ctx half-written.
    // Linux's `task->on_cpu`; same role.
    //
    // Accessed via __atomic_load_n / __atomic_store_n with acquire/
    // release ordering so cross-CPU readers see the consistent
    // monotonic transitions.
    volatile bool      on_cpu;

    // SMP redesign (deep-smp-review): CPU-pinned bootstrap thread. True for
    // every per-CPU idle thread (the boot CPU's bootcpu_idle + each
    // secondary's per_cpu_main idle) and for kthread -- all run on a static
    // boot/idle stack (kstack_base==NULL) that belongs to one specific CPU, so
    // try_steal MUST never migrate them (ARCH 8.4.2; modeled as IsPinned in
    // specs/sched_alpha.tla). This is the single clean unstealability predicate
    // that REPLACES the prior (kstack_base != NULL) gate + the g_bootcpu_idle
    // special case (the #860 root cause: g_bootcpu_idle owned a real kstack, so
    // the kstack_base gate did not exclude it). Set once at thread init; never
    // mutated. Occupies on_cpu's tail padding -- no struct-size change.
    bool               cpu_pinned;
    // enum thread_queue_mark: QUEUED at every insert into a run tree, CLAIMED by
    // sched_claim_for_test, each under that tree's lock. thread_free refuses a
    // QUEUED thread that has not exited: it may be on a CPU, a wait list or a
    // tree. Occupies the pad after cpu_pinned -- no struct-size change.
    u8                 queue_mark;

    // HMP foundation (deep-smp-review #864, ARCH §8.4.4): per-task utilization
    // estimate, a PELT-style signal in [0, SCHED_CAPACITY_SCALE]. Accrued while
    // the thread RUNS (sched_tick) and decayed when it blocks (sched() on the
    // SLEEPING path); read by select_target_cpu to bias a heavy task toward a
    // high-capacity CPU on a DECLARED-heterogeneous topology. INERT on uniform
    // targets (QEMU virt / RPi): select_target_cpu short-circuits to the prev
    // CPU when !sched_topology_hetero(), so util is computed but never changes
    // placement. The v1.0 estimator is a simple EWMA; the empirical PELT decay
    // constants + energy model are the deferred EAS tuning (ARCH §8.4.4 "the
    // verification boundary"), landing on real heterogeneous hardware. Occupies
    // the 4 bytes of on_cpu/cpu_pinned tail padding before timerwait_next -- no
    // struct-size change.
    u32                util;

    // P5-tsleep, C8b: deadline-bounded Rendez sleep. A thread inside a
    // deadlined tsleep() is linked on one per-CPU timer base (kernel/sched.c)
    // via timerwait_{next,prev}, sorted by sleep_deadline, an architectural-
    // counter value (timer_get_counter units, 0 = unset). The links and the
    // deadline are touched only under the base's lock; a wake leaves them, and
    // the thread unlinks itself as it runs. sleep_timedout is set by the
    // timeout wake, under r->lock, so tsleep's resume can return
    // TSLEEP_TIMEDOUT. timer_base_cpu is the base's CPU + 1, 0 when on none,
    // written under that base's lock and read without it by the owner.
    // Modeled by specs/tsleep.tla.
    struct Thread     *timerwait_next;
    struct Thread     *timerwait_prev;
    u64                sleep_deadline;
    bool               sleep_timedout;
    u16                timer_base_cpu;

    // P6-pouch-threads (sub-chunk 9): clear-child-tid address — the
    // user-VA of a 4-byte word the kernel atomically zeroes + torpor-
    // wakes on Thread exit (the SYS_THREAD_EXIT path; the SYS_EXITS path
    // also runs it for the main thread). 0 means "not set" (the default
    // from KP_ZERO + the v1.0 SYS_SET_TID_ADDRESS semantics for any
    // Thread that has not registered one). musl's __pthread_setup wires
    // it through SYS_SET_TID_ADDRESS — at sub-chunk 9 the syscall stores
    // the address here so pthread_join's torpor-wait on the same word
    // observes the exit.
    //
    // Concurrency contract (F10 audit close): only the OWNING Thread
    // writes this field (via SYS_SET_TID_ADDRESS, which validates as
    // current_thread()->clear_child_tid = tidptr) and only the owning
    // Thread reads it (at exit time via thread_clear_child_tid_handoff,
    // which runs synchronously inside SYS_THREAD_EXIT / SYS_EXITS on
    // the owning Thread's CPU). Same-thread sequential consistency —
    // no memory-ordering hazard. A FUTURE cross-thread setter (e.g.
    // SYS_SETTID_ADDRESS_FOR_THREAD writing to a peer's tidptr) would
    // require atomic store + appropriate memory ordering AND would
    // need to compose with the alignment-validation gate in
    // thread_clear_child_tid_handoff (F7 audit close).
    //
    // The kernel's exit-time clear+wake is best-effort: if the page is
    // unmapped at the moment of exit (joiner has munmap'd the worker
    // stack), uaccess_store_u32 returns -1 and torpor_wake is skipped.
    // Userspace bug, not ours to fix — but kernel never extincts on it.
    u64                clear_child_tid;

    // P6-pouch-signals-impl (sub-chunk 13a): note-delivery state per Thread.
    //
    // `note_mask`  — bit per NOTE_BIT_* (see <thylacine/notes.h>). Bit set
    //                defers that note (the entry stays queued for a peer or a
    //                later unmask). Before the thread is linked its creator
    //                writes it (rfork_internal, both spawn arms; the link's lock
    //                release orders that store); after, ONLY the owner writes
    //                it: SYS_NOTE_MASK, the phenotype rt_sigprocmask row, SYS_NOTE_WAIT
    //                before its wait, a delivery's store, SYS_NOTED's restore, the
    //                tail's -- never inside a sleep/tsleep/torpor (thread_die_pending
    //                relies on this).
    //
    // `in_handler` — true while an async note handler is RUNNING on this
    //                Thread (between the EL0-return-tail dispatch and the
    //                SYS_NOTED restore). The N-3 re-entrancy guard: the
    //                EL0-return-tail check skips delivery for any Thread
    //                with in_handler == true.
    //
    // `note_saved_*` — the user context snapshot captured at delivery,
    //                  restored at SYS_NOTED(NCONT). Inline rather than
    //                  heap-allocated so delivery is alloc-free (a kmalloc
    //                  failure mid-delivery would silently drop the
    //                  handler invocation, which is a worse failure mode
    //                  than a slightly larger Thread cache slot).
    //                  note_saved_regs[0..30] mirror exception_context's
    //                  x0..x30; sp_el0 / elr / spsr likewise. The same
    //                  layout is restored verbatim into the ctx of the
    //                  SYS_NOTED syscall's exception_context.
    u64                note_mask;
    bool               in_handler;
    // enum caught_wait: the kind of wait the thread is in, published under its
    // wait_lock on entry to sleep/tsleep, where the walk re-checks a pick.
    // Owner-written; KP_ZERO is CAUGHT_WAIT_NONE.
    u8                 caught_wait;
    // ARCH 8.8.3 (dec-2026-10-12-note-target): the caught-note families the
    // posting walk claimed on this thread's behalf -- a designation, the
    // walk's choice of who takes the note. The walk sets bits under this
    // thread's wait_lock; the thread clears them itself (at its EL0-return
    // tail, as it enters a wait that cannot unwind for the family, and at its
    // exit), and thread_caught_note_claim turns one into note_claim when it
    // unwinds. Atomic: written across threads. KP_ZERO; not rfork-propagated;
    // exec clears it.
    u16                note_target;
    // The user-pool pages this thread's kernel memory is charged as (ARCH
    // 7.3.5): THREAD_POOL_PAGES, or 0 for a kproc thread that is the reserve's.
    // Set at create, before anything can free the thread; returned once, by
    // thread_destroy. Carved from in_handler's pad -- no size change.
    u8                 pool_pages;
    // NOTE_WF_* (notes.h), for the call in hand: SYS_NOTE_WAIT and the phenotype's
    // rt_sigsuspend and rt_sigtimedwait set them, and the EL0-return tail ends them.
    // Owner-only; KP_ZERO; a fork, being a call of its own, never sees them set.
    u8                 note_wait_flags;
    // ARCH 7.6.4: the note families posted at this thread by name (tkill,
    // tgkill, pthread_kill, raise). No other thread can take them, whatever its
    // mask. A poster sets a bit holding the Proc's threads_lock; the owner's
    // tail, or a discard or the self-managing mark holding that lock, clears it,
    // each by an atomic op whose old value says who took the note. q->lock does not guard it. KP_ZERO;
    // not inherited by a spawn or a fork; survives exec, as the queue does.
    u16                note_direct;
    u64                note_saved_regs[31];   // x0..x30
    u64                note_saved_sp_el0;
    u64                note_saved_elr;
    u64                note_saved_spsr;
    // The mask to put back (ARCH 8.8.3). While in_handler: the mask the interrupted
    // code ran under, which every delivery writes beside the register block and
    // SYS_NOTED's restore reads, on both phenotypes -- the kernel-side twin of a Linux
    // frame's uc_sigmask (the frame is written for reading). While NOTE_WF_MASK_HELD:
    // the mask a wait of SYS_NOTE_WAIT replaced, which its handler's return or its
    // tail puts back. Never both: such a wait holds the slot only outside a handler.
    // Part of the handler-execution snapshot a fork from inside a handler copies to
    // the child.
    u64                note_saved_mask;
    // SYS_NOTED(NDFLT) needs to know the note name to apply the default
    // action (`exits(name)` for the v1.0 supported set). Captured at
    // EL0-return-tail delivery; cleared when in_handler returns to false.
    // 16 bytes = NOTE_NAME_MAX. Avoids re-popping the queue at NOTED time
    // (which would race with another delivery / fd-read).
    char               note_handling_name[16];

    // P6 #811 (death-interruptible sleep, ARCH 8.8.1): per-Thread wait-lock,
    // the Plan 9 `p->rlock` analog. Protects this Thread's wait registration
    // (`rendez_blocked_on` + its THREAD_SLEEPING transition). Only the OWNING
    // Thread WRITES rendez_blocked_on (set at register, cleared on resume,
    // both under this lock); a group-terminate cascade (proc_group_terminate)
    // takes a peer's wait_lock to READ rendez_blocked_on and wake it, so the
    // cascade-vs-register read/write is serialized (acquire/release on
    // group_exit_msg alone loses the wakeup in the miss case). wait_lock is
    // the OUTERMOST wait-lock: order wait_lock -> a timer base's lock -> r->lock,
    // and it is NEVER held across sched() (a sleeper that held it would
    // deadlock the cascade). Zero (KP_ZERO from the SLUB cache) == unlocked,
    // so no explicit init is needed.
    spin_lock_t        wait_lock;

    // #360 preemption discipline: the number of plain spinlocks THIS thread
    // currently holds (see spinlock.h). Nonzero => preempt_check_irq will not
    // involuntarily deschedule the thread, and sched() asserts it is zero at
    // every voluntary entry (lock-across-sleep is forbidden). PER-THREAD, not
    // per-CPU, deliberately: the count travels with the thread across a
    // migration, so the mid-increment preempt+migrate window that corrupted a
    // per-CPU slot (the #360 first-cut bug: an IRQ reading the pre-increment
    // value passes the gate, the thread migrates, and the store lands in the
    // OLD CPU's slot -- poisoning it non-preemptible forever) is structurally
    // gone: the gate and the RMW target the same thread. Only this thread
    // (and its own nested IRQ handlers, which are inc/dec-balanced before
    // IRQ-return) mutates it. The ONE cross-thread lock handoff -- sched()'s
    // cs->lock pending-release, released by the NEXT thread -- bypasses the
    // count via spin_lock_raw/spin_unlock_raw (sound: sched runs fully
    // IRQ-masked, so that hold is non-preemptible by masking). KP_ZERO init.
    u16                preempt_count;
    // How many of those the code held that an interrupt handler has interrupted; 0 outside
    // one (sched_irq_enter).
    u8                 irq_locks;
    // The CPUs that this thread has to interrupt when it has let go of its last lock, a bit
    // each (sched_call_cpus). Its own, and its handlers', which leave nothing new behind.
    u8                 calls_owed;

    // ARCH 8.12: true while this thread is inside a SYSCALL BODY, which under
    // that chunk runs with interrupts ON and must still never be preempted
    // INVOLUNTARILY. Set at SVC entry, cleared before the EL0-return tail so
    // the #107 syscall-return preempt still fires.
    //
    // IT IS NOT `preempt_count`, AND THAT IS NOT A STYLE CHOICE -- three live
    // assertions forbid a syscall-wide count, each independently:
    //
    //   sched.c   `sched()` extincts on a nonzero count (lock-across-sleep),
    //             and EVERY blocking syscall calls sched().
    //   proc.c    `el0_return_die_check` extincts on "counted spinlock leaked
    //   + sched.c to EL0 return" (#361) -- a syscall-wide count is
    //             DEFINITIONALLY that leak.
    //
    // The two markers mean genuinely different things. `preempt_count` says a
    // plain spinlock is held, and so forbids BOTH an involuntary switch and a
    // voluntary sleep. This one says we are inside a syscall, and forbids only
    // the involuntary switch -- a syscall that sleeps is the common case.
    // `preempt_check_irq` consults it; `sched()` ignores it.
    //
    // Rejected: deciding from the interrupted frame (Linux's user_mode(regs)).
    // It needs no new state, but a kernel THREAD interrupted in kernel code is
    // indistinguishable from a syscall body, and kthreads must STAY preemptible
    // or #810 ("a CPU-bound thread on a secondary cannot monopolize it") is
    // lost. Modelled as `marker` in specs/syscall_irqs.tla; KP_ZERO init.
    u8                 in_syscall;

    // #68 F1: true while this (last-out) Thread runs the pre-ZOMBIE handle
    // close in thread_exit_self. thread_die_pending() returns false while
    // set, so the close's 9P sends / RPC waits / sleeps behave like a live
    // thread's -- group_exit_msg is set on EVERY SYS_EXIT_GROUP (a clean
    // exit_group(0) included), and treating the orderly final close as
    // "dying" short-circuited the dev9p write-behind close-flush (silent
    // data loss for a file left open at a multi-thread exit) and the
    // close-time Tclunk (a server-side fid leak per fd). Set/cleared ONLY
    // by the owning Thread, always around a CLOSE THAT MUST WAIT, and read
    // only by it (thread_die_pending(self), and since DEBUG-FS-DESIGN 5g
    // thread_group_death_pending(self)) -- so the read needs no
    // synchronization. Its waits see no death, so once the group is dying no
    // stop may park them either: proc_stop_requested reads false then (5g,
    // death wins in the exit close). An exits() close in a live group still
    // honours a stop, and the group's death ends that park through its wake
    // condition. A kill that finds the Proc already terminating lifts the
    // hold (PROC_FLAG_EXIT_CLOSE_FORCED, ARCH 7.9.1 part B): the close's waits
    // then unwind as a death, and what it cannot finish goes to the closer.
    // ONE setter, proc_close_handles_at_exit (#68 F1); a second would need the
    // same justification, and a NESTED setter must SAVE AND RESTORE, never
    // bare-clear, or it re-arms the death legs for every later fd in the same
    // table. Fits in the tail padding.
    bool               exit_close_active;
    // IM-1 across a caught note (cons.c, cons_input_read): a frozen console
    // read that a caught note unwound marks its thread, so the thread's next
    // console read re-takes the reader slot by waiting, as a reader frozen
    // through END does, instead of taking the busy guard's -1. Set and consumed
    // by the owning thread only; KP_ZERO inits it false; cleared at exec; not
    // rfork-propagated. A mark the thread never consumes costs its next
    // console read a wait for a busy slot where it would have been refused.
    // Fits the padding after exit_close_active -- no size change.
    bool               cons_frozen_unwound;
    // No death reaches this thread's sleeps while set, not even a kill that
    // forces the final close, and none of them may wait for a server. Two set
    // it: loom_free's SQPOLL kthread join, which abandoned would free a live
    // Thread, and the wait for a fork's copy by who has to change the space
    // even as it dies (addrspace_lock_to_finish). A sleep a death refuses would
    // spin either in a non-preemptible syscall body. Owner-only; a setter saves
    // and restores. Fits the same padding.
    bool               death_held;
    // 8a-1b-beta (I-39; docs/DEBUG-FS-DESIGN.md section 4.2; specs/debug_stop.tla):
    // this Thread's OWN debugger park rendez. A thread observing a debugger stop
    // at its EL0-return tail (el0_return_stop_check) parks here via sleep(); the
    // resume cascade (proc_debug_resume) identifies a debug-parked peer by
    // `rendez_blocked_on == &debug_rendez` and wakes exactly it (never a syscall-
    // sleeper). PER-THREAD (single-waiter -- only this Thread ever sleeps here, so
    // a multi-thread target parks each thread on its own rendez, and the single-
    // waiter Rendez discipline is never violated by a shared park). Its lifetime
    // is the Thread's, so the proc_group_terminate death cascade -- which wakes
    // rendez_blocked_on (== &debug_rendez while parked) under wait_lock -- reaches
    // a stopped thread with no stack-rendez lifetime concern. KP_ZERO (SLUB) inits
    // it to { unlocked, no waiter } -- no explicit rendez_init needed.
    struct Rendez      debug_rendez;

    // 8a-1c (I-39; docs/DEBUG-FS-DESIGN.md section 4.5/5c.6): the EL0-entry
    // trapframe pointer for /proc/<pid>/regs. The trapframe is NOT at a fixed
    // kstack offset -- it lives at (SP_EL1 at the exception - EXCEPTION_CTX_SIZE),
    // which is only kstack_top-288 for a thread's very first entry; for a running
    // thread the outermost EL0 frame sits lower. Captured from the thread's vector
    // `ctx` at TWO points: el0_return_stop_check records it at the RETURN tail (a
    // TAIL-parked thread), and exception_sync_lower_el records it at the EL0-SYNC
    // ENTRY (the #88 fix -- a DETOUR-parked sleeper, proc_stop_sleeper_park,
    // never reaches the tail while stopped, so the entry frame is its ONLY source).
    // Read ONLY while the thread is fully-stopped (parked on debug_rendez, tail or
    // detour), so it is always fresh: the tail-park overwrites with the return ctx;
    // a detour-park is mid-syscall so the entry frame is the current outermost EL0
    // frame; the between-syscalls stale value is never read (a non-parked thread's
    // field is never read). Non-NULL during any syscall of any Proc (harmless -- a
    // non-debugged Proc is never fully-stopped, so it never reads its own).
    struct exception_context *debug_trapframe;

    // 8a-2b-2 (I-39; docs/DEBUG-FS-DESIGN.md section 5.5; specs/debug_step.tla):
    // the arm64 single-step machine, per-THREAD so it follows the thread across
    // an IRQ-preempt migration mid-step (the Linux per-task MDSCR.SS model -- SS
    // is per-PE, so a step must re-arm MDSCR.SS on the destination CPU's
    // ctx-switch-IN, or a migrated step runs free). `debug_ss_armed` = a step is
    // in flight: hwdebug_switch_in sets MDSCR.SS from it (SPSR.SS is armed in the
    // resume trapframe by el0_return_stop_check); the EC 0x32 handler clears it +
    // re-stops. `debug_stepover_va` (0 = none) is the breakpoint VA to SKIP while
    // stepping (the step-over-breakpoint dance: a thread stopped AT a bp would
    // re-trap on the resume instead of stepping, so switch_in loads that bp
    // disabled for this thread's step). Both set only while the target is
    // fully-stopped (the `step` verb, under the target's threads_lock) + on the local
    // CPU under IRQ-mask; read (ACQUIRE) in the ctx-switch install. KP_ZERO inits
    // them (not stepping); NOT propagated by rfork.
    bool               debug_ss_armed;

    // 8c-3 (#89; docs/DEBUG-FS-DESIGN.md 5c.6): the elected 9P reader sets this
    // for its whole blocking recv so a stop UNWINDS the recv, at any byte of a
    // frame (ARCH 8.8.1.1: the client keeps the partial frame) (sleep/tsleep
    // return SLEEP_INTR/TSLEEP_INTR, reusing the death-interrupt propagation the
    // transport recv already tolerates) instead of parking IN PLACE (the 8c-2
    // detour default) -- a reader parked mid-recv holds reader_active and freezes
    // every survivor sharing the client. The caller (client_wait) classifies the
    // recv-return via the STABLE stop_unwound latch (below), NOT by re-reading
    // debug_stop_req (which races an async proc_debug_resume -- the F1 re-audit
    // fix); on a stop-unwind it releases the reader role, hands it to a survivor,
    // then parks role-free + re-elects on resume. A
    // sleep with it clear parks in place (8c-2, preserves the syscall); every
    // wait inside the 9P client sets it (the waiters-and-stops amendment). A wait
    // for a fork's copy sets it too while it holds copies off (addrspace_await_copy).
    // Owner-only access (only the thread reads/writes its own flag,
    // in program order -- no atomic needed); set/cleared around one wait, never
    // persists past it; KP_ZERO inits it false; NOT propagated by rfork. Fits the
    // debug_ss_armed padding -- no struct-size change.
    bool               stop_unwinds;

    // 8c-3 (#89): the elected 9P reader sets this for its WHOLE recv tenure
    // (reader_recv_frame entry..exit), beside stop_unwinds: it marks the sleep
    // as the reader's recv. The caught arm latches note_unwound for it (so the
    // client hands the role off), and the pipe read takes it to mean the
    // client's opt-in, recv_caught_ok, decides. (Until 2026-10-06 it also made
    // a mid-frame reader block through a stop, a death and a caught note; ARCH
    // 8.8.1.1.) Same padding, no size change.
    bool               stop_no_park;

    // 8c-3 (#89; F1 re-audit fix): the STABLE "my recv was stop-unwound" latch
    // (at any byte). The sched detour's stop_unwinds branch returns SLEEP_INTR
    // -- byte-identical to a death-interrupt AND a transport error -> the client
    // classifier cannot tell them apart by return value. It USED to re-derive the
    // stop case by re-reading debug_stop_req (client_stop_pending), but that flag
    // is cleared ASYNCHRONOUSLY by proc_debug_resume (debugger detach/death via
    // devproc_debug_release_cb; NOT under c->lock), so a resume in the recv-return
    // -> classify window turned a benign stop-unwind into a spurious
    // client_mark_dead_locked of the SHARED session (whole-FS DoS). This latch is
    // SET by the detour and READ+cleared by the SAME reader thread at the
    // classifier, so a concurrent resume cannot flip it. Reset false at
    // reader_recv_frame entry; KP_ZERO inits it false; owner-only; not
    // rfork-propagated.
    bool               stop_unwound;

    // 11b-9p (item 11, ARCH 8.8.3): the caught-note twin of stop_unwound. SET by
    // the sched caught branch when it unwinds a thread that is inside the
    // reader's recv (stop_no_park set), at any byte; READ+cleared by
    // the SAME reader thread at the client_wait classifier. A caught note must
    // unwind the elected 9P reader with a role HANDOFF (not re-block like a stop),
    // so the classifier needs a stable signal disjoint from stop_unwound. Reset
    // false at reader_recv_frame entry; owner-only; not rfork-propagated.
    bool               note_unwound;

    // 11b-9p: may a caught note end the reader's recv? reader_recv_frame sets this from
    // its caught_ok param around do_reader_recv_frame; srvconn_client_recv reads it to
    // pick tsleep_noteintr vs tsleep. The one caller that says no waits for an op that a
    // note has interrupted already: the note stays pending, so the recv would end at once,
    // every time. Owner-only; cleared at recv exit.
    bool               recv_caught_ok;

    // ARCH 8.8.3 (signal(7)'s list): may a CAUGHT note unwind this thread's
    // current wait? False by default, so every wait can only be killed (death
    // still unwinds it) unless its syscall said otherwise: the vivarium
    // dispatcher sets it for a Linux call on the list, syscall_dispatch clears
    // it on the way out, and userland_demand_page clears it around a page-in.
    // Owner-only; KP_ZERO inits it false; not rfork-propagated. Fits the
    // padding before debug_stepover_va -- no size change.
    bool               note_interruptible;

    // Whether a stop parks this thread inside the 9P client's handshake (STOP_PARKS), or ends
    // the handshake there: STOP_GIVES_UP going in, STOP_GAVE_UP once a stop has. For the one who
    // opens a service's name for everybody that waits for it (9p_attach.c, again_open).
    // Owner-only; set around that one call; KP_ZERO inits it STOP_PARKS; not rfork-propagated.
    // The last byte of the padding before debug_stepover_va -- no size change.
    u8                 stop_gives_up;

    u64                debug_stepover_va;

    // prowl-1 (docs/PROWL-DESIGN.md section 3.1; I-8/I-17 untouched): cumulative
    // on-CPU time telemetry. run_ns accumulates (now - switched_in_at) at every
    // switch-OUT and at every tick the thread is running on (so a thread that
    // keeps its CPU is charged within a tick); the per-Proc cpu_ns a /proc reader reports is the sum over
    // p->threads (proc_cpu_ns, under p->threads_lock). NO scheduling decision
    // reads run_ns; the same amounts come off slice_remaining, which is policy.
    //
    // Concurrency: run_ns is written at this thread's own switch-out and by
    // the tick that interrupts it, both on the one CPU it is running on with
    // IRQs masked (I-21 on_cpu -- a thread is never on two CPUs), so there is
    // a single writer at a time. A cross-Proc reader (devproc / devctl)
    // uses __atomic_load_n and the writer __atomic_store_n for a coherent
    // snapshot -- the page_count/thread_count lockless-reader pattern. RELAXED
    // is sufficient: the value is a monotonic counter the reader diffs across
    // polls (htop's method); no other memory is ordered against it.
    //
    // switched_in_at is the instant run_ns was last brought up to (the last
    // switch-IN, or the last tick's fold; timer_now_ns). It is owner-local --
    // set at switch-in and by the tick, read at switch-out, all on this
    // thread's own CPU (a thread does not migrate WHILE running) -- so it needs
    // no atomics. 0 == "never stamped": the boot thread + the per-CPU idles
    // become current WITHOUT a sched() switch-in stamp, so their first charge
    // would compute (now - 0) = a bogus ~uptime delta; it only stamps them
    // instead, dropping that one-time boot-era fragment. KP_ZERO inits
    // both to 0; NOT propagated by rfork (a child accrues its own time).
    u64                run_ns;
    u64                switched_in_at;

    // prowl-3a (docs/PROWL-DESIGN.md section 3.3; I-8/I-17 untouched): the
    // per-thread scheduler-introspection counters -- the /proc/<pid>/sched
    // substrate. nsleeps and nmigrations are telemetry alone. nsched and last_cpu
    // are policy too: ready_on grants a thread with nsched == 0, which has never
    // run, its first slice, behind those that wait (I-8), and a pinned one that has
    // run is placed on last_cpu alone. So only a switch-in may move nsched, and
    // nothing may reset it.
    //
    // Same single-writer discipline as run_ns (all stamped at the ONE switch
    // chokepoint in sched()): nsched / last_cpu / nmigrations are written when
    // THIS thread is switched IN, by the single CPU that picked it (a thread is
    // picked by exactly one CPU -- I-21 on_cpu -- so there is one writer);
    // nsleeps is written when it is switched OUT while SLEEPING, on its single
    // running CPU. A cross-Proc reader (devproc / devctl) uses __atomic_load_n
    // against the writer's __atomic_store_n for a coherent snapshot; RELAXED
    // suffices -- these are monotonic counters the reader diffs across polls
    // (htop's method), with no other memory ordered against them.
    //
    //   nsched       -- times switched IN (got the CPU): the dispatch count. A
    //                   high rate flags scheduler CHURN -- a thread re-dispatched
    //                   thousands of times/sec (a sleep/wake thrash, or a yield
    //                   storm UNDER CONTENTION). NOTE it does NOT move for a SOLO
    //                   busy-yielder on an otherwise-idle system: the #33
    //                   sched_yield_hint fast-path skips the switch when the local
    //                   queue holds only the pinned idle, so THAT case (the
    //                   HVF-idle regression, DEBUGGING-PLAYBOOK 6.17) is named by
    //                   %CPU / run_ns, not nsched -- nsched is the complementary
    //                   "is it thrashing the scheduler" signal.
    //   nsleeps      -- times switched OUT voluntarily (state == SLEEPING) --
    //                   the "parks" the process list surfaces (OQ-5). No
    //                   reader outside /proc, and none has ever driven a
    //                   scheduling decision. poll's noise backstop briefly
    //                   read its own thread's nsleeps across a pass; it was
    //                   replaced by the preemption point, itself since deleted (ARCH 8.12), because what that
    //                   read could establish was per-THREAD while the
    //                   obligation it served belongs to the CPU.
    //   nmigrations  -- times dispatched on a DIFFERENT CPU than the previous
    //                   dispatch (the first-ever dispatch is skipped via the
    //                   nsched == 0 guard, so it is not miscounted as a move
    //                   off the KP_ZERO last_cpu).
    //   last_cpu     -- the CPU this thread most recently ran on (meaningful
    //                   only once nsched > 0; the Linux /proc/<pid>/stat
    //                   "processor" field). u16 spans DTB_MAX_CPUS with room.
    //
    // KP_ZERO inits all to 0; NOT propagated by rfork (a child accrues its own).
    u64                nsched;
    u64                nsleeps;
    u64                nmigrations;
    u16                last_cpu;
    // ARCH 8.8.3: the caught-note families whose unwind this thread claimed
    // (thread_caught_note_claim), mirrored in Proc.note_caught's claim half. A
    // claim ends at the thread's next EL0-return tail, delivered or not
    // (notes_deliver_at_el0_return releases it). Owner-only; KP_ZERO inits it
    // 0; not rfork-propagated; exec clears it. Carved from this pad when a
    // family word outgrew the byte beside note_interruptible.
    u16                note_claim;
    // NOTE_BREAK_* (notes.h; SYS_NOTED's NINTR): a handler told the interrupted code
    // that its next system call does not wait. Owner-only; KP_ZERO. Every call's entry
    // and every delivery write it whole, so exec has nothing to clear; a fork from
    // inside a handler copies the part that is the handler's.
    u8                 note_break;
    // Has a job stop of this Proc ended since this thread last asked whether it may
    // read its terminal (PTY-DESIGN 4.2)? Set by the resume under p->threads_lock,
    // before it lifts the stop; cleared by the thread, before it asks.
    bool               job_continued;
    // A note of this thread's waited for a fork's copy, and no other begins until its frame is
    // written (notes_deliver_tail). A death before that gives the hold back (exits_term).
    // Owner-only; KP_ZERO inits it false; not rfork-propagated. In the padding: no size change.
    bool               note_holds_copies;
    // A stop waits for what this thread does while set: none of its sleeps parks for one, and
    // none unwinds for one, so it parks at the first sleep behind, or at its EL0 return. For a
    // thread that others wait for, and that nobody but its server can hold up (dev9p.c, a flush
    // of held writes): parked there it would hold them for as long as its user likes. A death and
    // a caught note end its waits as ever. Owner-only; a setter saves and restores; KP_ZERO;
    // not rfork-propagated. The last byte of the padding: no size change.
    bool               stop_held;

    // Task #96: the FP/SIMD half of the note-delivery context save.
    //
    // `note_saved_regs` above preserves x0-x30/sp/elr/spsr across a handler;
    // this preserves V0-V31 + FPSR + FPCR. Both are needed for the same
    // reason and neither is optional: a handler runs on THIS thread with no
    // context switch, so cpu_switch_context's eager FP save (which covers a
    // thread switched OUT) never fires, and the handler's first autovectorised
    // memcpy or float operation silently corrupts the interrupted
    // computation's registers.
    //
    // ctx.fp_v cannot serve here. It is the switch-out slot: if the handler
    // is preempted, cpu_switch_context stores the HANDLER's FP state into it
    // and the interrupted snapshot is gone.
    //
    // Inline rather than heap for the same reason the GP block is (see
    // note_saved_* above): delivery must be alloc-free, because a kmalloc
    // failure mid-delivery would silently drop the handler invocation.
    // Costs 520 B/Thread; the dedicated "thread" kmem_cache goes from 3 to 2
    // objects per 4 KiB slab, ~100 KiB total at v1.0 thread counts.
    //
    // _Alignas(16) is REQUIRED, not decorative: fp_save_area/fp_restore_area
    // reach it with STP/LDP (SIMD&FP) pair instructions.
    _Alignas(16) u8    note_saved_fp[FP_AREA_SIZE];

    // The walks this thread owes while it holds g_proc_table_lock
    // (proc_wake_or_owe), drained by its proc_table_lock_release before the
    // release returns (specs/poll_owed.tla ChainDrained): empty whenever the
    // thread is outside the lock. Under g_proc_table_lock.
    struct poll_owed_chain table_owed;

    // The walks this thread owes while it holds a deferring lock (a 9P
    // client's c->lock, g_dev9p_poll_lock), and how many it holds: the
    // release that leaves it in none drains the chain (specs/poll_defer.tla
    // ChainDrained). Only this thread touches either.
    struct poll_defer_chain lock_owed;
    u32                     defer_depth;

    // ARCH 8.8.3, the kernel's restart. For the call in hand: may the tail re-issue
    // it (note_restartable, set where note_interruptible is), did a wait of it
    // unwind for a caught note (note_call_unwound, set by thread_caught_note_-
    // unwinds, and not note_unwound, the 9P reader's), and the x0 it came in with
    // (note_call_x0). syscall_dispatch_body sets them and the EL0-return tail
    // ends them, so a tail reached from anything but a syscall finds them clear.
    // Owner-only; KP_ZERO inits them; not rfork-propagated.
    bool                    note_restartable;
    bool                    note_call_unwound;
    // Why this thread's last Dev.walk or walk_attrs returned NULL, as a T_E_* code, 0
    // for a plain miss (dev_walk_failed, read by dev_walk; ERRORS.md ER-2). A slot, since
    // c can be a shared Spoor and the query form has no nc, and only dev9p has a reason to
    // give. Sits in defer_depth's trailing pad. Owner-only; KP_ZERO inits it; not rfork-propagated.
    u16                     walk_errno;
    u64                     note_call_x0;

    // The account paying for pool_pages, with a reference for as long as it does.
    // NULL exactly when pool_pages is 0. Set and cleared with pool_pages.
    struct MemoryAccount   *pool_sponsor;
};

_Static_assert(sizeof(struct Thread) == 1808,
               "queue_mark (a u8) went into the pad after cpu_pinned -- no size change. "
               "Before that run_tree_owner (a pointer) went in after runnable_prev: 1792 -> "
               "1808 (measured with -fdump-record-layouts); the thread cache "
               "keeps 2 objects per 4 KiB slab. "
               "Before that MM-1 appended pool_sponsor (a pointer), and item 11c appended "
               "note_restartable + note_call_unwound (2 bools) + walk_errno (u16) "
               "into defer_depth's trailing pad and note_call_x0 (u64) after it: "
               "1776 -> 1792, with no pad; the thread cache keeps 2 objects per "
               "4 KiB slab. "
               "Before that the deferred-walk chunk appended lock_owed (a pointer) + "
               "defer_depth (u32) after table_owed: 1760 -> 1776 (12 bytes + "
               "4 trailing pad to the 16-byte alignment); the thread cache "
               "keeps 2 objects per 4 KiB slab. "
               "Before that the poll hook chunk appended table_owed (a pointer) after "
               "note_saved_fp, into the 8 bytes of tail pad -- NO size change. "
               "Before that: notetarget carved note_target + caught_wait (2 x u8) from "
               "in_handler's explicit pad -- no size change. "
               "aux item 7 (2026-08-17) inserted note_saved_mask (u64) after "
               "note_saved_spsr: every later field moves +8 and the 8-byte "
               "alignment pad before the _Alignas(16) note_saved_fp absorbs it "
               "(fp stays at 1232; measured with -fdump-record-layouts, not "
               "derived) -- NO size change. "
               "task #96 appended note_saved_fp[520] (_Alignas(16)) -- the "
               "FP/SIMD half of the note-delivery context save: 1232 -> 1760 "
               "(520 payload + 8 trailing pad to the struct's 16-byte "
               "alignment). DELIBERATE and load-bearing: without it a note "
               "handler's first autovectorised memcpy or float operation "
               "silently corrupts the interrupted computation's V registers. "
               "The dedicated `thread` kmem_cache drops from 3 to 2 objects "
               "per 4 KiB slab (~100 KiB total at v1.0 thread counts) -- the "
               "cost was weighed against a lazy/heap area and rejected "
               "because delivery must stay alloc-free. "
               "prowl-3a appended the scheduler-introspection counters "
               "nsched + nsleeps + nmigrations (3 x u64) + last_cpu (u16) + "
               "pad at the tail: 1200 -> 1232 (READ-ONLY telemetry, the "
               "/proc/<pid>/sched substrate). "
               "prowl-1 appended run_ns + switched_in_at (2 x u64, the on-CPU "
               "time telemetry) at the tail: 1184 -> 1200. "
               "8c-3 appended stop_unwinds + stop_no_park + stop_unwound (bools) in "
               "the debug_ss_armed padding -- no size change (#89 reader-role-release "
               "+ the F1 frame-atomic block-through + the F1-re-audit stop-unwound "
               "classifier latch). "
               "11b-9p (item 11) appended note_unwound + recv_caught_ok (2 bools) in "
               "the stop_unwound -> debug_stepover_va padding -- no size change "
               "(the caught-note reader unwind classifier + the WAIT-path recv gate). "
               "8a-2b-2 appended debug_ss_armed (bool) + debug_stepover_va (u64) "
               "for the single-step machine: 1168 -> 1184. "
               "8a-1c appended debug_trapframe (8-byte struct exception_context* "
               "for /proc/<pid>/regs); the 16-aligned struct pads 1152 -> 1168. "
               "struct Thread size pinned at 1136 bytes (P6 #811 appended a "
               "tail spin_lock_t wait_lock -- death-interruptible sleep, "
               "ARCH 8.8.1; 1120 -> 1136 incl. tail padding). P6-pouch-signals-"
               "impl (sub-chunk 13a) appended note_mask + in_handler + the "
               "user-context save block (note_saved_regs[31] + sp_el0 + elr "
               "+ spsr) + note_handling_name[16] = 304 bytes after the 816-"
               "byte P6-pouch-threads baseline. SLUB cache slot grows "
               "accordingly. Adding ANY further field will grow the cache "
               "further; update this assert deliberately so the change is "
               "intentional.");
_Static_assert(__builtin_offsetof(struct Thread, magic) == 0,
               "magic must be at offset 0 (P2-A audit R4 F42)");

// Default kernel stack size per thread. 4 pages × 4 KiB = 16 KiB.
// Matches ARCHITECTURE.md §7.3 (THREAD_STACK_SIZE = 16 KiB).
//
// A 16 KiB guard BELOW the kstack, the same size though it costs nothing: it is
// address space in the kernel stack range (mmu.h), with no memory behind it. A
// span twice the stack's size, aligned to itself, is what lets vectors.S tell a
// guard address from a stack address by one bit; and no frame the compiler lays
// out jumps a guard that large.
#define THREAD_KSTACK_SIZE         (16 * 1024)
#define THREAD_KSTACK_GUARD_SIZE   (16 * 1024)
#define THREAD_KSTACK_TOTAL_SIZE   (THREAD_KSTACK_SIZE + THREAD_KSTACK_GUARD_SIZE)
#define THREAD_KSTACK_PAGES        4u                 // what backs the usable half
#define THREAD_KSTACK_GUARD_PAGES  4u                 // the guard's span, unbacked

#ifdef KERNEL_TESTS
// A block as large as a stack's whole span, for fixtures that fake a stack in the
// direct map.
#define THREAD_KSTACK_TOTAL_ORDER  3
#endif

// What a user Proc's thread costs the user pool (mm/phys.h, ARCH 7.3.5): the
// stack's pages plus one page for its slot. kproc's threads cost it nothing.
#define THREAD_POOL_PAGES          (THREAD_KSTACK_PAGES + 1u)

// Freed stacks kept mapped, for the next create: 512 KiB of the TCB reserve
// (phys.h) at most.
#define THREAD_KSTACK_CACHE_MAX    32

// The kernel-stack WATERMARK (ARCH 8.12).
//
// It exists because two things were true at once: ARCH 8.1's chunk puts an IRQ
// frame on a syscall stack that has never carried one, and NOTHING IN THE TREE
// COULD REPORT STACK DEPTH AT ALL. The bound that sized the chunk is a static
// measurement (`-fstack-usage` over a call graph whose indirect edges resolve
// through DWARF), and 797 indirect call sites stay unfollowed in it -- so it is
// a LOWER bound, and a lower bound with ~4 KiB of headroom deserves a witness
// rather than trust. Linux carries the same instrument for the same reason
// (CONFIG_DEBUG_STACK_USAGE).
//
// The usable region is filled with THREAD_KSTACK_POISON when a stack is made and
// again when a dead thread's comes back, and scanned upward from the guard
// for the first word that is not poison. That word is the deepest the stack
// has EVER reached, not the depth right now.
//
// Reading a RUNNING thread's watermark is safe and its answer is honest: a
// running thread can only push the frontier LOWER, so a concurrent write can
// make the reported depth deeper but never shallower. The caller must pin the
// Thread (the #95 proc-walk discipline); the scan itself needs no lock.
#define THREAD_KSTACK_POISON  0x5354414b57415445ULL   // "STAKWATE", big-endian

u32  thread_kstack_used(const struct Thread *t, u32 *budget_words);

#ifdef KERNEL_TESTS
// How many freed stacks the cache holds, and release every one of them to the
// buddy (answers how many it released).
u32  thread_kstack_cache_count(void);
u32  thread_kstack_cache_drain(void);
u32  thread_kstack_slots_in_use(void);   // the range's slots taken, cached stacks included
u32  thread_kstack_pages_in_use(void);   // pages mapped in the range
// Makes one step of the next new stack's making fail: 1 to THREAD_KSTACK_PAGES a
// page, +1 the slot, +2 the map. Pending reads it back, 0 once it has fired.
void thread_kstack_refuse_step(u32 step);
u32  thread_kstack_refuse_pending(void);
#endif // KERNEL_TESTS

// "current thread" is held in TPIDR_EL1, the per-CPU OS-use register.
// Accessed by inline mrs / msr — no function call overhead in the
// hot path. Returns NULL before thread_init runs (TPIDR_EL1 is zero
// at boot from BSS-default).
static inline struct Thread *current_thread(void) {
    u64 v;
    __asm__ __volatile__("mrs %0, tpidr_el1" : "=r"(v));
    return (struct Thread *)(uintptr_t)v;
}

static inline void set_current_thread(struct Thread *t) {
    __asm__ __volatile__("msr tpidr_el1, %0" :: "r"((u64)(uintptr_t)t) : "memory");
}

// Bring up the thread subsystem. Allocates the kernel thread (TID 0),
// wires it to kproc (set up by proc_init), parks it in TPIDR_EL1 as
// the current thread. Must be called after proc_init (so kproc exists)
// and after slub_init (for the SLUB caches).
//
// The boot CPU was already running on the boot stack — kthread's ctx is
// initialized to zero; the FIRST cpu_switch_context call out of kthread
// will save the live registers into kthread.ctx. No "initial save" is
// needed.
void thread_init(void);

// Accessor for the kernel thread (TID 0). Returns NULL before thread_init.
struct Thread *kthread(void);

// P2-Cd: allocate the idle Thread for a secondary CPU.
//
// Same role kthread plays on the boot CPU: a Thread descriptor that
// sched_init records as "this CPU's idle." Doesn't own a kstack — the
// thread runs on the per-CPU boot stack already in use by per_cpu_main
// (the trampoline assigned that stack via SP_EL0 in start.S).
//
// State = THREAD_RUNNING (the caller is "running" as this thread by
// the time sched_init is called); ctx is zero-initialized and gets
// filled in by the first cpu_switch_context save (same pattern as
// kthread).
//
// Caller is expected to:
//   1. Call thread_init_per_cpu_idle(cpu_idx) on this CPU.
//   2. set_current_thread(returned).
//   3. sched_init(cpu_idx) — records the returned thread as this
//      CPU's idle.
//   4. Enter the per-CPU idle loop.
//
// Returns NULL on OOM (Thread alloc fail). cpu_idx >= 1 only — CPU 0's
// idle is the dedicated bootcpu_idle thread (thread_create_bootcpu_idle).
struct Thread *thread_init_per_cpu_idle(unsigned cpu_idx);

// SMP redesign (ARCH §8.4.2): allocate cpu0's idle Thread on a dedicated BSS
// stack with first-switch-in ctx (thread_trampoline → blr `entry`). CPU-pinned,
// band=IDLE, kstack_base==NULL. `stack_top` is the 16-aligned high edge of the
// dedicated BSS stack. Readied into cpu0's run_tree[IDLE] by
// sched_install_bootcpu_idle. Returns NULL on OOM. Retires the old off-tree
// real-kstack g_bootcpu_idle.
struct Thread *thread_create_bootcpu_idle(void (*entry)(void), void *stack_top);

// Create a kernel thread of `proc` running `entry`. SLUB-allocates the
// Thread descriptor + 16 KiB kernel stack via alloc_pages(order=2);
// initializes ctx so the first switch-into the new thread lands at the
// trampoline which then blr's `entry`. Adds to proc->threads list.
//
// Returns NULL on OOM (Thread alloc fail or kstack alloc fail; cleanup
// is internal), when the user pool refuses the thread's charge (a non-exempt
// Proc's thread costs THREAD_POOL_PAGES, ARCH 7.3.5), or when the id space is
// spent (proc_id_space_spent: a permanent refusal, not a retryable one). A
// Proc's first thread takes the pid as its tid; every later one draws a fresh
// id (ARCH 7.3.4).
//
// `entry` takes no argument. For arg-passing (P2-D rfork), use
// thread_create_with_arg below.
//
// At P2-A, entry must not return — the trampoline halts on WFE if it
// does. P2-D adds exits() as the structured termination path.
struct Thread *thread_create(struct Proc *proc, void (*entry)(void));

// P2-D: same as thread_create but passes `arg` in x0 to `entry`.
// Internally sets ctx.x20 = arg; thread_trampoline does `mov x0, x20`
// before `blr x21` (entry pointer). The trampoline behavior is identical
// for both forms — thread_create is exactly thread_create_with_arg with
// arg=0; the call sites differ only in the entry signature they
// document.
struct Thread *thread_create_with_arg(struct Proc *proc,
                                      void (*entry)(void *),
                                      void *arg);

// A kproc kthread that works for `owner` (a Loom's SQPOLL poller): it lives
// and dies in kproc, but its kernel memory is charged to the user pool as
// `owner`'s thread would be, refused when the pool refuses `owner`. The charge
// needs nothing of `owner` after the create: it returns when the thread is freed.
struct Thread *thread_create_kthread_for(struct Proc *owner,
                                         void (*entry)(void *),
                                         void *arg);

// P6-pouch-threads (sub-chunk 9): create a USER-mode Thread in `proc`.
// Sibling of thread_create_with_arg, but instead of running `entry` in
// EL1 the new thread will eret to EL0 at user_entry_va running on
// user_sp_va, with x0 = user_arg and TPIDR_EL0 = user_tls_va.
//
// SLUB-allocates the Thread descriptor + 16 KiB kstack (same kstack
// layout as the EL1-side helpers) and builds the thread's EL0 frame at the
// top of the kstack; the first cpu_switch_context into the new thread lands
// at thread_user_trampoline, which takes the EL0-return tail over that frame
// (thread-model C7), so a thread spawned into a stopped Proc parks before its
// first instruction.
//
// Caller-provided values are NOT validated here — the syscall handler
// is responsible for the user-VA bound + alignment checks. They are
// programmed verbatim into the frame's ELR / SP_EL0 and ctx's TPIDR_EL0;
// a malformed address will fault at EL0 (which translates into a
// user-mode extinction for the misbehaving Proc, not a kernel issue).
//
// Returns the new Thread on success, NULL on OOM (Thread cache or
// kstack alloc fail) or a spent id space (proc_id_space_spent).
struct Thread *thread_create_user(struct Proc *proc,
                                  u64 user_entry_va,
                                  u64 user_sp_va,
                                  u64 user_arg,
                                  u64 user_tls_va);
// The same Thread, built but NOT linked into `proc`: the user spawn arms admit
// it with proc_thread_admit, or free it with thread_free_unlinked.
struct Thread *thread_alloc_user(struct Proc *proc,
                                 u64 user_entry_va,
                                 u64 user_sp_va,
                                 u64 user_arg,
                                 u64 user_tls_va);

#ifdef KERNEL_TESTS
// LINEAGE L-3b: build the child's EL0 frame for a forked Thread.
//
// The DECISION half of thread_create_forked, split out because it is the part
// worth stating and the part a unit test can reach: `dst` becomes `src` with
// exactly two edits.
//
//   regs[0] = 0    the child's return value from the syscall it never made.
//                  This is the whole of "fork returns twice": both Threads
//                  resume at the same ELR, and x0 is the only thing that tells
//                  them apart.
//   sp      = child_sp
//                  MANDATORY, not optional -- a child sharing its parent's
//                  address space AND its stack pointer would corrupt both
//                  frames on the first push. The caller validates it.
//
// Everything else is copied verbatim, and each omission is deliberate:
// `elr` (resume at the same instruction), `spsr` (the child inherits the
// parent's PSTATE -- NZCV matters if a conditional follows the syscall, and
// the mode bits cannot be EL0-forged because the hardware wrote them), and
// x1..x30 (the child continues the parent's C frame, so its callee-saved
// registers and its LR must be the parent's).
//
// `esr`/`far` are copied too and are meaningless for the child -- they
// describe the parent's trap. Nothing reads them on the return path.
void fork_frame_init(struct exception_context *dst,
                     const struct exception_context *src,
                     u64 child_sp);
#endif // KERNEL_TESTS

// LINEAGE L-3b: create a USER-mode Thread that RESUMES a saved EL0 frame
// rather than entering at a fresh entry point.
//
// The third creation shape, and the one a fork needs: thread_create_user
// enters EL0 at (entry, sp, arg) because SYS_THREAD_SPAWN's caller hands the
// kernel a continuation, but the raw `clone`/`rfork` contract has no entry
// point at all -- the child resumes where the parent was, and userspace pops
// its own function pointer afterwards (musl's aarch64 clone.s is literally
// `cbz x0,1f` / `ldp x1,x0,[sp],#16` / `blr x1`). So the kernel must restore a
// frame, not construct one.
//
// `frame` is the PARENT's live EL0 trapframe -- for a syscall that is the
// `ctx` syscall_dispatch already holds. It is copied (via fork_frame_init)
// onto the top of the child's own fresh kernel stack, exactly where
// KERNEL_ENTRY would have built it, and ctx.sp points at it; the child's
// first switch-in lands in thread_user_trampoline, which takes the shared
// EL0-return tail over that frame, exactly as a spawned thread's first entry
// does (thread-model C7).
//
// FP/SIMD is inherited from the LIVE registers (fp_save_area), not from the
// caller's saved Context -- the caller is running, so its Context holds
// whatever it had at its last switch-OUT, which is stale. POSIX fork copies
// FP state; none of L-3's own consumers read it across the call, but leaving
// it zeroed would be a divergence with no reason behind it.
//
// `child_tls` is programmed verbatim, exactly as in thread_create_user. The
// fork ABI's "0 means inherit the caller's TPIDR_EL0" rule is resolved by the
// syscall handler before it gets here -- that layer has the caller in scope,
// and the live TLS base is in a system register, not in the caller's saved
// Context (which holds its last switch-OUT value).
//
// Caller-provided values are NOT validated here (same contract as
// thread_create_user): the syscall handler owns the bound + alignment checks.
//
// Returns the new Thread on success, NULL on OOM or a spent tid space.
struct Thread *thread_create_forked(struct Proc *proc,
                                    const struct exception_context *frame,
                                    u64 child_sp,
                                    u64 child_tls);
// Built but not linked, as thread_alloc_user.
struct Thread *thread_alloc_forked(struct Proc *proc,
                                   const struct exception_context *frame,
                                   u64 child_sp,
                                   u64 child_tls);

// Release a Thread descriptor + its kstack, only once the thread is dead: an
// exited kernel thread, by its joiner, or a thread no run tree has held since it
// was made or claimed off one (sched_claim_for_test), by its creator. Caller must
// ensure the thread is not current (current_thread() != t). An exited user thread
// is thread_reap_dead's. Extincts on violation, a readied thread that has not
// exited included.
void thread_free(struct Thread *t);

// The thread list's link (ARCH 7.3.1), under the caller's hold of the Proc's
// threads_lock; it counts the thread live. thread_free_unlinked frees a thread
// that was never admitted to a list.
void thread_link_into_proc_locked(struct Thread *t, struct Proc *p);
void thread_free_unlinked(struct Thread *t);

// The free of an exited user thread, by the resume path of its last switch-out
// and by nothing else (ARCH 7.3.2, I-48): IRQs masked, on_cpu just cleared, no
// lock held. Folds its run time and stack depth into the Proc, clears a debug
// focus naming it, unlinks it and frees it.
void thread_reap_dead(struct Thread *t);

// The one writer of state = THREAD_EXITING: under t->proc's threads_lock, and
// it takes t out of live_threads. Nothing t runs after it may sleep.
void thread_commit_exiting_locked(struct Thread *t);

// A kernel thread's terminal commit on its own Proc (kproc, or a test's), with
// the lock taken here. The caller keeps IRQs masked from before this call to
// its final sched().
void thread_kthread_retire(void);

// Direct context switch from current_thread to `next`. Updates state
// fields (prev → RUNNABLE, next → RUNNING), parks `next` in TPIDR_EL1,
// then calls cpu_switch_context.
//
// At P2-A this is the only way to multitask — there's no scheduler yet.
// Test code uses it to demonstrate the switching primitive works
// end-to-end; subsequent sub-chunks add the EEVDF dispatch on top.
//
// IRQ masking (#101): thread_switch masks IRQs across its entire
// mutate+switch+resume window (spin_lock_irqsave(NULL)), because the
// set_current_thread(next)-before-cpu_switch_context sequence leaves a torn
// state and the timer IRQ now drives preemption (vectors.S IRQ-from-EL1 ->
// preempt_check_irq -> sched()). Without the mask a tick landing in the window
// corrupts the switch. This mirrors sched()'s own discipline; the mask is
// balanced per-thread (the saved state rides prev's kstack, restored when prev
// is switched back to). The stale pre-#101 comment ("P2-A does NOT mask IRQs")
// was written when preemption-via-IRQ did not yet exist.
//
// Between switches `next` runs with IRQs on, and a tick that ends its slice queues it
// like any thread: thread_free refuses it from then on. A test holds it first
// (test_thread_direct).
void thread_switch(struct Thread *next);

#ifdef KERNEL_TESTS
// #101 regression hook (test-only; 0 in production). thread_switch busy-spins
// this many ns inside its torn window when nonzero, forcing a preempt to land
// there -> a deterministic guard for the IRQ-mask discipline. Set/reset by
// context.switch_irq_safe only.
extern volatile u64 g_thread_switch_test_window_ns;

// Tests only (thread.kernel_memory_charged_to_the_pool): the pool's charge as
// thread_reap_dead found it and at its unlink, for threads of the watched pid;
// and who freed the last of them.
extern volatile int g_thread_reap_watch_pid;
extern volatile u32 g_thread_reap_pool_found;
extern volatile u32 g_thread_reap_pool_at_unlink;
extern struct Thread *volatile g_thread_reap_by;

// Diagnostic.
u64 thread_total_created(void);
u64 thread_total_destroyed(void);

// thread_free's verdict on t's life, without the free (scheduler.claim_frees_only_a_dead_thread).
bool thread_free_allowed(const struct Thread *t);

// The kernel suite's list of the kproc threads its tests make (kernel/test/
// test.c): thread_release takes each kproc thread off it before the Thread can
// be recycled, so an entry never names a freed one.
void test_kthread_forget(struct Thread *t);
bool test_kthread_is_listed(const struct Thread *t);
#endif // KERNEL_TESTS

// How many thread_free calls waited out an in-flight switch away from their
// victim (#788); boot_main reports a non-zero count.
u64 thread_free_oncpu_waits(void);

#endif // THYLACINE_THREAD_H

---
id: sub-kernel-sched
type: sub
parent: moc-kernel-scheduling
title: "Dispatch — per-CPU run trees, the bands, and preemption"
code: ["kernel/sched.c", "kernel/include/thylacine/sched.h"]
audit: hard
guarded-by: [inv-i8, inv-i17, inv-i21, inv-i44, inv-i48]
validated-by: [spec-scheduler, spec-sched-slice, spec-sched-alpha, spec-thread-reap, gate-smp]
locks: [lock-runq]
created: 2026-08-01
updated: 2027-01-01
---
## Purpose

Decide which Thread runs next on this CPU, and take the CPU back when its
turn is over. The Plan 9 idiom (`sched()` = yield, `ready()` = make
runnable) over per-CPU run trees sorted by a virtual deadline.

The name "EEVDF" describes the intended design, not the as-built one.
What is built is a rotation by grant: a thread's `vd_t` is the time its
slice was granted, a slice is charged for all the thread runs, and the
oldest grant goes first. The weighted virtual-time math that would make [[inv-i17]] a *bound* rather
than a *target* is not written — see Seams. What IS built, and is
load-bearing, is the fixed-priority band structure and the preemption
machinery around it.

## Contract

- `sched()` — yield. **Reads `prev->state` and dispatches on it**: the
  caller sets the state *before* calling. `RUNNING` requeues prev at the
  back of its band; `SLEEPING` and `EXITING` leave prev out of the tree
  entirely (a peer will requeue a sleeper, and an exiting thread never
  returns). `RUNNABLE` is a contradiction — prev is current — and
  extincts.
- `ready(t)` — make a RUNNABLE `t` schedulable. The caller sets
  `t->state = THREAD_RUNNABLE` first; `ready` extincts otherwise.
  `ready` is policy + mechanism: `ready_on(select_target_cpu(t, self), t)`.
- `ready_on(cpu, t)` — the enqueue mechanism alone, onto an arbitrary
  CPU's tree. An out-of-range or uninitialized target silently falls back
  to the caller's CPU.
- `sched_yield_hint()` — `SYS_YIELD`'s body. Yields only if a non-idle
  thread is queued locally; returns whether it dispatched.
- `sched_yield_if_asked()` — for a syscall body that may run for long without
  a sleep: takes the switch a tick or a placement has requested on this CPU,
  which `preempt_check_irq` leaves to the EL0 return (ARCH 8.12). The loop
  over a transfer's steps calls it, since one call moves up to 2 GiB
  ([[sub-kernel-syscall-dispatch]]). Test: `sys_prw.a_long_call_gives_way`.
- `sched_loop_pause(i)` — the same for a loop whose length the caller's program
  chose, asked after step `i`: every `SCHED_LOOP_STRIDE` (256) steps it takes the
  switch that was asked for, then looks for a death. True means the thread is to
  die, so the loop stops and undoes what it did. It extincts under a counted spin
  lock whether or not a switch is due, so a caller that holds one is found by its
  first long call. Callers: the eager attach, the populate, the waterhole
  ([[sub-kernel-burrow]]), the two copies out of a file that may be cached
  (`mmap_eager_copy`, exec's writable segments), `SYS_ICACHE_SYNC`, and
  `burrow_piece_pause`: the decommit, and the leaves that go ahead of an unmap, a
  protect, a `MAP_FIXED`, a fork and the end of a code region. Tests: `long_loops.*`, `waterhole.making_one_gives_way`.
- `sched_loop_offer(i)` — the same stride for a free, which cannot stop half way
  and does not know who called it: it takes the switch in a syscall body that holds
  no counted spin lock, and is nothing anywhere else. A thread that is not in a
  syscall is preempted by the tick and needs no offer. Callers: the pages of a
  dead Burrow ([[sub-kernel-burrow]]), what an unmap took and gives back, the mappings
  and the tables of a dead space ([[sub-kernel-vma]], [[sub-kernel-mmu]]). Tests: `long_loops.last_drop`,
  `.small_burrows`, `.drain_of_mappings`, `.tables`.
- `sched_body_begin()`, `sched_body_end(was)` — around a stretch as long as its program
  chose, on a thread that is in no syscall's body: with interrupts masked, or a kernel
  thread's. Between them it runs like a syscall
  body: marked, so that the offers above count, and with interrupts served. The end puts
  both back as they were. The caller holds no lock. Callers: the last close of a dying Proc
  and the release of its namespace ([[sub-kernel-death]]), and a page fault's last drop of
  a Burrow ([[sub-kernel-fault]]), and the leaves that Weft's reaper takes out ahead
  ([[sub-kernel-weft]]). Tests: `long_loops.exit_close`, `.drop_by_a_fault`,
  `weft.what_it_unmaps_goes_in_pieces`.
- `sched_tick()` — called from every timer IRQ. Charges the running thread
  and, with its slice over, requests preemption.
- `preempt_check_irq()` — called from the IRQ-return and syscall-return
  tails. Consumes a pending request and calls `sched()`.
- `sched_kick_thread(t)` — if `t` runs on another CPU, send that CPU
  `IPI_RESCHED`, so a thread at EL0 takes an IRQ into its return tail now
  (Linux's `kick_process`; the caught-note walk and the interrupt-terminate
  wake use it, [[sub-kernel-notes]]). The reads of `on_cpu` and `last_cpu`
  are unlocked: a stale one costs a spurious IPI or a missed one, and a busy
  CPU is never tickless, so the tick bounds a missed one. Gated with the
  placement notify: never self, and off in the in-kernel tests, which count
  what is asked for instead (`sched_kick_watch_for_test`;
  `notes.a_running_thread_is_kicked`).
- **A plain spinlock may never be held across `sched()`.** This is
  checked, not documented: `sched()` extincts on `prev->preempt_count != 0`
  and names the outermost acquire site.
- `sched_activate_addrspace(t)` — install `t`'s CURRENT address space in
  the hardware **now**, rather than at the next switch. Exactly one caller
  is correct (execve); see Mechanism.
- `sched_leave_addrspace(t)` — the exit's half: `t`, whose Proc has no space
  any more, goes on with the kernel threads' translation, which maps nothing.

## Mechanism

**Bands.** Three, fixed priority, lower number wins:
`INTERACTIVE (0)` / `NORMAL (1)` / `IDLE (2)`. `pick_next` scans them in
order and takes the first non-empty band's head. There is no aging across
bands, so a CPU-bound INTERACTIVE thread starves NORMAL — bounded in
practice because the realized INTERACTIVE set is narrow and mostly
blocked (see Caveats).

`sched_mark_interactive` is the only promoter of a thread that already exists: sticky, one-way
`NORMAL -> INTERACTIVE`, USER threads only (`proc->as != NULL` since the
L-1 address-space extraction — the test was `pgtable_root != 0`, and the
root now lives one indirection further out, so **the in-kernel test runner
stays NORMAL because it has no AddrSpace**, not because its root is zero),
and it never touches an IDLE thread. Its callers each apply their own trust gate — the IRQ waits
(`kobj_irq_wait_timed`, `pci_irq_wait`) are implicitly `CAP_HW_CREATE`-gated by
needing an IRQ kobj, and the console reads (`cons_input_read`,
`cons_drain_read`) gate on the trusted console session.

The compositor warden designates is the third leg, and the only one that is not
trusted. `apply_spawn_perms` marks the child's first thread when
`proc_set_seat_client` took, and the role leaves `PROC_FLAG_SEAT_CLIENT` on the Proc,
which `thread_link_into_proc_locked` reads so the seat coordinator's thread joins
INTERACTIVE. The role is untrusted and free to make threads, so the kernel holds the
bound the vote accepted: a thread takes the band only when it joins with fewer than
`SEAT_CLIENT_BAND_THREADS` (2) live, under the lock it joins under, so two joining at
once cannot both read room for one. A never-placed thread has no run tree to disagree
with, which is why the link may write the band directly. An rfork child's flags start
at 0, so a fork is NORMAL.
Without this a compositor round trip spent nearly all its time queued behind NORMAL
hogs while Lictor, its server, was already INTERACTIVE through `pci_irq_wait`
(`dec-2026-11-04-compositor-band`).

**The sort.** Each band is a doubly-linked list kept ascending by `vd_t`,
so the head is the minimum. Ties insert *after* equal keys — FIFO within
a tie.

**The key and the slice.** A key is the time (`timer_now_ns`) the thread's
current slice was granted, and `grant_slice` is the one place that sets it;
it refills `slice_remaining` in the same breath. `charge`, at every
switch-out and at the tick, takes what the thread ran off the slice, by the
same amount it adds to `run_ns`. So a slice is 6 ms of *running*, spread over
however many sleeps, and refilling it always costs the place. A grant happens

- in `sched()`, for a prev that yields or is preempted, and for a lone one
  that finds nobody else;
- in `sched()`, for a prev that goes to sleep with its slice used up
  (`sched_slice_spent`: under half a tick left);
- in `ready_on`, for a thread that has never run. It joins behind the threads
  that wait.

Nothing else moves a key: not a wake, not a steal, since every CPU reads the
same clock and a key sorts the same on all of them.

This is what [[inv-i8]] rests on within a band. A waiting thread has ahead of
it only threads granted a slice before its own, and the one that was running
when it woke, each for no more than the rest of that slice, and every later
grant sorts behind it. A thread that wakes with
some of its slice left keeps its place, so one that wakes often and runs briefly
does not wait behind every CPU-bound one; that credit is the remainder of one
slice at most.

Before S29-482 (2026-12-25) the key was a per-CPU count, moved only at a yield
or a preemption, and the slice was refilled at every switch-in. A thread that
slept before its slice ended was never charged: two that kept waking each other
held a third off for as long as they went on, and so did a chain of new
threads, whose key was 0. The per-CPU counts also needed a clamp and a rebase
(RW-2 2A-F1), which went with them.

**The yield/block split.** `sched()` picks *before* it requeues prev.
That ordering is deliberate — it is what lets a blocking prev leave the
tree — but it means a yielding thread is momentarily absent from the tree
while `next` is chosen, and the thread that gets picked can therefore be
this CPU's own idle. #363 is the consequence; see Prosecution.

**Preemption** is a three-step chain, all per-CPU:

1. `sched_tick` (timer IRQ, 1 kHz) charges the current thread; with its
   slice over it sets this CPU's `need_resched`, and does so again at each
   tick until a `sched()` grants the next slice. Over means under half a
   tick left: a slice granted just after a tick is a little short of used up
   at the sixth, and would otherwise run into a seventh.
2. `preempt_check_irq` (IRQ-return and the EL0 syscall-return tail) reads
   the flag, and if it may preempt, clears it and calls `sched()`.
3. `sched()` clears the flag again at entry, absorbing a stale set from a
   voluntary caller's path.

The wake path is the fourth producer. `ready_on` decides, under the
target's lock where `current_thread()` and `cs->idle` are stable, whether
the just-enqueued thread outranks the running one
(`sched_wake_preempts`: an idle yields to anything; a strictly higher
band preempts; same band stays EEVDF-fair) and sets `need_resched`
locally. The cross-CPU branch sets the *target's* flag unconditionally
and additionally sends a gated IPI. The split matters: the flag is the
**correctness** half (a busy target reschedules at its next tick even
with wake-IPIs suppressed), the IPI only the **promptness** half.

**The preempt count** (#360) makes a plain `spin_lock` hold
non-preemptible. `Thread.preempt_count` increments before the acquire and
decrements after the release store. `preempt_check_irq` returns
*without consuming* `need_resched` when it is non-zero — the flag may be
the once-set cross-CPU placement kick, so consuming it would lose the
placement; the deferred preempt fires at the first IRQ-return after the
hold drops, within a tick.

**The count also holds back this thread's calls to other CPUs** (S29-847). The IPI is a way out to the
host, and a busy host may run something else then: a lock that the caller holds is held for as long, and
the thread that it has woken wants it. `sched_call_cpus` is the one way to send `IPI_RESCHED`. With a
lock held it sets the CPUs' bits in `Thread.calls_owed`, and the `spin_preempt_dec` of the last one sends
what is owed, behind the release and before the count drops: a thread that owes a call is never switched
out. It is one write to the interrupt controller for all of them ([[sub-kernel-gic]]), for each was noted
as called when the call was made: at the first of several a host could stop the caller, with the others
asleep and passed over. `spin_waits()` sends it ahead of a wait for another CPU, which may be waiting for the one that is
owed the call: in the contended path of `spin_lock`, before a wake's wait for `on_cpu`, in the page
pool's wait for the steps under way, and in the tests' `timer_busy_wait_ticks`. Whoever adds another such wait under a lock calls it too. `sched_irq_enter` and
`sched_irq_leave`, around `gic_dispatch`, keep in `Thread.irq_locks` what the interrupted code held: a
handler counts from there and leaves nothing owed. With its last lock it sends what that code owes as
well, a little early; the tick always takes one, so a hold with IRQs on delays a call by a tick at most.
No call is made under the raw `cs->lock` of `sched()`.
`scheduler.a_waker_stopped_at_its_call_holds_up_nobody`, `a_handler_calls_under_an_interrupted_lock`,
`who_waits_calls_first`, `calls_owed_together_are_one`, `torpor.a_waker_stopped_at_its_call`: a sender of the test's own stops
the calling CPU behind the IPI (`sched_sender_for_test`, `test_stop_at_calls`), as a host may.

The end of a wake is in the deepest chain of a kernel stack twice, the second time in the interrupt on top
(`tools/check-kernel-stack.py`). So `interrupt_cpus` is out of line and ends in the sending, `wake_rendez_waiter` is part
of its two callers, and `try_steal` is kept out of `sched()`. Whoever adds to these looks at that sum.

**The leaf depth** is the count's companion for lock ORDER
(`spin_leaf_enter`/`spin_leaf_exit`/`spin_leaf_refuse`, declared in
`spinlock.h`, bodies beside the count's). A lock declared a leaf marks each
hold; a lock that must stay outside every leaf calls `spin_leaf_refuse` before
it acquires, and extincts with its own message inside a leaf hold, so an
inverted nesting fails the first time it runs rather than the one time two
CPUs interleave it. The depth is per-CPU (`g_spin_leaf_depth`), which is sound
because a leaf holder is non-preemptible and its depth stays on its CPU.
`spin_leaf_refuse` reads nothing when its own thread holds no counted lock:
such a thread can migrate between reading its CPU index and the depth, and
would read a stranger's. Today the vivarium socket table's lock is the one leaf
and the handle table's the one refuser ([[sub-kernel-handle]]).
**A thread that is not RUNNING is never switched out at an IRQ return**
(2026-10-20). One that has committed to exit or to sleep is a few instructions
from its own `sched()`; switched out there instead, an EXITING thread never runs
again (`sched()` does not requeue it), so the rest of its exit tail is lost, and
a last thread out skips the srv, cap and weft notifies. Only a tail with neither
the preempt count nor the in-syscall marker (below) set is exposed: a
kthread-shaped entry running its exit with interrupts on (an exec failure's
exit; `userland_enter`'s die-check was one until thread-model C7, and now runs on
the EL0-return tail with interrupts masked). The check returns without consuming
`need_resched`, like the other two; the thread's own `sched()` takes the switch.
Every dispatch sets the incoming thread RUNNING, the per-CPU idles included, so
nothing that is actually running is skipped.

`sched_preempt_point()` WAS the count's other consumer, and it is gone. For
part of one day (2026-09-22) it served poll's noise loop ([[sub-kernel-poll]]):
at a spot where no lock was held it held `preempt_count` across a brief IRQ
window -- `mrs daif` / `msr daifclr,#2` / `isb` / `msr daif` -- so an interrupt
taken there (the timer tick and the SAK included) ran on the caller's own
kstack while the switch stayed DEFERRED, then consumed a `need_resched` the
window raised. It was the L4 lineage's preemption point, and a **stopgap by
decision** until syscall bodies ran interrupts-on.

They now do (ARCH 8.12, [[sub-kernel-syscall-abi]]): the body is unmasked from
the marker's set to the re-mask before the EL0-return tail, so there is no
window to open and nothing for a point to consume. For preemption the count therefore has ONE
consumer again -- `preempt_check_irq` -- and the second gate beside it is the
per-thread in-syscall marker, which is a DIFFERENT field for a reason: three
live assertions (the lock-across-sleep guard, and #361's leaked-count check at
the EL0 return) forbid a syscall-wide `preempt_count`.

Two measured facts from the point's era are worth keeping, because both
corrected a claim rather than a test. The `isb` in that window WIDENED it and
did not guarantee delivery: a direct DAIF write takes effect with no barrier
(Linux's `__daif_local_irq_enable` is a bare `msr daifclr, #3`), so the `isb`
bought a synchronization event between the two MSRs, not an arrival.
Architecturally a pending unmasked interrupt is taken in finite time with no
bound, so no single crossing was ever guaranteed to deliver. Measured against
the witness test that is now also deleted: dropping the `daifclr` failed it,
dropping the `isb` did NOT.

The count is per-**thread**, not per-CPU, and the reason is a real bug
the first cut hit: an IRQ landing mid-RMW read the pre-increment `0`,
passed the gate, the thread migrated, and the store then poisoned the
*old* CPU's slot permanently non-preemptible. A per-thread count travels
with the migration, so the gate and the RMW always name the same object.

**The switch is also a liveness proof for a counter this layer does not
own.** `sched()` calls `exception_sync_depth_reset_this_cpu()`, clearing
the entry layer's per-CPU EL1-sync recursion depth. The reason belongs to
[[sub-kernel-exception]] and is worth reading there in full, but the shape
matters here: **depth alone cannot separate a recursive runaway from
several threads legitimately asleep inside handlers**, and no threshold
can, because both raise the same number. The second axis is "did this CPU
switch?" — a switch proves the chain is progressing, while a genuine
runaway is synchronous and IRQ-masked and therefore never reaches
`sched()` at all. **The scheduler is where that fact is available**, which
is why the reset lives here rather than in the handler.

### `sched_activate_addrspace` — the one place TTBR0 moves outside a switch

Every other TTBR0 change happens at a context switch, where the value is
loaded from the incoming thread's saved context. **execve is the sole path
that swaps a LIVE thread's address space and then returns straight to EL0
through the exception frame** — no switch occurs, so nothing would load
the new root and the `eret` would land the new image's entry PC in the OLD
translation.

IRQs are masked across the compose-and-install pair for **two** reasons,
and each is independently sufficient to require the mask:

1. The ASID resolver publishes into *this* CPU's active slot, and its
   contract is that the caller has IRQs masked on the CPU the address
   space is about to run on.
2. **The context-save path reads TTBR0 back out of the hardware.**
   `cpu_switch_context` does `mrs x9, ttbr0_el1` into `prev->ctx.ttbr0`,
   so a preemption landing between the ctx write and the `msr` would
   overwrite the freshly-composed value with the stale hardware one — and
   the thread would resume translating through an address space that is
   being torn down.

That second reason generalizes past this function: **wherever a save path
reads a register rather than trusting the struct, any "update the struct,
then the register" sequence is a critical section**, because a preemption
in the window makes the hardware win.

The trailing `isb` is not only for this thread's correctness. It is **the
caller's barrier**: after it, no instruction fetch or data access on this
CPU can still be walking the old root, which is precisely the precondition
the outgoing address space's teardown needs. Removing it does not just
risk a stale fetch — it removes the licence to free the old tables.

**`sched_leave_addrspace` is the second place** (S29-526, ARCH 7.9). The last
thread out of a dying Proc loads the kernel's own TTBR0 (ASID 0), records NULL for
the CPU, and goes on to its last drops. Its caller cleared `Proc.as` in the same
masked hold, and the function extincts when it did not, or when interrupts are on.
With `as` NULL a switch composes nothing and restores what the last one saved, so a
switch between the two stores would bring the thread back on the old space's ASID,
which a rollover may have given to another space (I-31). `context.S` then treats the
thread as a kernel thread: it saves and loads no V state for it, and it has no EL0
to go back to.

### The per-CPU space record and `sched_sync_space` (B-2e2)

`sched_install_asid_ttbr0` also records, in `g_cpu_space[cpu]`, the address
space the CPU is about to run (NULL for a kernel thread, the idle thread
included), then executes `DSB ISH`. All three callers pass through it before
the incoming thread can fetch an EL0 instruction: `sched()`, the test
primitive `thread_switch`, and `sched_activate_addrspace` (execve). The record
is compared by value and never dereferenced, so a space torn down concurrently
is no lifetime hazard, and a freed space's address reused by a new one can
only add an interrupt. The ASID allocator's per-CPU slot could not serve: a
rollover zeroes it while the CPU runs on its reserved ASID.

`sched_sync_space(as)` is `SYS_ICACHE_SYNC_SPACE`'s mechanism
([[sub-kernel-syscall-dispatch]]): `DSB ISH`; with IRQs masked, note the
calling CPU, read every other online CPU's record and send a barrier IPI by
ticket ([[sub-kernel-gic]]) to each that names `as`; then, IRQs unmasked, wait
for every ticket with no timeout, offering the CPU (`sched_yield_hint`) every
4096 checks. It returns the mask it interrupted. Why it is enough is
`membarrier`'s store-buffering argument (`JIT-ON-WX-DESIGN.md` B-2 item 4): a
call that reads a record interrupts that CPU, and its handler's `eret` follows
its read of a ticket taken after the invalidation; a call that misses a store
read it before the switcher's `DSB` completed, so the invalidation completed
before the switcher's `eret`. The switch-side `DSB` is new with B-2e2; Linux's
arm64 `__switch_to` has one. A ticket the GIC refuses for a CPU whose record
names the space extincts, since skipping it would void the guarantee; no
refusal is reachable, because every CPU below `smp_cpu_count()` came online
(bring-up refuses a degraded boot) and is an SGI target (`gic.c` asserts
`DTB_MAX_CPUS` fits GICv2's list). The caller must have IRQs enabled, and the
function asserts it: two masked callers whose CPUs each named the other's space
would each wait for an interrupt the other cannot take.

`jit.space_sync_targets` runs a kernel spinner of each of two child Procs on
its own CPU and checks both ways that the space's CPU is interrupted and
served and the other space's CPU takes no ticket, measured only in a window
where neither CPU switched (`sched_cpu_ctxt`). The suite's scheduler is
UP-like (`g_sched_notify_enabled` off until `joey_run`), so a cross-CPU
`ready_on` does not wake its idle target: the test kicks each spinner's CPU
with `IPI_RESCHED`, as `test_smp` does, and reaps its children by polling
(`WAIT_WNOHANG`), since a child exiting on another CPU would not wake a
parent sleeping in idle. Its first version did neither and hung the boot.
A last leg has the first spinner mask IRQs until a deadline it publishes; the
call, begun well before the deadline, must return after it with its ticket
served. Without that leg the wait was witnessed only by an IPI's latency: a
call with no wait loop would usually still find its ticket served a few
microseconds later (B-2e2 audit, round 1, F2). On one CPU the test prints
that no leg ran.

## Data structures

`struct CpuSched g_cpu_sched[DTB_MAX_CPUS]` — one slot per CPU, indexed
by `smp_cpu_idx_self()` (MPIDR.Aff0).

| Field | Role |
|---|---|
| `lock` | this CPU's run-tree lock — [[lock-runq]] |
| `run_tree[3]` | per-band head pointer, min-`vd_t` first |
| `nr_queued[3]` | per-band queued count, written under `lock` by `insert_sorted` and `unlink`; read RELAXED and lock-free by the run counts |
| `initialized` | one-shot; a second `sched_init` for the same CPU extincts |
| `idle` | this CPU's idle Thread (cpu0's is overridden post-`sched_init`) |
| `pending_release_lock` | the cross-thread lock handoff — [[sub-kernel-sched-smp]] |
| `prev_to_clear_on_cpu` | the `on_cpu` clear handoff — same |
| `idle_in_wfi` | "this CPU's current is its idle"; read by peers |
| `capacity` | normalized DTB capacity, `[0, 1024]`; write-once at boot |
| `idle_clock`, `nctxt` | read-only telemetry (prowl, VIVARIUM) |
| `sleep` | how long the next idle park may last — [[sub-kernel-sched-smp]] |

`g_cpu_space[]` (B-2e2) holds each CPU's last-installed address space, for
`sched_sync_space`; written only by its own CPU with IRQs masked.

Two file-scope arrays sit beside it: `g_need_resched[]` (per-CPU u8,
RELAXED atomics because `ready_on` made it a genuine cross-CPU producer)
and `g_spin_outer_acquire[]` (a per-CPU breadcrumb recording the return
address of a thread's *outermost* spinlock acquire, read only by the two
#360 extinction reports).

The Thread fields this layer owns: `vd_t`, `band`, `weight`,
`slice_remaining`, `runnable_next`/`runnable_prev`, `util`,
`preempt_count` with `irq_locks` and `calls_owed`, `cpu_pinned`, `run_tree_owner`. `in_run_tree(cs, t)` asks
`run_tree_owner == cs`: the owner is the CpuSched whose tree links the thread,
set by `insert_sorted` and cleared by `unlink`, both under that CPU's lock, so
the match is exact under it. The links cannot answer it: a thread with a
neighbour has a link whichever CPU's tree holds it, and the three-way test that
stood here until 2026-12-14 (`next || prev || head == t`) answered true for
every CPU, so the free's walk of the trees (removed 2026-12-14) could unlink a
peer's thread under CPU 0's lock (R29 F1; `scheduler.run_tree_match_is_exact`).
With the walk gone only the tests ask `in_run_tree`, so it is compiled under
`KERNEL_TESTS`. `ready_on`'s double-insert guard reads the owner itself, for
any CPU, not only the target's. `insert_sorted` also sets the thread's `queue_mark` QUEUED, and the
tests' `sched_claim_for_test` (the tree named by the owner, confirmed under its
lock) and `sched_remove_from_cpu_for_test` set it CLAIMED as they unlink:
`thread_free` refuses a QUEUED thread that has not exited (M87).
`sched_note_switch_in` counts every switch-in (`nsched`, `nmigrations`,
`last_cpu`), `sched()`'s and `thread_switch`'s alike.

## Concurrency

**The mask-before-read rule.** `sched()` masks IRQs *before* reading
`this_cpu_sched()`, and `ready_on` masks before reading
`smp_cpu_idx_self()`. Reading a per-CPU pointer with preemption enabled
is the #104 bug in one sentence: a timer IRQ in the read..lock-acquire
window switches the thread out, a peer steals it, and it resumes on
another CPU still inside the same call — with `cs` naming the *origin*
CPU. It then acquires and leaks a foreign run-queue lock, and the next
`sched()` on the origin CPU spins on it forever. A loud-fail assert
(`(cs - g_cpu_sched) == smp_cpu_idx_self()`) is the durable regression
for a race that is otherwise timing-only.

Masking only `I` (not `A`/`F`) is deliberate and sufficient: the only
migration vector in the window is a taken IRQ.

**The run-queue lock is acquired RAW.** `sched()` uses
`spin_lock_raw`/`spin_unlock_raw` — the uncounted forms — because this is
the one cross-thread lock handoff in the kernel: `prev` acquires it, and
the *resuming* thread (or a fresh thread's trampoline) releases it via
`pending_release_lock`. A per-thread count cannot balance that. It is
sound only because the hold is IRQ-masked end to end, so it is
non-preemptible by masking rather than by counting. Two raw release sites
pair the one raw acquire: the resume tail and the no-switch return. The
first cut released one counted, and the underflow probe caught it.

**Lock order.** [[lock-runq]] is the innermost of the wait chain
([[lock-wait]] → [[lock-timerwait]] → [[lock-rendez]] → [[lock-runq]]); the
tick enters at [[lock-timerwait]], a wake at [[lock-rendez]].
`ready_on` holds exactly one `CpuSched` lock and never nests, so it
cannot cycle with `try_steal` (which trylocks peers while holding its
own) or with `sched_remove_if_runnable` (which takes one at a time).
`g_cpu_sched` and its lock are file-private to `kernel/sched.c`, so no
external caller can arrive already holding one.

**The resume tail frees an exited user thread** ([[inv-i48]], ARCH 7.3.2).
`sched_resume_tail` is the one resume half: `sched()` calls it after
`cpu_switch_context` and `sched_finish_task_switch` calls it for the
trampolines and `thread_switch`. It reads whether `prev` is `THREAD_EXITING`
in a user Proc while `on_cpu` still pins it, RELEASE-clears `on_cpu`, releases
the handed-off run-queue lock, and only then calls `thread_reap_dead`
([[sub-kernel-thread]]), with interrupts still masked. The order is the
proof. Read after the clear, a sleeping `prev` could be woken, run, exit and
be freed on another CPU first. Freed before the lock is released, the
reaper's [[lock-proc-threads]] would nest inside [[lock-runq]]. With
interrupts unmasked, the incoming thread could be preempted before `prev` is
freed, and the exited thread would wait for a later run. Kernel threads are
not freed here; their joiners free them.

## Invariants enforced

- **[[inv-i8]]** — every runnable thread eventually runs. Enforced by the
  band scan plus the preemption chain plus the wake-preempt hook; the
  cross-CPU half is [[sub-kernel-sched-smp]]'s.
- **[[inv-i17]]** — the quantitative latency bound. This dossier is where
  it *would* be enforced. It is not: see Seams.
- **[[inv-i21]]** — a Thread runs on at most one CPU. This layer's share
  is that `pick_next` and `try_steal` both assert their victim is
  `RUNNABLE && !on_cpu` before taking it, and that `prev == next` is an
  extinction rather than a re-insert.
- **[[inv-i44]]** — address-space integrity under sharing. This layer's
  share is narrow but load-bearing: the TTBR0 composition reads the root
  and the context id **through `Proc.as`**, so two Procs sharing one
  address space compose the same value and resolve the same ASID; and
  `sched_activate_addrspace`'s `isb` is the barrier the outgoing space's
  teardown depends on.

## Error paths

Everything here is an extinction, not an error return — this layer has no
caller to report to. The set is worth reading as a list of the things
that must never happen:

| Site | Condition |
|---|---|
| `sched_init` | called twice for one CPU; called before the idle is in TPIDR_EL1 |
| `this_cpu_sched` | CPU index out of range |
| `sched` | no current; corrupted current; **`preempt_count != 0`**; invalid prev state; `cs` mismatches the running CPU; `pick_next` returned current; blocking with no runnable thread *and* no in-tree idle |
| `ready_on` | NULL / corrupted / non-RUNNABLE / bad band; already in a tree; self CPU index out of range |
| `pick_next`, `try_steal` | victim not `RUNNABLE && !on_cpu` |
| `sched_install_bootcpu_idle` | not IDLE band; not pinned; not on cpu0; before `sched_init(0)` |
| `spin_preempt_dec` | release at count 0 — an unbalanced release |
| `spin_leaf_exit` | a leaf release at depth 0 — an unbalanced mark |
| `spin_leaf_refuse` | a refusing lock acquired inside a leaf hold (the caller's message) |
| `sched_report_el0_leak` | a counted lock still held at an EL0 return (#361) |

The "deadlock" extinction in `sched()` deserves its own note: after the
redesign it is *structurally unreachable*, because every CPU's idle is
in-tree and `pick_next` therefore always finds at least it. Reaching it
means either the boot window before `sched_install_bootcpu_idle`, or a
secondary mis-init. It is kept as a loud failure rather than deleted.

## Performance

- Insert is O(N) in the band (linear scan); remove and pick are O(1) and
  O(bands). Deliberate: thread counts are tens, and a red-black tree's
  advantage is invisible there.
- Slice: `THREAD_SLICE_NS`, 6 ms of running, ended by a tick
  (`SCHED_TICK_NS`, 1 ms).
- One clock reading per switch, taken at the top of `sched()`: the charge, the
  grant and the next thread's stamp all use it. `ready_on` reads the clock only
  for a thread that has never run.
- `sched_yield_hint`'s fast path exists because the Go runtime issues
  ~36.8M `osyield` calls per `go build`. Without it, every yield on an
  otherwise-empty queue dispatches the pinned idle and bounces straight
  back — two context switches for nothing.
- `sched_runnable_count` deliberately **excludes** `BAND_IDLE`. Counting
  the in-tree idles reported a phantom backlog on an idle multi-CPU
  system and made the `runnable_count == 0` quiescence assertions race a
  benign idle thread. That was #857 — presented as an "smp8 cons.*"
  failure, actually a measurement bug, and never a kernel fault at all.
- The run counts (`sched_runnable_count`, `sched_runnable_count_band`) sum
  `nr_queued[]` and walk nothing. They walked the trees without the lock
  until 2026-10-22, following a `runnable_next` a peer could be unlinking,
  and, once user threads were freed at the switch, freeing.

## Prosecution

- **A slice is refilled by a grant and by nothing else, and a grant always
  moves the key to now.** Either half alone starves somebody: a refill
  without the key lets a thread run on ahead of those that wait, and a key
  that stays old for a new thread lets a chain of them do it. Every path that
  touches `slice_remaining` or `vd_t` outside `grant_slice` and `charge` is a
  finding. Tests: `sched_slice.*`, `scheduler.ready_on_keeps_a_granted_key`;
  model: [[spec-sched-slice]].
- **Every interval is charged to somebody.** `charge` runs before the pick, the
  next thread is stamped with the same reading, and a tick moves the stamp with
  the amount. A path that switches without it lets its thread run for nothing.
- **The mask-before-read rule holds at every per-CPU read.** Any new site
  that resolves `this_cpu_sched()` or `smp_cpu_idx_self()` for a
  *decision* (not a stale-tolerant hint) must mask first. `ready()`'s
  read is explicitly a hint — `ready_on` re-derives under its own mask —
  and `sched_yield_hint`'s peek is a documented hypothetical (syscalls
  run IRQ-masked end to end, so no preempt can land inside it from the
  SVC path; a future IRQ-enabled kthread caller would reintroduce it,
  benignly, since the peek takes no lock and mutates nothing).
- **The raw/counted spinlock split stays exactly one acquire and three
  releases.** A counted release of the raw acquire underflows the count;
  a raw release of a counted acquire poisons the gate. Both are
  extinctions, and both fired during bring-up.
- **`preempt_check_irq` must not consume `need_resched` when it defers.**
  The flag can be the once-set cross-CPU placement kick; consuming it
  loses the placed thread until the next tick.
- **`preempt_check_irq` must not switch out a thread that is not RUNNING.**
  Deleting the state gate lets an IRQ return end an exit tail on a
  kthread-shaped path; `proc.exit_tail_runs_to_its_end` fails without it.
- **The park-commit re-check (#363).** `sched_idle_park` loops
  `while (cpu_has_queued_work(cs)) sched();` before arming and
  parking. Deleting it re-opens a park of up to the tickless re-poll
  over the CPU's *own* just-requeued thread — there is no IPI for a local
  self-requeue. The loop must stay deref-free and must not consume
  `need_resched`.
- **A move between CPUs costs a thread neither its key nor its slice, and gives
  neither back.** `try_steal` and a wake on another CPU touch neither field: a
  refill there starves whoever waits on the new CPU, as it did at a switch-in.
  Test: `scheduler.idle_park_steals_before_parking`.
- **Band promotion stays narrow.** `sched_mark_interactive` has no
  demotion path, so every new caller permanently widens the set that can
  starve NORMAL. Each caller owes its own trust gate. The seat client's is
  who designates it: warden, through a parent-gated spawn bit.
- **`sched_activate_addrspace` has exactly one correct caller.** It is not
  a general "make this address space current" primitive: it is sound only
  where the thread is about to `eret` without a switch. A second caller
  that then blocks, or that expects the install to survive a migration,
  gets neither — the value is re-derived at the next switch from the
  thread's saved context.
- **The IRQ mask around it is not a formality and neither half is
  redundant.** Drop it and either the ASID publishes onto the wrong CPU or
  the context save writes the stale hardware root back over the new one.
  The second is the quieter failure: it looks like a correct install that
  silently reverts.
- **The `isb` is the teardown's precondition.** Anything that frees the
  outgoing address space is relying on it, so it cannot be relaxed on the
  argument that this CPU will fault harmlessly.
- **The EL1-sync depth reset must stay at the switch.** Moving it to a
  wake, a tick, or an IRQ return would clear the counter on paths a real
  runaway *does* reach, and the guard would stop discriminating — the
  reset's whole value is that a genuine runaway cannot reach the site.
- Deliberately **not** prosecuted here: the telemetry counters
  (`run_ns`, `nsched`, `nmigrations`, `last_cpu`, `idle_clock`, `nctxt`).
  `run_ns` is also folded by `sched_tick` for the thread running on that
  CPU -- a second write site, in IRQ context, on the thread's own CPU with
  IRQs masked -- so a thread that is never switched out (a loop inside a
  syscall body or under a plain lock, which `preempt_check_irq` will not
  preempt) is charged within a tick; the stamp moves with every fold
  (`proc.cpu_ns_running_thread` holds that what was charged is exactly how
  far the stamp moved, over a window of three ticks with no switch in it. A
  host that stops the CPU for a few ms uses the slice up and breaks the
  window, any number of them in a row, so the test looks for a second, stops
  left out, and prints `BROKEN-WINDOWS(n)` with what broke the last seven
  when it was two or more). The rest are
  stamped at the single switch chokepoint, single-writer by the
  `on_cpu`/`I-21` discipline. **Two of them are policy as well**: `ready_on`
  takes `nsched == 0` as "has never run" and grants the first slice there, and a
  pinned thread that has run is placed on `last_cpu` alone. So a path that
  resets `nsched`, or moves it without a switch-in, is a finding: it hands out
  slices or keeps an old key. No scheduling decision reads the others.

## Seams

- [[seam-eevdf-math]] — the weighted virtual-time math, and with it a
  real [[inv-i17]].
- [[seam-runq-rbtree]] — the O(N) insert.
- [[seam-affinity-mask]] — `thread_may_run_on` is a plugged, always-true
  predicate awaiting a per-thread mask.
- [[seam-hmp-push]] — `balance()` is pull-only; misfit push is deferred
  to real heterogeneous hardware.

## Caveats

- **No aging across bands.** ARCH §8.3 says so explicitly, and it is now
  load-bearing rather than theoretical, because the INTERACTIVE band is
  realized. The general CPU-DoS bound is the per-Proc quota
  ([[inv-i32]]), not the scheduler.
- **`band` would default to INTERACTIVE.** `SCHED_BAND_INTERACTIVE == 0`,
  so a `KP_ZERO` Thread allocated outside `thread_create` gets the
  *highest* band by accident. Both constructors set NORMAL explicitly.
- **The HMP layer is inert on every v1.0 target.** `g_sched_hetero` is
  false on QEMU virt and RPi, so `select_target_cpu` returns `prev_cpu`
  and the whole capacity path short-circuits before reading a capacity.
  Its findings were therefore reachable only by reasoning, never by the
  runtime matrix. On a heterogeneous target the in-kernel suite would not
  reach it either: with notifications off, `select_target_cpu` returns
  `prev_cpu` before the capacity path (2026-12-14, vote M85), and
  `scheduler.test_phase_placement_stays_home` pins that on a faked
  big.LITTLE topology.
- **`sched_dump_runnable` prints at most 16 threads per CPU.** It copies
  each CPU's trees under that CPU's lock and prints after the unlock (the
  UART never runs under a run-queue lock), so a longer queue ends in a
  `+N more` line. It is the instrument that cracked #857; it walked
  lock-free until 2026-10-22.

## Provenance

Dispatch landed at P2-Ba/Bb/Bc ([[chg-2026-05-05-p2b-sched-dispatch]]);
per-CPU trees, stealing and the `on_cpu` handoff at P2-Cd/Ce/Cf
([[chg-2026-05-05-p2c-smp-dispatch]]). The redesign that retired the
boot-CPU special case is [[arc-deep-smp-review]]
([[chg-2026-06-05-863-smp-soundness-core]],
[[chg-2026-06-05-864-hmp-foundation]], audited in [[adt-866-r1]]).
Wake-preemption and the realized INTERACTIVE band are
[[chg-2026-06-11-rw11-wake-preemption]]; the #104/#107 TOCTOU root fix is
[[chg-2026-06-13-107-sched-toctou]]; the preempt count is
[[chg-2026-07-04-360-preempt-count]]; `SYS_YIELD` and the #363 park-guard
are [[chg-2026-07-05-33-sys-yield]].

Absorbed `docs/reference/15-scheduler.md` at
[[chg-2026-08-01-sched-sweep]]. The LINEAGE address-space extraction and
the execve immediate-install, plus the #214 F1 depth reset, are
[[chg-2026-08-16-sched-addrspace-install]]. The resume tail's free of an
exited user thread, and the per-band counts, are
[[chg-2026-10-22-thread-model-c1]].

**`sched_take_deferred_preempt` (2026-10-14).** (Not ARCH 8.12's deleted `sched_preempt_point`, which unmasked a window inside a masked syscall body; this one masks.) `preempt_check_irq` from thread
context: it masks IRQs, runs the same check (scheduler up, a resched pending,
a valid thread, preempt count 0, not in a syscall body) and restores. It is
for a preempt hold that drops with IRQs on: the console gate's per-byte hold
(sub-kernel-halls). An IRQ landing on the next instruction would run the same
check, so it adds no switch point a caller could not already meet.

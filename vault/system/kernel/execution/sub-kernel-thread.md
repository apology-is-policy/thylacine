---
id: sub-kernel-thread
type: sub
title: "The Thread: context, kstack, and the on_cpu protocol"
parent: moc-kernel-execution
code: ["kernel/thread.c", "kernel/include/thylacine/thread.h", "kernel/test/test_thread_spawn.c"]
audit: hard
guarded-by: [inv-i21, inv-i31, inv-i32, inv-i44, inv-i48]
validated-by: [gate-smp, spec-thread-reap]
locks: [lock-proc-threads, lock-proc-table]
created: 2026-08-01
updated: 2026-12-29
---
## Purpose

A `Thread` is a schedulable register context with a kernel stack, a Proc
backref, and a run state. This dossier owns its allocation, its five
creation shapes, its stack geometry, and the one property that makes freeing
it safe: `on_cpu`.

Thread identity lives in `TPIDR_EL1`, the ARMv8 per-CPU OS-reserved
register, so `current_thread()` is two instructions and SMP-correct with no
per-CPU array indirection. `TPIDR_EL1` reads NULL before `thread_init` (BSS
default), which several guards rely on.

## Contract

| Constructor | Runs at | First switch-in lands at | kstack |
|---|---|---|---|
| `thread_create` / `thread_create_with_arg` | EL1 | `thread_trampoline` → `blr entry` | own 32 KiB alloc |
| `thread_create_user` | EL0 | `thread_user_trampoline` → the EL0-return tail over a fresh frame | own 32 KiB alloc |
| `thread_create_forked` | EL0 | `thread_user_trampoline` → the EL0-return tail over the parent's frame | own 32 KiB alloc |
| `thread_create_kthread_for` | EL1 (in kproc) | `thread_trampoline` → `blr entry` | own 32 KiB alloc, charged to `owner` |
| `thread_init` (kthread) / `thread_init_per_cpu_idle` | EL1 | never (born RUNNING) | none — the boot stack |
| `thread_create_bootcpu_idle` | EL1 | `thread_trampoline` | none — a dedicated BSS stack |

`thread_free(t)` releases the descriptor + kstack of a kernel thread (by its
joiner) or of a thread that never ran (by its creator); the caller must ensure
`t` is not current. An exited user thread is `thread_reap_dead`'s alone, and
`thread_free` extincts on one. `thread_switch(next)` is the **test-only**
direct-switch primitive — production multitasking is `sched()`. It counts
its switch-in as a dispatch, as `sched()` does (`sched_note_switch_in`:
`nsched`, `last_cpu`; `context.round_trip`).

**Identity** (ARCH 7.3.4, thread-model C6). A tid comes from the one id space
pids come from (`proc_id_alloc`, [[sub-kernel-proc]]). A Proc's first thread
takes the pid as its tid, so a main thread's tid is its pid; every later
thread draws. `thread_id_for` decides it with one `fetch_or` of
`PROC_FLAG_MAIN_TID` on the Proc, so of two racing creates exactly one takes
the pid. kproc's threads always draw (its 0 is the boot thread's). An exec
moves the pid onto the execer ([[sub-kernel-proc]]): the one time a thread's
tid changes. Its old tid is retired, never reused.

**Cost** (ARCH 7.3.5). A thread of any Proc but kproc costs the user pool its
stack block and its slot: `THREAD_POOL_PAGES` = 5, four stack pages and the
slot charged as a whole page though the slab packs two (both pinned by
`_Static_assert`). `thread_new` is the one place every create takes, in order,
the tid, the charge to the payer's account (`account_admit`, which a limit on `CLASS_META`
refuses, [[sub-kernel-accounts]]), the pool charge (`capacity_charge`, [[sub-kernel-mm-phys]]), the slot
and the stack, undoing each on a later failure. Its band starts NORMAL, and
`thread_link_into_proc_locked` writes INTERACTIVE for one joining the Proc warden
designated as the compositor with fewer than two live ([[sub-kernel-sched]]), the one
band written outside `sched_mark_interactive`, safe because the thread is not yet placed.
A kthread charged to the compositor lives in kproc and stays NORMAL. The charge falls on a
*payer*: the Proc itself for every constructor but
`thread_create_kthread_for(owner, ...)`, whose thread lives in kproc and is
charged to `owner` (the SQPOLL poller and a private ring's executor,
[[sub-kernel-loom]]). kproc pays
nothing, since its threads are reserve memory; the pool counts an exempt payer and
never refuses it; a non-exempt one is refused at the pool's bound and the create
returns NULL with nothing charged. The thread keeps the count in `pool_pages`
and returns it exactly once.

**A thread's end of life** (ARCH 7.3.2, [[inv-i48]]). A thread that exits
(`thread_exit_self`, or `exits` for the last one) commits `THREAD_EXITING`
under [[lock-proc-threads]] and `sched()`s away for good. For a user thread
(its Proc is not kproc) the code on the far side of that switch frees it:
`sched_resume_tail` ([[sub-kernel-sched]]), run by the thread switched to, on
the same CPU, before anything else runs there. It reads EXITING while `on_cpu`
still pins the thread, clears `on_cpu`, releases the run-queue lock and then,
with IRQs still masked, calls `thread_reap_dead`. That scans the dead stack's
depth before any lock (nothing writes a dead stack) and returns the thread's
pool charge, zeroing `pool_pages` so the free returns nothing more. The charge
goes back before the unlink, not at the free: once `thread_count` reads 0 a
`wait_pid_for` may free the Proc and return, and the pool its caller reads then
must hold nothing of the child's; the memory follows a moment later, and the
reserve covers that slack (one thread per CPU). It takes the Proc's thread
lock once to fold `run_ns` and the depth into the Proc (so `proc_cpu_ns` and
`proc_kstack_peak` never shrink), clear a debug focus that names it (the focus
is validated by pointer, and a recycled slot would match) and unlink it, drops
the lock (its last touch of the Proc), and frees the stack and the slot. Each
thread has exactly one final switch-out and nothing else frees a user thread,
so no claim is needed. A CPU holds at most one exited thread not yet freed: the
one running its tail, or the one its resume path is freeing. A kernel thread is
freed by its joiner; a thread that never ran, by its creator; either free
returns the pool charge in `thread_destroy`. The joiner's free folds the
thread's `run_ns` into the Proc in the hold that unlinks it, as the reap does
(`proc.cpu_ns_survives_thread_free`): before 2026-11-10 it did not, and the
kernel Proc's `cpu_ns` fell at every kernel-thread free, which a monitor reads
as a reused pid.

`thread_create_user` deliberately does **not** validate its four user-VA
arguments; the syscall handler owns those bounds. A malformed address faults
at EL0, which is a per-Proc termination, not a kernel problem.

## Mechanism

**Stack geometry.** A stack is 32 KiB of the kernel stack range
([[sub-kernel-mmu]]), a span aligned to its own size. The low 16 KiB are the guard:
address space with no PTE and no memory behind it. The high 16 KiB are four order-0
pages, contiguous only in that address space, with `ctx.sp` starting at the top.
`kstack_base` names the **low** address. `kva_to_pa` means nothing on a stack address,
so the release reads the pages back from the PTEs. A frame bound for the guard is
caught at the 0x200 vector ([[sub-kernel-exception]]), which is why the span is twice
the stack and aligned to itself: one bit tells the halves apart.

**The range's size follows the RAM that is used**, `RAM_USED_MAX` (8 GiB, `mm/rammap.h`),
and not the reach of the direct map: RAM runs out before slots do, and an assertion says so.

**Slots.** `g_kstack_slots` holds a bit per span and a `u64` per L3 table's worth of
stacks (64), taken lowest first under `g_kstack_lock`, so the tables in use follow the
peak number of stacks and not the history. `g_kstack_slot_hint` is the lowest word that
can have a clear bit. 16 GiB of address space is 512 Ki slots and the direct map's 8 GiB
can back no more than that, so the range never refuses a thread the pool admits (a
`_Static_assert` pins it). `kstack_new` takes the pages, then the slot, then the mapping,
and each failure gives back what was taken (`thread.kstack_refused_step_leaks_nothing`).
A put of a clear bit extincts (`kstack slot freed twice`), as a map over a valid leaf does
([[sub-kernel-mmu]]). Either takes a double free, which nothing reaches, so neither has a
witness.

**What the guard rests on.** A frame that moved SP past the guard in one step would land in
the slot below, where the vector's test sees a healthy stack. `-fstack-clash-protection`
probes every move of a page or more: measured 2026-11-03, all 79 prologues in the kernel's
objects that move SP by 4 KiB or more store to the stack before going on.
`-Wframe-larger-than=8192` fails the build on a frame over half a stack, with UBSan's frames
too. It found four, all tests holding a `struct p9_session` on the stack, and those are
statics now.
A thread's stack is no longer followed by mapped memory, so anything reading upward past
its top now faults; the crash dump asks first ([[sub-kernel-halls]]).

**The stack cache.** A freed stack does not go straight back. `kstack_free` pushes it on
a bounded LIFO (`THREAD_KSTACK_CACHE_MAX`, 32 stacks, 512 KiB of the TCB reserve, charged
to nobody: the pool charge belongs to a thread, not a stack) still mapped, and
`kstack_alloc` pops the most recent before it makes a new one. Past the bound a freed
stack is released: unmapped, with a by-VA invalidate per page on every CPU, and only
then do its pages and its slot go back, since the slot's next owner maps other pages
there. So a create that finds a stack, and a free that finds room, write no PTE and
invalidate nothing. A stack is poisoned whole as it comes back, before the cache has it, and
a new one as it is made. That resets the watermark, and it is the only scrub a reused stack
gets, so it is also what keeps a dead thread's frames off the next thread's stack. Until
2026-12-29 a stack was poisoned when it was handed out: the frames, with the 4 KiB buffer that a
small read or write goes through, waited in the cache for as long as nobody made a thread.
`thread_kstack_cache_drain` releases every cached stack; only tests call it, since the
cache is a fixed slice of the reserve.

**First-switch-in.** There is no "initial save". Each constructor lays out
`ctx` so `cpu_switch_context`'s `ret` lands at a trampoline: `ctx.lr` is the
trampoline and `ctx.sp` the stack top. An EL1 thread's callee-saved slots carry
its arguments (`x20` = arg, `x21` = entry). An EL0 thread carries none: its
`ctx.sp` is a first exception frame at the top of its kernel stack, which holds
everything its first entry needs, and `ctx.tpidr_el0` is its TLS pointer, which
the switch-in loads (below). `ctx.ttbr0` is baked to the
**kernel** TTBR0 (ASID 0) at create — not the Proc's — because the rolling
ASID is not known until switch time; the context-switch pre-hook installs
the real value. Baking the kernel root means a hypothetical missing-pre-hook
path faults *safely* instead of aliasing ASID 0 onto a user page table.
That zero ASID field is also how the switch reads a kernel thread: it saves and
loads no V state for one, so a kproc thread's Context never holds any, and a
thread of a Proc has its V state loaded before it can reach EL0.

### The two EL0 shapes build a frame; the fork restores one

Both EL0 constructors build a first exception frame at the top of the thread's
fresh kernel stack, the address the exception entry would have used, and both
first switch-ins land in one trampoline, `thread_user_trampoline`, which
releases the switch's run-tree lock and takes the EL0-return tail over the frame
([[sub-kernel-exception]], thread-model C7). So a thread's first EL0 instruction
is reached as every later one is: a thread spawned or forked into a stopped Proc
parks before it, one born into a dying group dies, and a pending note is met.
Until C7 the spawned thread's trampoline `eret`ed straight from registers and
ran EL0 code before any of that could act.

The spawned thread's frame is **fresh**: `el0_birth_frame_init` zeroes every
field, then writes the entry as the return address, EL0 with interrupts clear as
the saved state and the user stack as SP_EL0, and the constructor puts the
argument in x0. The forked one is the inverse. It receives the parent's live
exception frame and reproduces it, because the child is not starting — it is
**continuing the parent's C frame**, at the same instruction, with the same
condition flags.

The decision is a **pure function** of (destination, source, child stack), split
out deliberately so it is reachable by a test with no Proc in existence. It is
the source frame with exactly **two** edits: the first argument register zeroed,
which is the entirety of "this call returns twice", and the stack pointer
replaced, which is mandatory — two Procs sharing an address space must not share
a stack pointer.

**Every omission from that list is load-bearing**, which is why the copy is
written out field by field rather than as an assignment. The return address
copied verbatim *is* "resumes at the same instruction". The saved process state
copied verbatim carries the parent's condition flags, live if a conditional
follows the syscall — and it cannot be forged from EL0 because the hardware
wrote it on exception entry. The remaining general registers are verbatim
because the child continues the parent's frame.

There is a second, blunter reason for the field-by-field form: a whole-struct
assignment of this size compiles to a memory-copy call that a freestanding
kernel does not link.

**The frame is carved at the exact address the exception entry path would have
chosen** — the top of the child's own fresh kernel stack, less one frame
(`thread_first_frame`, shared by both shapes). That address is the whole trick:
it lets the trampoline hand the thread to the **shared, audited EL0-return tail
and exception return** rather than open-coding a second return to user mode. The return path's loads are stack-relative and its final adjustment
lands precisely on the stack top, exactly as from any other return. Alignment is
*asserted* rather than assumed, because a misaligned stack pointer at the return
faults at kernel level with the frame half-restored.

**Zeroing is the frame builders' disagreement, not the trampolines'.** The
exception return loads every register from the frame, so whatever a frame holds
crosses into EL0. The fresh frame is zeroed first, so a spawned thread inherits
no kernel residue -- the guarantee the deleted register sweep in the old spawn
trampoline gave. The fork's is deliberately not zeroed, and the inversion is
exact: the child is resuming its parent's userspace frame, so clearing it would
break the fork rather than harden it. Since C7 there is one trampoline, and the
two builders hold opposite dispositions on the same question, each right for
its own case. TPIDR_EL0 is not in the frame: both constructors program it into
`ctx` verbatim, and the switch-in loads it.

**Floating-point state comes from the live registers, not the caller's saved
context.** The caller is *running*, so its saved context holds whatever it had at
its last switch-out — stale by definition. This is the same trap as the note
delivery path's [[sub-kernel-notes]] register save: the structure that looks like
"the caller's state" is only current for a caller that is not currently running,
and the fork path is exactly the case where it isn't.

**The thread-local pointer is programmed verbatim, and that is a layering
decision.** The interface documents zero as "inherit the caller's". Resolving it
here would require this layer to read a live system register on another thread's
behalf; the syscall handler has the caller in scope and owns the meaning. The
constructor stores what it is given.

**The `on_cpu` protocol.** `on_cpu` is true while a thread is actively
running on some CPU — registers live, saved `ctx` stale. It is set when the
thread is picked and cleared by the *destination* CPU's resume frame **after**
`cpu_switch_context` completes. It is Linux's `task->on_cpu` in role and it
is the answer to a question the run states cannot answer: a thread that has
already gone SLEEPING or EXITING may *still be executing*, on its own kstack,
in the middle of the register-save half of its own switch.

`thread_free` therefore gates in three stages: refuse RUNNING/current/
uninitialized; refuse a thread that is not dead -- one a run tree has taken
(its `queue_mark`, QUEUED at every insert) that has not exited, or one a tree
still holds (operator vote M87, 2026-12-14); then **spin on `on_cpu`**. A
readied thread may be stolen, run or put to sleep at any moment, so until
2026-12-14's walk of every run tree a steal that took it before the walk could
set it RUNNING after the re-check and sleep before the spin let the free go on.
A test frees a thread it readied only after claiming it off its tree
(`sched_claim_for_test`, which marks it CLAIMED) or after its exit.
Only then unlink and hand the stack to `kstack_free`,
which caches it or restores its guard and frees it. In a `KERNEL_TESTS` build a
kproc thread is taken off the kernel suite's list of test threads
(`test_kthread_forget`, under that list's leaf lock) between the spin and the
unlink, so the suite never reads a listed thread after its free
([[sub-substrate-kernel-suite]]).

**The account (MM-1).** `pool_pages` are charged to the payer's account as `CLASS_META`, and `pool_sponsor` keeps who paid, with a reference, until the same two sites that return the pool: `thread_reap_dead` and `thread_destroy`. [[sub-kernel-accounts]].

## Data structures

`struct Thread` is 1776 bytes, pinned by a `_Static_assert` whose message is
a running changelog of every append and why. `magic` at offset 0, same SLUB
double-free defence as `Proc`. Alignment is `_Alignof(struct Thread)` (16,
from the embedded `Context`'s `_Alignas(16)` vector block) — passing a
hardcoded 8 worked only by the accident that the size happened to be a
multiple of 16, and a future field could have silently misaligned every
slab object after the first.

The largest single append is a **520-byte floating-point save area** for note
delivery, which took the structure from 1232 to 1760 and cost the dedicated
slab cache one object per page — three per page down to two. The alternative,
allocating that area lazily or on the heap, was considered and rejected on a
hard constraint rather than a preference: **note delivery must stay
allocation-free**, so the space has to be pre-committed in the descriptor or it
cannot be relied on at the moment it is needed. The assertion message carries
the whole argument, which is why it reads as a changelog rather than a number.

The tail is dense with single-purpose flags that each fit an existing
padding hole: `cpu_pinned`, `exit_close_active`, `debug_ss_armed`,
`stop_unwinds`, `stop_no_park`, `stop_unwound` (the elected 9P reader holds
the first two for its whole recv, so a stop unwinds it at any byte and the
caught arm latches `note_unwound` for it; a wait for a fork's copy sets the first as well,
[[sub-kernel-addrspace]]; no die-check reads them since the
seam-90 close, [[chg-2026-10-06-seam90-close]]), and since 2026-09-29
`note_interruptible`: whether a caught note may unwind the thread's current
wait, set only by the vivarium dispatcher for signal(7)'s list and cleared at
the syscall exit and around a page-in ([[sub-kernel-notes]]); and since
2026-12-25 `job_continued`, a job stop of this Proc has ended since the thread last asked whether it may read its
terminal ([[sub-kernel-jobctl]]): the resume sets it under `threads_lock` before it lifts the stop, the thread clears it before it
asks; since 2026-12-25
`stop_gives_up` (a `u8` of three values, the last byte of that hole): a stop ends the
handshake its thread is in instead of parking it there, for the one who opens a service's
name for everybody that waits ([[sub-kernel-ninep-attach]]); since 2026-12-28
`stop_held` (a `bool`, the last byte beside `note_holds_copies`): a stop waits for what the thread does while
it stands, so none of its sleeps parks or unwinds for one ([[sub-kernel-rendez]]); only a flush of held
writes sets it, with save and restore ([[sub-kernel-ninep-dev9p]]); and since
2026-09-30 `note_claim` (a u16 since 2026-11-02, beside `last_cpu`, when `usr2` took a
bit no byte holds, as `note_target` and `note_direct` did in place), the caught-note
families this thread has claimed, which
only the thread itself writes and its EL0-return tail releases; and since
2026-10-12 `note_target`, the families the posting walk designated this thread
for, set under its `wait_lock`, turned into its claim when it unwinds, released
at its tail, handed off at a wait that cannot take them and dropped at its exit,
and `caught_wait`, the kind of wait the thread is in (none, unwinds, holds),
published under its `wait_lock` by the sleep cores (ARCH 8.8.3; both bytes come
out of the padding beside `in_handler`; a wait that only CPUs bound counts as none, `sleep_brief`,
[[sub-kernel-rendez]]); and since 2026-11-02 `note_direct`, the
families posted to this thread alone, one bit each, set by any poster with an atomic
OR and consumed at this thread's tail, or moved to the queue when the Proc turns
self-managing ([[sub-kernel-notes]]; a third byte from the same padding); and since
2026-10-05 `cons_frozen_unwound`, the console's record that a caught note
unwound one of the thread's frozen reads, so its next console read re-takes the
reader slot by waiting; the thread sets and consumes it, and exec clears it
([[sub-kernel-cons]]); and since 2026-10-07 an exit-close flag in the same
hole (ARCH 7.9.1): `death_held` (`kthread_join_active` until 2026-12-26). While it
is set no death reaches the thread's sleeps, not even the kill that forces a final
close. `loom_free` sets it, with save and restore, around its SQPOLL kthread join
([[sub-kernel-loom]]), and `addrspace_lock_to_finish` around its wait for a fork's copy
([[sub-kernel-addrspace]]). A second flag,
`closes_never_wait`, was removed in B-3h's audit round 3: `Dev.close` now waits on no
thread, so nothing needs to mark one ([[sub-kernel-ninep-dev9p]]). `exit_close_active` has
one setter again, the at-exit close. The struct size is unchanged at 1760.
Since thread-model C6, `pool_pages` (a byte taken from the padding beside
`in_handler`) holds the pool charge the thread returns; still 1760. The poll
chunk (2026-10-28, [[chg-2026-10-28-poll-hook-walks]]) appended `table_owed`
(into the tail pad: 1760) and then `lock_owed` + `defer_depth`: 1776, still two
per 4 KiB slab -- the walks the thread owes under the process table lock and
under a deferring lock, and how many deferring locks it holds
([[sub-kernel-poll]]). `thread_release` extincts on a thread freed still
counting a deferring lock or owing a walk on either chain (ChainDrained), and
on one still on a timer base, which the next tick would walk
([[sub-kernel-rendez]]).
`cpu_pinned` is the single
clean unstealability predicate that replaced the old `kstack_base != NULL`
gate — the #860 root cause was that `g_bootcpu_idle` owned a real kstack, so
the old gate did not exclude it.

`rendez_blocked_on` is the reverse pointer that makes the death cascade
possible at all: the *only* record of "Thread T sleeps on Rendez R". Only
the owner writes it, always under the owner's `wait_lock`; the cascade only
reads it, under the same lock. That read-only waker→sleeper edge is what
keeps the #811 lock graph acyclic.

### Two fields added by ARCH 8.12

`Thread.in_syscall` -- set at SVC entry, cleared before the EL0-return tail.
While it is set, `preempt_check_irq` refuses to switch this thread out: the
syscall body runs with interrupts ON but is still NON-PREEMPTIBLE, which is the
property Phase 0 deferred and the implementation accidentally built as
"interrupts off" instead. It is deliberately NOT `preempt_count`: three live
assertions forbid a syscall-wide count, the decisive one being the leaked-count
check at the EL0 return, where a syscall-wide count is definitionally the leak
it extincts on. A kernel thread carries no marker and stays preemptible, which
#810 depends on.

The kernel-stack **watermark** -- the usable region is filled with a
distinctive constant at every `thread_create`, a cached block's as well as a
fresh one's, and scanned upward from the guard
for the first word that is not it. That word is the deepest the stack has EVER
reached. Reading a RUNNING thread's watermark is deliberate and its answer is
honest in the direction that matters: a running thread only pushes its frontier
lower, so a concurrent write makes the reported depth deeper, never shallower.
The caller pins the Thread under its Proc's thread lock; the scan needs no lock.
`/ctl/kstack` reports it per Proc and as a whole-system peak.

It exists because nothing in the tree could report stack depth at all, and ARCH
8.12 puts an IRQ frame on a syscall stack that has never carried one. The bound
that sized that chunk is static and has 797 unfollowed indirect edges under it,
so it is a LOWER bound and wanted a witness.

`thread_kstack_used(t, budget_words)` takes a **scan budget** (NULL = unlimited)
because the scan's cost is INVERTED: it stops at the first touched word, so a
SHALLOW thread costs MORE than a deep one, and the only in-tree caller walks
every live Proc with IRQs masked. That made an unprivileged program able to
inflate a masked window simply by spawning threads -- it needs no privilege to
do so, and only the READER is gated. The budget is decremented per word; a
caller that finds it 0 on return MUST report the answer as a LOWER BOUND,
because a truncated scan returns a SHALLOWER number than the truth and a
silently-truncated watermark is worse than none. `/ctl/kstack` spends
131072 words (1 MiB of loads) per read and says so in its output when it runs
out. Found by the ARCH 8.12 audit round (F2).

## Concurrency

`thread_link_into_proc` / `thread_unlink_from_proc` take the Proc's
[[lock-proc-threads]] (they took [[lock-proc-table]] until thread-model C3).
The link counts the thread in `thread_count` and `live_threads`; the unlink
drops `live_threads` too when the thread never committed. Both decrements of
the live count -- that unlink and the exit commit -- wake an exec's claim
waiting for the caller to be alone (`proc_exec_live_dropped_locked`,
thread-model C5, [[sub-kernel-proc]]); a new path that lowers the count without
it leaves the exec asleep. Freeing a never-run thread is a creator's act: freed
by another Proc's thread once every other thread has committed, it would take
the count to zero with no thread left to publish the ZOMBIE, so a test that
abandons an admitted thread after a kill readies it instead (it dies at its
first die-check). `kernel/test/test_thread_spawn.c` holds the spawn, exit,
reclamation and exec-claim tests; its `xc_*` fixture forks a child whose main
claims with peers of each kind in place and settles every one on a budget, and
its unborn thread belongs to whichever side takes it first. The user spawn arms
build a thread unlinked (`thread_alloc_user` / `thread_alloc_forked`) and link
it through `proc_thread_admit`, or free it with `thread_free_unlinked`.
`thread_commit_exiting_locked` is the only writer of `THREAD_EXITING`, always
on the calling thread; a kernel thread's terminal uses `thread_kthread_retire`,
under the same lock. `thread_reap_dead` unlinks under the same lock, so a
walker holding it never meets a freed thread; it takes the lock after the
run-queue lock is released, the only lock its CPU held, and it is the one
threads_lock that CPU holds. Before multi-thread Procs the lock was unnecessary
(one writer per Proc, ever); the P6 lift introduced a second writer
(`SYS_THREAD_SPAWN` from a peer Thread on a peer CPU) and without the lock a
walker could observe `p->threads = new_head` published before
`new_head->next_in_proc = old_head` was visible — terminating the walk at
the new head and missing every pre-existing thread. The lock makes
`(head, next_in_proc, thread_count)` one linearizable observation.

Tids and pids are one id space since thread-model C6: `proc_id_alloc`'s
64-bit counter ([[sub-kernel-proc]]). An id is never reused, so the counter is
cumulative rather than a count of live threads, and an unprivileged
create-and-join loop walks it toward `PROC_ID_LAST` (2^31 - 1); past it every
draw answers -1. A draw is the PAYER's: a thread whose kernel memory a user
Proc pays stops at `PROC_ID_USER_LAST`, the TCB's tail (the last 2^20 ids)
stays open to exempt payers, and a refused draw leaves the counter unmoved, so
no user's churn spends the ids the TCB spawns with (operator vote 10). `thread_new` claims the tid first,
before anything is allocated, and returns NULL on a spent space, which both
spawn arms report as EAGAIN (`proc_id_space_spent`), a system limit, rather
than the ENOMEM of a pool refusal or a short allocator ([[inv-i32]]); only the
boot idles, which cannot fail, still extinct. A main thread's tid is not
drawn but claimed (`PROC_FLAG_MAIN_TID`, above). The pre-P6 non-atomic `++`
could hand two peer spawns the same tid and break `pthread_self` uniqueness.

`thread_switch` masks IRQs across its entire mutate-switch-resume window.
The `set_current_thread(next)`-before-`cpu_switch_context` sequence is a
torn state — `current_thread() == next` while the CPU still runs `prev`'s
registers — and a timer tick landing there drives `sched()`, which reads
`current == next` and saves `prev`'s live state into `next->ctx`. The mask
is balanced per-thread: the saved state rides `prev`'s kstack and is
restored when `prev` is switched back to.

## Invariants enforced

- The `on_cpu` gate is the impl of "a ctx/kstack is never written by two
  CPUs concurrently" ([[inv-i21]]'s thread half; the scheduler dossier owns the
  migration protocol proper).
- [[inv-i44]]'s thread half: a forked child resumes the parent's frame on its
  **own** stack, and the constructor refuses to be the place that decides
  otherwise — the stack pointer is a required argument, not a default.
- [[inv-i31]] composes here rather than being enforced: a shared-memory child
  gets a fresh `Thread` over the *parent's* address space, so the pre-switch hook
  resolves the same address-space identifier. One address space is one ASID
  however many threads reach it.
- `cpu_pinned` keeps every boot/idle-stack thread on its own CPU.
- The kstack guard region enforces stack-overflow detection per thread.
- [[inv-i48]]'s free half: `thread_reap_dead` is the one free of an exited user
  thread, run after its last switch-out completes. Under `KERNEL_TESTS`,
  `thread_commit_exiting_locked` extincts if a Proc's `thread_count` exceeds its
  `live_threads` by more than the online CPUs.
- [[inv-i32]]'s pool half for threads: every non-kproc thread's kernel memory
  is charged at create and returned exactly once (`thread_reap_dead` before its
  unlink, else `thread_destroy`), so a thread bomb meets the pool's bound, not
  the reserve's. `thread.kernel_memory_charged_to_the_pool` reads the pool
  across each kind of create and free, and asserts the reaper's order through a
  `KERNEL_TESTS` watch (`g_thread_reap_watch_pid`) that records the pool at the
  reaper's entry and at its unlink; `thread.pool_refuses_users_keeps_tcb`
  drives the pool's edge.

## Error paths

Every constructor returns NULL on OOM with internal cleanup (descriptor
freed; a fresh block whose guard could not be set goes back to the buddy),
on a spent id space, and when the pool refuses a non-exempt payer. Everything else extincts: `thread_free`
of a corrupted/already-freed/RUNNING/current/uninitialized Thread, or of an
exited user thread (a second reaper); `thread_reap_dead` of a corrupted,
not-exited or kernel thread;
`thread_switch` into a corrupted, uninitialized, EXITING, `on_cpu` or
queued thread; `thread_unlink` on a list-head mismatch; a stack whose guard cannot
be restored on its way back to the buddy (`kstack_release`); a spent id
space at a boot idle's create.

## Performance

Thread creation is a pool charge (an atomic add; under pressure the Image
cache's reclaim first, [[sub-kernel-mm-phys]]), one SLUB alloc + a stack from the cache (a leaf lock, a
pop, the 16 KiB poison) or, on a miss, four order-0 allocs + a slot + four leaf
PTE writes + a `dsb` (invalid to valid invalidates nothing) + the poison. A free is a
push, or past the bound four PTE clears + four by-VA invalidates + four frees + the
slot. A thread's kernel memory is five pages, against nine before the range. Measured
on the Mac under HVF (`--config ci`, the suite's `thread.kstack_create_free_cost`),
BEFORE the range: a create+free cycle cost 924-1018 ns from the cache and 1417-1570 ns
from the buddy, against 2802 ns before C2. The suite prints this and
`thread.kstack_costs_its_four_pages` on every run; the range's own figures are owed
its first boot. `thread_free`'s `on_cpu` spin is bounded by a single in-flight
switch (the peer always resumes and clears it) and cannot deadlock because
`thread_free` is always called lock-free;
`g_thread_free_oncpu_waits` counts how often it actually had to wait, which
is the running proof that the window is real.

A user thread's free runs on the resume path of its last switch-out, with IRQs
masked: one unbounded scan of the dead stack, one thread-lock hold, a cache
push (or a guard restore and buddy free past the bound) and a slab free. It
adds about 200 B of frames to that path (`thread_reap_dead` 48 B,
`thread_destroy` 48 B with the stack free inlined, then
`mmu_restore_normal_range` 48 B or `kmem_cache_free` 64 B and `free_pages`
32 B, from `-fstack-usage` at C1b), which can be the resume of a thread asleep
at the bottom of the deepest syscall chain (ARCH 8.12).

## Prosecution

- **#788 is the shape to keep in mind.** `thread_free` freeing a
  SLEEPING-but-still-`on_cpu` thread returns its slot and kstack to the
  allocators while a peer CPU is still writing them; the stack cache's LIFO
  (buddy LIFO before it) hands the same memory to the very next
  `thread_create`, and the stale register-save
  corrupts the *recycled* thread's `ctx.sp` → a wild SP fault in its own
  guard, reported as "kernel stack overflow". SMP-only, ~10-20% on the exact
  clean binary. Any change to the free path must preserve the gate order.
- The `thread_switch` safe-use contract: the target must be off-CPU *and*
  off-tree, and both are gated -- off-CPU by `on_cpu`, off-tree by
  `run_tree_owner`, which names the tree that holds a thread (its links do
  not: a lone band head has none). Until R30 (2026-12-14) the off-tree half
  was a documented contract only.
- `ctx.ttbr0` baked to the kernel root is a fail-safe, not an optimization —
  do not "fix" it to the Proc's root.
- The guard restore before `free_pages` is not optional: a page left
  no-access would silently fault its next user, whatever that user is. It
  is the ONLY restore: a cached block whose guard is open loses overflow
  detection for every thread that runs on it next. A restore that fails
  extincts; a guard that could not be restored never reaches the buddy.
- **A reused stack is never zeroed.** The poison in `kstack_free` is the only
  scrub between two owners, so it must cover the whole usable region, and
  `kstack_alloc` poisons a new one just so. Re-poisoning only down to the last owner's watermark would be sound
  only from an exact scan; a budgeted scan is a lower bound and would leave the
  deepest frames in place.
- `_Alignof` in the cache creation must stay; a hardcoded alignment is a
  latent slab-misalignment bug.
- **The fork frame copy enumerates fields, so it is complete only for the
  struct as it stands.** A member added to the exception frame is silently not
  copied — the child would inherit a zero where the parent had a value. What
  actually prevents that is a size assertion living with the *assembly* frame
  layout, in another file, whose purpose is the entry/exit ABI: an added field
  trips it and forces the author to update the assembly. Nothing routes them
  here. The completeness is real and the guard is incidental.
- **The two frame builders must keep disagreeing about zeroing.**
  `el0_birth_frame_init` zeroes every field before it writes its own; the fork
  copy reproduces the parent's. A fresh frame that stopped zeroing would leak
  kernel residue through the exception return; a fork that zeroed would break.
- **An EL0 thread's first switch-in must take the EL0-return tail.** A
  trampoline that `eret`ed on its own would run EL0 code before a stop, a death
  or a note could act ([[spec-debug-stop]] `BUGGY_SPAWN_AT_EL0`).
- **Floating-point for a fork must come from the live registers.** The caller's
  saved context is stale precisely because the caller is running.
- **The forked frame must stay at the top-of-stack address the entry path would
  have used.** Moving it silently breaks the shared exception return, whose
  offsets are stack-relative — the reuse of that audited path is the reason the
  address is what it is.

## Seams

- No dedicated per-CPU exception/IRQ stack: a kernel IRQ builds its frame on
  the interrupted thread's own kstack. Unrelated to #788 and recorded as
  future hardening in `thread.h`.

## Caveats

- **`kstack_base` is the guard base, not the stack base.** Arithmetic that
  assumes it points at usable memory is off by 16 KiB.
- **kthread and the per-CPU idles own no kstack** (`kstack_base == NULL`) —
  they run on boot stacks. Every free path is gated on that pointer.
- `thread_switch` is test-only. The comment in `thread.c` that once claimed
  it needed no IRQ mask was the *false premise that caused #101*; the
  regression hook `g_thread_switch_test_window_ns` exists solely to force a
  preempt into the torn window and is 0 in production.
- The absorbed `14-process-model.md` documented the thread state machine as
  `thread_block`/`thread_wake` — functions that do not exist; the primitives
  are `sleep`/`wakeup`.
- **A tid-addressed post finds an exited worker only until its free.**
  `proc_holds_tid` (behind tkill and tgkill) walks the list under the lock, so it sees a
  worker that has committed EXITING and not yet switched out (at most one per
  CPU) and answers ESRCH once the resume path has freed it.
- **Nothing re-checks the state after the `on_cpu` spin** (a HYPOTHESIS read
  from code on 2026-12-10, not reproduced). A steal that marks `t` on_cpu after
  the RUNNING re-check makes the spin wait out `t`'s whole run, and `t` can
  switch out SLEEPING or RUNNABLE, after which it is unlinked while on a wait
  list or a run tree. Only a free of a readied thread that has not exited can
  reach it: production frees exited threads, and some kernel tests free readied
  ones. Owned in OPEN-BUGS (2026-12-10T17:54:55Z).
- **A refused first create burns the pid as a tid.** `thread_id_for` claims the
  pid before the pool charge, so a Proc whose first create is refused gives its
  next thread a drawn tid. Every user-reachable first create is rfork's, whose
  failure frees the Proc, so no live main thread is affected; a kernel test
  that builds a Proc by hand can see it.

## Provenance

Originally written 2026-08-01; the section was left empty at the time, so the
first read's exact tip is not recoverable and is not guessed at here.

Re-read 2026-08-16 at `efd83109` — `kernel/thread.c` (820 lines) and
`kernel/include/thylacine/thread.h` (773). The only change since was the
fork-restore constructor and its pure decision function. Cross-checked this
pass: the exception-frame struct against the copy's field list (complete), the
size and offset assertions that guard it, both user trampolines' opposite
register-scrub dispositions, and the floating-point save's source.

[[chg-2026-08-16-thread-fork-restore]].

Thread-model C1 (2026-10-22): an exited user thread is freed by the resume path
of its last switch-out (`thread_reap_dead`), replacing the free at the next
create ([[seam-exited-threads-wait-for-a-create]], closed).

Thread-model C6 (2026-10-27): one id space (a main thread's tid is the pid;
exec moves it), the pool charge (`thread_new`, `THREAD_POOL_PAGES`,
`thread_create_kthread_for`) and the reaper's early return of it.

Thread-model C7 (2026-10-28): one first entry. `thread_alloc_user` builds a
fresh first frame (`thread_first_frame` + `el0_birth_frame_init`, x0 = arg) and
`thread_alloc_forked` the parent's, and both first switch-ins land in
`thread_user_trampoline` in the vector file, which takes the EL0-return tail;
`thread_fork_trampoline` and the spawn trampoline's register sweep in
`context.S` are deleted. Witness: `first_entry.spawn_into_stop_parks`.

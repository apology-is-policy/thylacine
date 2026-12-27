---
id: sub-pouch-thread
type: sub
parent: moc-pouch-seam
title: "pthreads and sleeping — over SYS_THREAD_SPAWN and torpor"
code:
  - usr/lib/pouch/patches/0004-pouch-pthread.patch
  - usr/lib/pouch/patches/0022-pouch-nanosleep.patch
  - usr/lib/pouch/patches/0088-pouch-cancel.patch
  - usr/pouch-hello/pouch-hello-cancel.c
  - usr/lib/pouch/patches/0033-pouch-getattr-np-main-stack.patch
  - usr/lib/pouch/patches/0045-pouch-main-stack-auxv.patch
  - usr/lib/pouch/patches/0091-pouch-wall-clock-waits.patch
  - usr/pouch-hello/pouch-hello-threads.c
audit: hard
guarded-by: [inv-i9]
validated-by: [prose, gate-smp]
locks: []
design: ["docs/POUCH-DESIGN.md"]
created: 2026-08-01
updated: 2026-12-26
---
## Purpose

POSIX threads on a kernel with no `clone` and no futex. musl's pthread
layer is retargeted onto three Thylacine primitives — `SYS_THREAD_SPAWN`
(41), `SYS_THREAD_EXIT` (42), and torpor (`SYS_TORPOR_WAIT` 39 /
`SYS_TORPOR_WAKE` 40) — plus `SYS_BURROW_DETACH` for stack reclamation.
Sleeping (`nanosleep`, `usleep`, `clock_nanosleep`) lands here too,
because on Thylacine a sleep IS a wait-on-address with a timeout.

## Contract

- `pthread_create` → `SYS_THREAD_SPAWN(entry, sp_top, arg, tls, ptid)`.
- `pthread_exit` / the sched-failure early exit → `SYS_THREAD_EXIT`.
- Every futex wait/wake in the layer (`__wake`, `__futexwait`, `__wait`,
  `__futex4_cp`, the barrier's inline loop) → torpor, with the `priv`
  argument discarded.
- `__unmapself` (asm) → `SYS_BURROW_DETACH` then `SYS_THREAD_EXIT`.
- `clock_nanosleep(clk, flags, req, rem)` → a torpor wait on a private
  stack word nobody wakes, looped against a deadline: on `CLOCK_MONOTONIC`
  for an interval, whichever clock is named, and on `clk` for an absolute
  time.
- `pthread_getattr_np(main thread)` → the extent the kernel STATES in the
  auxv pair `AT_STACK_BASE` / `AT_STACK_SIZE` (0045; 8 MiB since B-1b —
  0033's mirror of `exec.h` is gone); a kernel that writes neither tag is
  refused with ENOSYS, never guessed. A created thread still reports musl's
  own `t->stack` / `t->stack_size`, and its `guardsize` is a real PROT_NONE
  piece of the mapping since 0044 ([[sub-pouch-mem]]).

## Mechanism

**The tid publication has two independent guarantees, and the history is
why.** Pre-#111 the parent assigned `new->tid` only AFTER
`SYS_THREAD_SPAWN` made the child runnable, so at `-smp>1` the child
could reach `__pthread_exit`'s `__tl_lock` with `tid` still 0 — and
`__tl_lock`'s recursive fast path (`lock == tid`, with `0 == 0` when the
lock is momentarily free) then returned WITHOUT acquiring, so the child
unlinked itself from the thread list holding no lock and crashed on
`self->prev == NULL`. #111 fixed it child-side: `start()` captures
`SYS_SET_TID_ADDRESS`'s return (the kernel-authoritative tid) into
`self->tid` before any `__tl_lock` can run. #112 then fixed it at the
root, kernel-side: the 5th spawn argument `ptid = &new->tid` restores
Linux's `CLONE_PARENT_SETTID`, so the kernel publishes the tid BEFORE
making the child runnable and the racy post-spawn store is gone. The
#111 self-set is RETAINED — it now writes the identical value as a
second, independent guarantee.

**The thread-list lock is the clear-child-tid target.** `start()`
registers `&__thread_list_lock` (not a per-thread word) as this Thread's
clear_child_tid address; `SYS_THREAD_EXIT` atomically zeroes it and
torpor-wakes `UINT32_MAX` waiters — Linux's `CLONE_CHILD_CLEARTID`
applied to a userspace spinlock, so a dying thread releases the list lock
to any spinner without a userspace unlock it could not reach. The
sched-failure early-exit path re-targets clear_child_tid to
`&args->control` first, so the parent's `__wait` observes the exit
through its own word.

**The stack pointer is aligned DOWN.** After the `start_args`
subtraction `stack` is 8-aligned (`sizeof(start_args)` is 8- but not
16-aligned), so `sp_arg = stack & ~0xF` meets the kernel's strict
16-alignment gate; `args` lives ABOVE the worker's SP so its frame
writes cannot overwrite it.

**Timeouts clamp at one hour, and must.** The kernel REJECTS
`timeout_us > TORPOR_MAX_TIMEOUT_US` (1 h) with `-EINVAL` rather than
clamping — and `__timedwait_cp`'s dispatch (`if (r != EINTR && r !=
ETIMEDOUT && r != ECANCELED) r = 0`) translates that `EINVAL` into "no
error, no wait", so the caller's `do…while` in `pthread_cond_timedwait`
spun at 100% CPU until the absolute deadline came back under an hour.
That was the threads round's first **P1** ([[fnd-threads9b-r1-f1]]);
pouch clamps at the boundary. The hour that then runs out is not the
caller's timeout, and `__futex4_cp` answers 0 for it, a wake that came for
nothing: every caller loops on its word and comes back with what is left
until its deadline. (Until 2026-12-25 it passed torpor's `ETIMEDOUT` on,
which every caller takes for its own deadline, so a `pthread_cond_timedwait`
of three hours was over after one.) What is left is rounded up to
torpor's microsecond, so no wait ends before its time.

**`clock_nanosleep` is the same shape, deliberately.** It computes a
deadline, then waits in ≤50-minute chunks under the 1 h clamp,
re-measuring each iteration; a spurious return costs one re-measure.
`-ETIMEDOUT` from torpor means the CHUNK completed, not the sleep — the
loop decides that by re-reading the clock. Before it landed, `nanosleep`
was an unwired sentinel, so every `SDL_Delay` and frame pacer
busy-returned instantly.

**An interval is measured on the clock that nobody sets.** `nanosleep` and
`usleep` name `CLOCK_REALTIME`, and until 2026-12-25 their deadline stood on
it. The kernel steps that clock by itself, back too, when the clock chip and
the counter have come apart ([[sub-kernel-timer]]), and a sleep of a
millisecond then lasted as long as the step. POSIX has a set clock change no
relative sleep.

**A wait until a time of day looks at the clock once a minute (0091).** An
absolute time is about the named clock, and no step of `CLOCK_REALTIME` ends
a wait of torpor's: it is seen when the chunk under way ends. That chunk is 60
seconds for `TIMER_ABSTIME` on `CLOCK_REALTIME` and for a timed wait whose
deadline stands on it, the default of condition variables, semaphores, mutexes
and read-write locks. The kernel compares its clock with the chip as often
([[sub-kernel-timer]]). When a chunk of a timed wait ends, the clock is asked
whether the deadline has come, after the last chunk too: the clock may have
been set back in it. A chunk that ends before the deadline is a wake that came
for nothing, as the hour's is. Every other wait keeps its long chunk: nothing
steps `CLOCK_MONOTONIC`.

**A sleep for ever is 285 years.** What is left is counted in nanoseconds in
a `long long` and clamped there. `LONG_MAX` seconds, the usual way to say it,
overflowed into the past and returned at once.

`tools/test-pouch-sleep.py` runs both functions on the host against a kernel
whose two clocks the test moves, with planted faults. In the boot, joey
steps the wall clock back by 1000 seconds under `/pouch-hello-poll sleeper`.

**Requeue is gone.** `unlock_requeue` cannot move a waiter from the
condvar word to the mutex word (torpor has no `FUTEX_REQUEUE`), so it
stores and plain-`__wake`s; waiters race for the mutex and re-sleep on
it. Functionally correct, loses the thundering-herd optimization under
heavy broadcast.

**The main thread's stack bounds are stated, not discovered (0033).**
Upstream has no record of the initial thread's stack, so
`pthread_getattr_np` finds it: start one page below the page-rounded auxv
address and probe downward with `mremap(p-l-PAGE, PAGE, 2*PAGE, 0)` until
the call stops failing with `ENOMEM`. `mremap` is a sentinel on pouch, so
the first probe fails with `ENOSYS`, the loop body never runs, and every
pouch program was told its main stack is ONE PAGE (measured on the device:
`base=0x7ffff000 size=4096` with `sp=0x7ffffdb8`). Nothing asked until
JavaScriptCore did — `WTF::StackBounds` feeds the VM's recursion limit, so
`jsc` threw a stack overflow on its first call and could not even print it.
A conservative collector or Rust std's main-thread guard would read the
same wrong answer. The fix returns the mapping the kernel actually makes —
`POUCH_MAIN_STACK_TOP` / `_SIZE` MIRRORED `EXEC_USER_STACK_TOP` / `_SIZE` in
`kernel/include/thylacine/exec.h` until 0045 derived them from the auxv
(below) — a 1 MiB (8 MiB since B-1b) SPARSE demand-zero reservation
(`exec_map_user_stack` is `burrow_create_anon_lazy` since LINEAGE L-4a)
over a real one-page `prot==0` guard VMA. So the main thread, unlike a
created one, HAS a working guard page. `/pouch-hello-threads` pins the
mirror against the KERNEL, two-sided on purpose: a main-thread local must
lie inside the reported bounds AND the bounds must equal the `stack` row of
`/proc/<pid>/maps`, read at run time (exactly one such row, or the prover
refuses). "Contains" alone passed for years while the size was one page. joey
matches this prover on a LEG CENSUS
(`POUCH_CENSUS_THREADS` in `usr/pouch-hello/pouch-census.h` — one definition
read by the prover and by joey),
not on `exit 0`, so a stale binary cannot stand in for one with the
maps-row leg ([[sub-pouch-seam]]). The
first version of the second half compared libc with two literals written in
the prover — a copy of the copy, which stays green when the kernel's constant
moves and libc does not (audit r1 F3); the prover holds no literal now.

**Derived, not mirrored (0045, B-1b, 2026-09-23).** The mirror constants are
gone. exec writes the pair `AT_STACK_BASE` (0x5342) / `AT_STACK_SIZE` (0x5353)
— private tags above musl's `AUX_CNT`, beside `AT_VDSO_CLOCK` — from the very
constants that size the mapping ([[sub-kernel-exec]]), and
`pthread_getattr_np` walks `libc.auxv` for them; a kernel that writes neither
is refused with ENOSYS, never guessed (0034's rule: a skew is loud). The stack
is 8 MiB (decision 4 of the browser arc; JavaScriptCore asks for 5). The
prover keeps the maps-row equality and adds `size >= 8 MiB`, a 4 MiB
`volatile` frame touched at both ends (fatal under 1 MiB), and every worker's
`---p` row of exactly its `guardsize` immediately below its `stackaddr` in
`/proc/<pid>/maps` — the guard VMA exists; `/pouch-hello-guard` proves it
faults ([[sub-pouch-mem]]). Each worker takes the table with one `read`, not
stdio: the kernel renders it afresh on every read and the other workers'
stacks are mapped and unmapped meanwhile, so 1 KiB refills would stitch rows
from different tables and could count a guard row twice or not at all.

## Data structures

musl's `struct pthread` unchanged. `struct start_args` unchanged, placed
on the new thread's stack above its SP.

## Concurrency

The whole surface. Its wait/wake correctness is the kernel's
([[sub-kernel-torpor]]); pouch's contribution is (a) not losing a wake by
mis-clamping a timeout, (b) the tid ordering above, and (c) the
`cnt < 0 → INT_MAX` normalization in `__wake` with an explicit
`(unsigned int)` cast at the syscall site, so a future caller bypassing
the normalization cannot sign-extend a negative into a near-`UINT32_MAX`
"wake all" by accident.

## Invariants enforced

- **[[inv-i9]] (consumer side).** Every pouch wait is a torpor
  `(addr, expected, timeout)` whose compare-and-register the kernel does
  under a bucket's lock; pouch's obligation is to pass an expected value it
  read before the decision to wait, which musl's futex idiom already
  guarantees. The F1 clamp bug was the one place pouch broke the contract
  — not by losing a wake, but by turning a legal wait into a spin.
- **P-3** — `pthread_attr_setprotocol(PRIO_INHERIT)` fails at attr-set
  time rather than degrading silently; `SYS_THREAD_SPAWN`'s `-EINVAL` is
  preserved (not collapsed to `EAGAIN`) so a bad `pthread_attr_setstack`
  is diagnosable.

## Error paths

`EAGAIN` for spawn failures (POSIX), except `EINVAL` preserved.
`ETIMEDOUT` from the clamped waits. `a_crash()` if
`SYS_SET_TID_ADDRESS` returns negative — defense-in-depth: the kernel
gates `tidptr` on 4-byte alignment and the user-VA bound, and
`&__thread_list_lock` is BSS-resident so it satisfies both today, but a
linker-script change landing it misaligned would otherwise silently
disable the handoff and hang every `pthread_join`.

## Performance

A spawn is one syscall. An uncontended lock/unlock never enters the
kernel (musl's userspace fast path is untouched). A contended wait is one
torpor call; since the #343 lock-free mismatch return, a wait whose value
already changed does not even take a bucket's lock.

## Prosecution

- The 1-hour clamp must stay ≤ `TORPOR_MAX_TIMEOUT_US`; raising the
  kernel bound without raising this reintroduces the spin.
- Both tid guarantees must stay (the kernel publish AND the child's
  self-set); deleting either restores a race that only appears at
  `-smp>1`.
- `__unmapself` must remain the only stack-reclaiming path for a detached
  thread (a C path cannot munmap its own stack — SP would dangle).
- Any new futex-shaped call site must go through the four retargeted
  helpers, not a hand-rolled `SYS_futex` (which is a sentinel).
- The 0033 constants are a MIRROR of `exec.h`, not a derivation. A change
  to the kernel's stack layout must change both, and the boot prover is
  what makes forgetting loud. The derived form — the kernel passing the
  extent in auxv — is recorded as part of browser finding F8
  (`docs/browser-status.md`) and is an ABI change, so it is the operator's.

## Seams

[[seam-pouch-guard-pages]] (closed at B-1b: the guard is real) ·
[[seam-pouch-process-shared]] (`PTHREAD_PROCESS_SHARED` compiles and
links but does not synchronize cross-Proc — torpor's wake set is keyed on
the caller's Proc).

## Caveats

- A created thread's guard is musl's `DEFAULT_GUARD_SIZE` (8 KiB) unless
  the attr says otherwise; it and the usable part are two pieces of ONE
  mapping at two prots, and `__unmapself` (0004) detaches both in one range
  detach. (Until B-1b the guard was writable — pouch's `mmap` minted RW
  whatever the prot and `mprotect` was ENOSYS; [[sub-pouch-mem]].)
- **`pthread_cancel` ends a wait** (0088; operator votes 227 and 233). It stores
  the flag, then posts `threadint` ([[sub-pouch-signal]]) at the thread, which
  takes it in `__pouch_threadint`: with cancellation disabled, or at no
  cancellation point, it goes on and the row restarts the call; with
  `PTHREAD_CANCEL_ASYNCHRONOUS` the thread ends there; in `__syscall_cp_asm`'s
  gap or call (`cancelpoint`) it answers `SYS_NOTED(NINTR)`, so that call does
  not wait and `__syscall_cp_c` reads the `EINTR`. `cp_leave` takes a promise
  that came too late with one call that never waits, the flag cleared first:
  otherwise a later call of the program's would end with an `EINTR` nobody sent.
  A handler's own cancellation point puts back what it found (`was`). A thread
  that ends takes no more of these notes: `__pthread_exit` says so first of all
  (`cancel_is_over`: `cancelover`, set under `killlock`, which the sender holds
  from its look to its post), and one that was sent before arrives where the
  mask opens again. A thread can see the flag and be in its cleanup handlers
  before the note comes, and a sleep there would end early (as with musl's
  SIGCANCEL on Linux). Host test
  `tools/test-pouch-cancel.py` brings the note and one signal at every step;
  the kernel's half is `specs/note_break.tla`; `/pouch-hello-cancel` runs it.
  A sleep whose time is over already looks at the flag too (`pthread_testcancel`).
  A thread at no cancellation point, or with cancellation disabled, may see one
  `EINTR` per `pthread_cancel` from a call that no row restarts (`nanosleep`,
  `poll`, `sigsuspend`, a wait with a time), as on Linux.
  What is no cancellation point calls none: `ioctl` and `posix_spawn` read, write
  and close with raw calls, for the first write to stdout asks for the window with the
  stream's lock held, and a thread that ended there kept it for ever (0088; the host
  tests of both count such calls, `/pouch-hello-cancel` leg `goes-on`).
  Limits: `open`, `openat` and `creat` are no cancellation points; no note is taken inside a handler, so a handler that waits is not
  cancelled before it returns, and a thread that left a handler by
  `siglongjmp` is cancelled at its next look at the flag, never out of a wait
  ([[sub-pouch-signal]], `in_handler`).
- `pthread_atfork` is a no-op (no fork);
  `SYS_set_robust_list` is a sentinel, so a thread that dies mid-hold
  leaves a robust mutex held with no kernel-side cleanup.
- `tl_lock_count` would go stale if a future caller took
  `__thread_list_lock` recursively and then exited (the kernel force-zeroes
  the lock; the count does not follow). Unreachable today — every caller
  takes it non-recursively.
- The sched-failure early-exit branch is unexercised by
  `/pouch-hello-threads`.
- `/pouch-hello-threads` reads the kernel's `threads:` line of
  `/proc/<pid>/status` in three legs. The kernel frees an exited thread when
  its CPU switches away from it ([[inv-i48]]), so a joined thread is counted
  only while it finishes on its CPU. held-counted runs before any other thread
  exists: four workers held behind a mutex are counted (5 with main), the
  positive control that the reading sees the workers at all. exited-freed joins
  them and, creating nothing, waits up to 5 s for the count to read 1; a kernel
  that freed exited threads only at a create would leave all five. join-churn
  starts and joins 300 workers one after another, past the old fixed cap of 256
  (the budget is 4096 by default since thread-model C6), and
  requires 1..ncpu counted afterwards: main and at most one worker per other
  CPU still finishing. joey runs it as the system principal, which the cap
  exempts, so only the count shows a leak there; with no reap at all the leg
  read 310 (2026-10-20).
- **A new thread starts with its creator's signal mask** (POSIX; thread-model
  C7, operator vote 2026-10-29). `pthread_create` blocks every application
  signal across `SYS_THREAD_SPAWN`, the kernel starts the thread with that mask,
  and the thread's first act restores its creator's own: `start()` and
  `start_c11()` call `__restore_sigs(&args->sig_mask)` (0065), where `start()`
  used the `SYS_rt_sigprocmask` sentinel (ENOSYS) and so ran every thread
  unmasked, and upstream's `start_c11()` restores nothing. The `mask` leg makes a
  thread while main blocks SIGINT (it reads SIGINT blocked) and, as the control,
  one while SIGINT is open (it reads it open). That leg reads the TLS shadow,
  which `__restore_sigs` writes whatever the kernel did, so two more legs reach
  past it (C7 audit r2 F2): `mask-c11` is the same pair through `thrd_create`
  (the `start_c11` path, untested until then), and `mask-queued` is the kernel
  half -- main catches SIGINT, blocks and raises it so it queues, makes and joins
  a thread, and unblocks; the handler must run on main, where a newborn the
  kernel started unmasked would have taken it at its first entry.
- **`pthread_kill` names one thread since 0067 (thread-model C4, 2026-11-02).**
  It was the `SYS_tkill` sentinel, so it answered ENOSYS, and `raise` posted a
  process-directed note a peer could take, although POSIX makes `raise` the same as
  `pthread_kill(pthread_self())`. Both now call `SYS_postnote_tid` (138), under the
  killlock for `pthread_kill`. SIGABRT is `snare:abort`. Signal 0 posts nothing, a
  signal with no note is EINVAL, and a `tty:*` one is EPERM. A blocked worker's wait rides the note out
  ([[sub-kernel-notes]]'s seams), so `kill-blocked` asks only that the worker takes it
  no later than the call's end, of a note whose post had returned before the sleep could end. Main can
  be woken too late for that on a slow machine; the leg reads both times, wants such a note taken by the
  worker's next call, and sleeps longer (until 2026-12-23 it took a post at a worker that had finished,
  which answers 0 and delivers nothing, for a lost note). `kill-worker` (a spinning worker takes it, main does
  not), `kill-masked` and `raise-masked` (a masked target keeps it while an open main
  is left alone, and the unblock delivers) and `kill-answers` pin the rest; `kill-usr` is `kill-worker` with `SIGUSR1`, which has
  its note since 0068 (2026-11-02), and `kill-answers` uses `SIGALRM` for a signal with none.
  `mask-queued` moved to `kill(getpid())`: `raise` now waits on its own thread, which
  no newborn can take from, so the leg would prove nothing.
- **C11 `thrd_create` works since 0066 (2026-10-29).** Until then `start_c11()`
  never registered `&__thread_list_lock` as clear_child_tid (0004 re-armed that
  handoff in `start()` only, having replaced musl's `CLONE_CHILD_CLEARTID`
  clone), so a C11 thread exited holding the thread-list lock and `thrd_join`,
  and every later thread create, waited forever. `mask-c11` found it by hanging
  C7's phase f boot; it had passed as "patched but untested" since 0004.

## Provenance

[[chg-2026-05-23-p6-threads-b]] (0004 + [[adt-threads9b-r1]], 2 P1) →
#111 / #112 (the tid ordering, kernel-side; see
[[sub-kernel-thread]]) → [[chg-2026-07-20-g7a-sdl-seam]] (0022,
`nanosleep` onto torpor for the SDL frame pacers) →
[[chg-2026-10-22-thread-model-c1]] (the `threads:` legs follow the free at the
switch).

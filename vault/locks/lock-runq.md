---
id: lock-runq
type: lock
title: "CpuSched.lock — the per-CPU run-queue lock"
kind: spin-irqsave (raw in sched(); trylock across CPUs and on the tick)
guards: "one CPU's run_tree[3] and nr_queued[3], the pending_release_lock and prev_to_clear_on_cpu handoff slots, and the wake-preempt decision (which reads current_thread() and cs->idle where they are stable)"
orders-before: []
created: 2026-08-01
updated: 2026-12-31
---
## Discipline

One per CPU, in `struct CpuSched`. File-private to `kernel/sched.c` — it
is not reachable from any other translation unit, which is why no
external caller can arrive already holding one, and why the deadlock
argument for `ready_on` is short.

The **innermost** lock of the wait chain:

    lock-proc-table -> lock-wait -> lock-timerwait -> lock-rendez -> lock-runq

Four acquisition disciplines, deliberately different:

- **Own CPU, `sched()`** — acquired **raw** (`spin_lock_raw`), i.e.
  uncounted by the #360 preempt count. This is the one cross-thread lock
  handoff in the kernel: `prev` acquires it, and the *resuming* thread
  (or a fresh thread's trampoline, via `sched_finish_task_switch`)
  releases it through `cs->pending_release_lock`. A per-thread count
  cannot balance an acquire and release in different threads. It is
  sound because the hold is IRQ-masked from `sched()`'s entry mask
  through the release, so it is non-preemptible by masking rather than by
  counting.
- **Own CPU, elsewhere** (`ready_on`, and the tests' `sched_claim_for_test`
  and `sched_in_cpu_tree`) — ordinary `spin_lock_irqsave`, counted.
- **Own CPU, the tick** — `spin_trylock`, counted, in
  `cpu_has_surplus_for_kick` (the busy-tick kick's walk past pinned
  threads, in IRQ context; since 2026-12-14). Every own-CPU holder masks
  IRQs, so the tick never interrupts one: a held lock is a peer's, and the
  tick does not wait for it -- no kick this tick. A trylock adds no order
  edge, so it is sound under whatever the interrupted thread holds.
  Since 2026-12-31 the tick also **waits** for it, in `take_over`, which moves
  a deaf peer's queue into this CPU's: only a peer can hold it, for one
  bounded operation, and that peer waits for nothing while it does. No other
  run-queue lock is held then; the peer's is tried under it, as `sched()` does.
- **Own CPU, the idle park** (2026-12-31) — `spin_lock`, for the one write
  of `idle_in_wfi` before the WFI. A peer clears that flag under this lock
  ([[spec-sched-mark]]).
- **A peer's CPU** — `spin_trylock` only, in `steal_from` (for `try_steal`
  and the tick's `take_over`) and in the tick's looks at its peers. A peer
  mid-mutation is skipped, never waited on. An IPI may be sent under it
  (`steal_from`): the sender takes no lock for that. The single exception is the
  tests' `sched_claim_for_test`, which takes the lock of the tree that
  holds its thread with a full acquire -- one lock at a time, so it still
  cannot cycle. `thread_free` takes none since 2026-12-14: it refuses a
  thread a tree may still hold rather than walking the trees for it.

## Held across

The **whole multi-step switch**, from `sched()`'s pick through
`cpu_switch_context` to whoever resumes on that CPU. That is unusually
long for a spinlock and it is the point: it is what makes a peer's
`spin_trylock` fail against a mid-switch CPU, and therefore what makes
the run tree hold only RUNNABLE, unclaimed threads at every instant a
peer can observe it. `RunqOnCpuSafe` in [[spec-sched-alpha]] is that
property; the two `ASSERT_OR_DIE`s in `pick_next` and `try_steal` are its
runtime enforcement.

Never held across a sleep — the thread that yields under it does not
*return* under it; the lock is handed off.

Released before the resume tail frees an exited user thread
(`thread_reap_dead`, [[inv-i48]]): the free takes [[lock-proc-threads]],
which must never nest inside this lock.

## Prosecution

- **Mask before you name the CPU.** `sched()` and `ready_on` both mask
  IRQs before reading the per-CPU index. Reading it unmasked lets a
  migration in the window leave the caller holding — and then leaking —
  a *foreign* CPU's lock, which is #104: a later `sched()` on the origin
  CPU spins on it forever. A loud-fail assert compares
  `cs - g_cpu_sched` to `smp_cpu_idx_self()` as the durable regression
  for a race that is otherwise timing-only.
- **The raw/counted split is exactly one acquire and two release sites**:
  the shared resume tail (`sched_resume_tail`, reached from `sched()` and
  `sched_finish_task_switch`) and `sched()`'s no-switch return. Releasing
  the raw acquire counted underflows the count (an extinction, and the
  first cut did it); releasing a counted acquire raw silently poisons the
  preempt gate.
- **The resume path must re-read `this_cpu_sched()`.** After
  `cpu_switch_context` the thread may be on a different CPU; the `cs` in
  its own frame names the wrong lock. Both resume sites (the `sched()`
  tail and `sched_finish_task_switch`) do, and the tail they share
  NULL-guards the slot because the test-only `thread_switch` primitive arms
  no handoff.
- **`ready_on` holds exactly one of these locks and never nests.** That
  is the entire deadlock argument for cross-CPU placement; a change that
  makes it hold two re-derives the argument from scratch.

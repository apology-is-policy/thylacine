---
id: sub-kernel-sched-smp
type: sub
parent: moc-kernel-scheduling
title: "The SMP protocol — on_cpu, work-stealing, the idle, and the tickless park"
code: ["kernel/sched.c", "kernel/smp.c", "arch/arm64/context.S", "kernel/include/thylacine/context.h"]
audit: hard
guarded-by: [inv-i21, inv-i18, inv-i8, inv-i9, inv-i48]
validated-by: [spec-sched-alpha, spec-sched-oncpu, spec-sched-tickless, spec-sched-rebalance, spec-sched-deaf, spec-sched-call, spec-sched-ctxsw, spec-thread-reap, gate-smp]
locks: [lock-runq]
created: 2026-08-01
updated: 2027-01-01
---
## Purpose

Let a Thread cross CPUs without two of them ever writing its saved
context, and let an idle CPU sleep without losing the work that arrives
while it is asleep. Both are the same difficulty stated twice: **a
context switch is not atomic**, and every window inside it is reachable
from another CPU.

This is the tree's most bug-prone surface. #788, #806, #807, #808, #860,
#801-F1, #104/#107, #866-F1, #363 all live here, and each one is a window
between two steps of a sequence that reads, in source, like a single act.

## Contract

- A Thread is claimed by exactly one CPU at a time. The claim is
  `t->on_cpu`; the claiming CPU is the only one that may load or save
  `t->ctx`.
- `on_cpu` is a **one-way safety signal**: a reader may act on
  `on_cpu == false`, and must never trust `on_cpu == true` for anything
  but "wait". The only inter-CPU edge that guards context reuse is the
  RELEASE-clear paired with an ACQUIRE-load.
- A CPU-pinned Thread (`cpu_pinned`) never migrates. Every per-CPU idle
  and `kthread` are pinned. A wake reads `last_cpu` for its home and not the
  waker's CPU, which is what `ready()` hands `select_target_cpu`. `ready_on`
  extincts on a pinned thread placed off the CPU it last ran on, and sends its wake
  IPI past the gate that keeps parked secondaries quiet in the test phase, since an
  idle peer cannot steal it and a parked secondary has no tick to find it.
- An idle CPU announces itself (`idle_in_wfi`) **before** it parks, so a
  peer that places work either sees the announcement and kicks it, or the
  IPI it sends lands pending and the WFI exits on it. This is
  register-then-observe, and it is [[inv-i9]] on the placement path.
- In production an idle CPU looks for work **before** it parks: it parks
  over neither its own queue nor a peer's stealable thread, only over work
  it cannot take (pinned, or behind a peer lock it could not try-take) or
  work that arrived after its look and was announced to another idle peer.
- Secondary CPUs are quiescent during the in-kernel test phase because
  nothing wakes them: no timer, no notify IPI (so no push placement, no
  busy-side kick, no newidle pull). Stealing itself is not gated, so a
  secondary that a test wakes may steal. Production turns the wakes on at
  the transition after the suite.

## Mechanism

**The claim/clear protocol.** A switch runs, in order:

1. `next->on_cpu = true` (RELAXED — consumed in program order on this
   CPU; a stolen `next` may already read true, and the re-store is
   harmless).
2. `cs->prev_to_clear_on_cpu = prev` and `cs->pending_release_lock = &cs->lock`
   — two handoffs parked in the *CPU's* slot, not the thread's.
3. `cpu_switch_context(&prev->ctx, &next->ctx)`. It reads two things from TTBR0
   and no flag. A zero ASID field (top 16 bits) means a kernel thread, which holds
   no V state: prev's side skips the save, next's side skips the load, and the
   registers go on holding the last EL0 thread's values, already in its Context,
   until the next EL0 thread's load replaces all of them. An equal value means one
   space: the MSR is skipped. One ISB closes every path. `sched_record_space`'s DSB
   stays even when the record does not change, because it also completes prev's
   cache maintenance before prev can run on another CPU.
4. Whoever resumes on this CPU — either a thread returning from its own
   `sched()`, or a fresh thread arriving at `thread_trampoline` (or, for a
   user thread's first switch-in, `thread_user_trampoline` in the vector
   file since thread-model C7) and calling `sched_finish_task_switch` —
   reads *that CPU's* two handoff
   slots, RELEASE-clears `prev->on_cpu`, and releases the lock.
5. If `prev` was an exited user thread, that same resume path frees it
   (`sched_resume_tail`, [[inv-i48]]), still with interrupts masked.

Step 4 is the subtle one. The resuming thread re-reads `this_cpu_sched()`
rather than using the `cs` in its own stack frame, because after
`cpu_switch_context` it may be on a **different CPU** than when it
entered — work-stealing moved it. The handoff is keyed to the CPU, so
whoever lands here finds the right `prev` and the right lock.

Step 5 decides before step 4 clears. Whether `prev` is `THREAD_EXITING` in a
user Proc is read while `on_cpu` still pins it: once `on_cpu` is false a
sleeping `prev` may be woken and stolen, and could exit and be freed on
another CPU before this one looks. An exited thread is never woken (nothing
wakes a thread past its commit), so a `prev` read as exited stays this
CPU's to free. The free takes [[lock-proc-threads]] only after the run-queue
lock is released ([[sub-kernel-sched]]).

**Work-stealing.** `try_steal` (wrapped as `balance_pull`, a shape that
can later host a push path) runs with this CPU's lock **held** and
acquires peers with `spin_trylock` only — a peer mid-mutation is skipped,
never waited on. It scans peers from a rotating start (`g_try_steal_rotate`,
so concurrent stealers do not all hit CPU 0 first), and within a peer
scans bands in priority order, walking **past** pinned candidates rather
than giving up on a band whose head is pinned (#866-F2: the head-only
scan diverged from the model's "any non-pinned member" and would strand a
thread queued behind `kthread`).

The victim is claimed — `on_cpu = true` — **under the peer's lock, before
that lock is released** (#801-F1). Without that, the stolen thread sits
out-of-tree, RUNNABLE and unclaimed in an unlocked limbo, and a
concurrent `thread_free` can observe it free-able and reclaim its context
mid-steal. With it, a racing `thread_free` either unlinked the thread
first (so the steal does not find it) or observes the claim after its own
walk and waits the steal out on its `on_cpu` spin.

The stolen thread keeps its key and what is left of its slice: a key is a
time, the same on every CPU ([[sub-kernel-sched]]).

`try_steal` distinguishes "all peers empty" from "some peer's lock was
held" via `contended_out`, because on the blocking path the two mean
opposite things: contended is transient (retry once after a bounded
relax), genuinely empty is a bug.

**The idle.** Every CPU has its own idle Thread, and it is an **ordinary
in-tree thread**: it lives in `run_tree[IDLE]`, it is dispatched by
ordinary `pick_next`, and it is skipped by `try_steal` because it is
pinned. That single change closes #860 by construction — the retired
design had cpu0 dispatch an *off-tree* `g_bootcpu_idle` through a global
pointer on a deadlock path, and that thread had a real kernel stack, so
leaking it into a tree made it stealable and a peer would then build
exception frames on a stack cpu0 still owned.

The consequence worth stating: while a non-idle thread is current, its
CPU's idle is *in* the tree (displaced when that thread was picked), so
`pick_next` can never come back empty. The old deadlock path is now
unreachable rather than merely unused.

cpu0's idle runs on `g_bootcpu_idle_stack` — a `struct secondary_stack`
identical to a secondary's, with a leading guard page mapped no-access —
because cpu0's `_boot_stack` belongs to `kthread`, which is suspended
mid-`wait_pid_for` once init blocks.

**`idle_in_wfi` accuracy (F7).** The flag means "this CPU's current
thread is its idle", and it is maintained in two places: the idle loop
sets it TRUE before its own `sched()` (covering the born-running first
iteration and the stays-idle no-switch case), and **`sched()` sets it to
`(next == cs->idle)` at every switch** (so a CPU that switched its idle
away to stolen work no longer advertises itself as idle — the bug both
review prosecutors found independently).

**Three notify paths, deliberately different.** `sched_notify_idle_peer`
picks *any* peer announcing idle that nobody has called yet and stops on
the first send — one peer waking to steal is enough, and waking several
is a thundering herd where only one gets the work. `ready_on` calls the
CPU that it placed a thread on; its IPI is the promptness half of the
placement, and the `need_resched_set` beside it, which no gate holds back,
the correctness half. `sched_notify_cpu` is for a CPU that is to act on the
thread it runs (`sched_kick_thread`, `tsleep`). All three are gated by
`g_sched_notify_enabled` so the test phase stays UP-like, a pinned thread's
placement apart.

**Push-complete placement (TI-4b).** In production, `select_target_cpu`
prefers an *idle* peer for a waking thread — `select_idle_target` rotates
across distinct idle CPUs — so a burst from one busy producer spreads
instead of piling onto the waker's tree behind a single best-effort kick.
When no peer is idle it keeps it local (the saturated regime, where the
busy-side kick rebalances instead).

**A CPU at rest runs what it wakes.** `cpu_rests`: the current thread is
this CPU's idle and nothing is queued behind it. A deadline or a device's
interrupt ended its WFI and readied a thread; it takes that thread itself, at
the end of the interrupt or of the park, so `select_idle_target` answers this
CPU and `ready_on` sends no peer to look. The second thread of a burst finds
the queue taken and goes to an idle peer. This holds for a CPU of any size:
`select_idle_target` says `DTB_MAX_CPUS` when no CPU is idle, and only then does a
machine with CPUs of two sizes place by capacity. `idle_in_wfi` cannot say this: it is
FALSE from the end of the WFI on, before the timers and before the interrupt's
handler run, and until S29-831 it was the flag that was asked, so every such
thread went to another CPU by an IPI.

**The test phase places nothing elsewhere.** With `g_sched_notify_enabled`
off, `select_target_cpu` returns `prev_cpu` before the capacity placement as
well as before the idle preference (operator vote 2026-12-14, M85), so on a
heterogeneous topology the suite stays UP-like for placement too. A thread
placed on another CPU there would get no IPI (`ready_on` sends one only with
the gate on), and a secondary arms no tick in the test phase, so it would run
only when some CPU's `sched()` stole it. `scheduler.test_phase_placement_stays_home`
fakes a big.LITTLE topology through the KERNEL_TESTS-only
`sched_capacity_override_for_test` and puts the DTB's back with
`sched_capacity_init` before any assertion can return. Production, gate on,
is unchanged.

**The idle park** (`sched_idle_park`, shared by cpu0's `bootcpu_idle_main`
and each secondary's `per_cpu_main` tail) is one IRQ-masked region:

    mask -> idle_in_wfi = true -> sched() -> [#363 re-check + newidle pull loop]
         -> sample starved -> arm one-shot -> WFI
         -> idle_in_wfi = false -> classify wake source
         -> re-arm periodic tick -> timerwait_tick() -> charge -> unmask

Four parts of that are load-bearing rather than incidental:

- The **flag before the arm and the WFI** is the register-then-observe
  that makes the arm-race safe ([[spec-sched-tickless]]).
- The **#363 re-check loop** (`while (cpu_has_queued_work(cs)) sched();`)
  stops the CPU parking over its *own* just-requeued thread. `sched()`
  picks before it requeues prev, so a slice-expiry preempt of a thread on
  an otherwise-empty queue dispatches this idle and the preempted thread
  lands in the tree right after the pick. The dispatched idle does not
  restart its loop — it resumes *inside* the park, past its own
  `sched()`, headed for the arm and the WFI — and no IPI exists for a
  local self-requeue.
- The **newidle pull**, in the same loop, stops it parking over a *peer's*
  stealable thread. A CPU whose real thread blocks reaches its idle through
  `pick_next`, because the in-tree idle sits in a band like any other, so
  that `sched()` never ran `balance_pull`. When the idle last switched out
  inside the park (one of the park's own `sched()` calls dispatched the
  thread, for example a sleeper the post-WFI `timerwait_tick()` woke
  locally), it resumes past that `sched()` with no steal of its own. A
  thread the IPI's IRQ-return preemption dispatched instead leaves the idle
  outside the park, and the next park's top `sched()` steals as before.
  Without the pull the CPU slept
  until its one-shot, a busy peer's tick kick or a placement onto it, while
  the thread waited on a peer that might itself be slow to run it (measured
  under HVF: 5-6 ms behind a stalled target). With the idle current and its
  own tree empty, one more `sched()` finds nothing local and steals. An
  unchanged `nctxt` means nothing was taken (pinned work, a contended lock),
  and the CPU parks; the busy-side kick still covers the contended case. A
  taken thread runs, and when it blocks the idle resumes inside the loop.
  Gated on `g_sched_notify_enabled`, like the push placement and the kick,
  so a test-phase park behaves as before. Linux does the same (newidle balance
  from `pick_next_task_fair`); Plan 9's single run queue never needed it.
  Modelled as `Pull` in [[spec-sched-rebalance]].
- The **wake-to-running restore** does two jobs. `timer_arm_this_cpu()`
  re-arms the periodic tick so a CPU woken from tickless idle runs the
  placed thread with slice accounting live. But re-arming also
  *deasserts* the one-shot's pending IRQ, so `timerwait_tick()` must be
  called explicitly right here: had the one-shot fired on a passed
  deadline, deasserting it would stop the handler ever running the scan
  for it, and the sleeper would never wake — a busy-spin of re-arm, fire,
  deassert, repeat.

**The busy-side kick (TI-4c).** Tickless removed something nobody had
named: the never-stopped 1 kHz tick *was* the work-steal re-poll, so any
work-arrival the single best-effort kick missed got pulled within a
millisecond anyway. Without it, queued work stranded on a busy CPU until
the backstop — a 2.4x boot slowdown. The fix is the Linux NO_HZ_IDLE
shape: a **still-ticking busy** CPU with surplus queued work and a parked
peer kicks one peer to come steal.

Surplus is what a peer could take. `cpu_has_surplus_for_kick` walks the
INTERACTIVE and NORMAL bands past `cpu_pinned` threads, as `try_steal`
does, so a CPU whose queued work is all pinned does not kick (operator
vote M82, 2026-12-14; before it, a pinned head sent a peer an IPI every
busy tick for nothing, and no back-off state was added instead). The walk
dereferences queued Threads, so it holds the run-queue lock, taken with
`spin_trylock` from the tick ([[lock-runq]]): a held lock means no kick
this tick. The lock-free head read before it, `cpu_has_queued_work`, asks
a different question -- is anything queued here at all -- and the #363
loop and `sched_yield_hint` ask that one, because a pinned thread queued
on a CPU is work only that CPU can run.

**A CPU that does not come** (S29-834, S29-841). A virtual CPU that its host does not run takes
no IPI, stays marked idle if it was, and has no tick of its own. What the others know of it is
kept in its own record, as two times. `called` is when another CPU first called it since its
marking, and `ran` its last tick or the end of its last sleep. `note_call` writes the one, for
whoever is about to send the IPI: `ready_on` with a thread for it, in the hold of its queue's
lock, or `sched_notify_idle_peer` with work elsewhere (`first_call`: only for one that is marked).
From the note to the IPI IRQs are masked, or the caller holds a lock and owes it (`send_call`): else a
switch in between would leave that CPU asleep and passed over until the caller runs again.
Only `mark_idle` clears it, in the same step as it sets `idle_in_wfi`, and the looks at the
queues come behind that. So a CPU that sleeps and was called has an IPI on its way
([[spec-sched-call]]), and it is not called again: a deaf one costs one IPI, and the word goes to
another. A note that is made while the CPU goes to work is stale until its next marking. It is
read as an age alone, where that does no harm.

A tick asks about more than its own queue. `look_at_peers` names the peers that hold work
another could take and were called over `SCHED_CALL_NS` (0.9 ms) ago, or are busy and have had
no tick for `SCHED_LATE_NS` (2 ms). Then an idle CPU is called, whose `try_steal` asks every
queue. That covers a thread placed on the deaf CPU, and one queued behind the thread that it
runs. While any CPU runs a thread, the re-poll of a sleeping one finds nothing that a tick does
not find sooner. [[spec-sched-deaf]]; `scheduler.a_deaf_peer_keeps_no_kick`,
`a_deaf_peers_thread_is_fetched`, `a_deaf_peers_backlog_is_fetched`,
`nobody_comes_for_a_deaf_peers_own`, `a_cpu_that_comes_is_seen_to`.

**When no idle CPU comes, a busy one takes the work** (S29-837). When every idle CPU was called
over `SCHED_CALL_NS` ago, `take_over` moves all of the late one's queue that is not pinned into
this CPU's own, one queue at each tick. It inserts before it clears `on_cpu`, for a thread that is
in no tree and on no CPU looks free to `thread_free`. It holds its own run-queue lock and only
tries the peer's, as `sched()` does. The looking CPU remembers nothing from one tick to the
next, so it does not matter how far apart its ticks are, nor what a look with a held lock missed.
Nothing is placed on a CPU that was called and has not come.
`scheduler.a_busy_cpu_takes_a_deaf_peers_thread`, `a_busy_cpu_takes_it_when_nobody_comes`,
`a_called_cpu_gets_nothing_more`; the numbers of looks, by the test's own clock:
`the_idle_are_told_before_a_queue_is_taken`, `a_second_late_queue_costs_one_look_more`,
`one_that_has_been_by_is_told_again`, `a_held_lock_costs_a_look_alone`, `a_pause_costs_no_look`,
`one_that_was_called_just_now_is_waited_for`.

Until S29-841 the looking CPU kept whom it had told, what it had seen and whom it had given
something, and `steal_from` took the mark away from a CPU whose queue it emptied. Each of three
reviews found a memory there that outlived what it was about.

**What waits for the host all the same:** the thread that a deaf CPU has as its current; what
is queued behind that, or on a CPU stopped between the end of its sleep and its look, while
no idle CPU hears; and what lies behind a lock that such a CPU holds.

**Its deadlines are served by whoever is awake** (S29-845). `note_late_peers` reads one word
of each other CPU's timer base, `earliest`, and where that is more than `SCHED_LATE_NS` (2 ms) past
`serve_late_peers` expires the base in that CPU's place. They run in `timerwait_tick`, at every tick and at the end of an
idle CPU's sleep, so it wakes nobody for itself. First it notes every late CPU
as called, dated back by those 2 ms so that it counts as staying away at once, and sends the
interrupt. One that somebody called since is dated back all the same (`note_called_before`): its timer
had called it before. With the notes behind the wakes a sleeper would be placed on that same idle CPU,
or on another that is as late. Then it wakes its own sleepers and theirs, and the interrupts go out
last, for the whole look counts as a lock held (`spin_preempt_inc`). The locks of the base and of the
Rendez are tried, never waited for, and neither is held over the `ready()` ([[sub-kernel-rendez]]).
From C8b (2026-11-03, one base for each CPU) until then a sleeper with every other CPU
computing was a hostage: its CPU served it 130 to 190 ms late, came, was the only idle one, and got
it back. `scheduler.a_long_past_deadline_is_anybodys`, `a_busy_cpu_serves_a_long_past_deadline`,
`an_idle_cpu_serves_a_long_past_deadline`, `a_called_idle_cpu_serves_a_long_past_deadline`, `no_sleeper_goes_to_a_cpu_that_is_late`.

A CPU that comes late itself gives away what it wakes. `came_late` is set at the head of
`timerwait_tick`, before anything is woken: by a deadline on its own base that is more than
`SCHED_LATE_NS` past, or, at the end of a sleep, by a call that old. The second is how it knows of a
deadline that another CPU has served meanwhile; without it, it took that sleeper back from the peer
that was just being woken for it (`scheduler.a_cpu_whose_deadline_was_served_came_late`).
Behind a sleep half of what it was to take is allowed on top, `SCHED_SLACK_NS` at most (`host_slack`), for
macOS ends the sleep of a virtual CPU late by up to that much although it runs it (S29-850;
`scheduler.a_long_sleep_may_end_later`, `timerbase.a_cpu_whose_timer_is_coarse_keeps_what_it_wakes`). For the
deadlines of others nothing is allowed, nor for one's own behind a sleep that was planned for such a timer
(`idle_sleep_plan`; see Performance).
`cpu_rests` is false during that look, so the woken thread goes to an idle peer. The flag ends with the
look: what this CPU is in time for it keeps, also 0.5 ms behind a late one
(`timerbase.a_cpu_that_came_late_keeps_what_it_wakes_in_time`). `late_at`, written behind the wakes,
stays: for `SCHED_CALL_NS` from then on `try_steal` passes over a peer that was called just now,
whatever further looks find. There is one at once: behind a sleep that its one-shot ended KVM still
delivers the timer's interrupt, 1 us after the look
(S29-849; `scheduler.a_look_in_time_keeps_when_a_cpu_came_late`). `try_steal` does
not ask for that one's mark: one that has come and not looked yet has none
(`scheduler.a_late_cpu_takes_nothing_back`). With more sleepers than idle peers the rest go to one
that was called just now, and only sleepers do (`t->sleep_timedout`), not what this CPU wakes
otherwise. Any other peer's backlog it takes (S29-836;
`scheduler.a_late_cpu_takes_a_busy_peers_backlog`). Both are needed. With the
first alone the CPU goes idle and steals the thread back before the peer has come, which
is what every kernel before did: a sleeper on a starved CPU stayed there and was late at
each wake. If the peer does not come, the park is a starved one and ends after 4 ms. Its call is
old by then, so the sleepers are taken back and no other is put there.
`timerbase.a_cpu_that_comes_late_gives_its_thread_away`.

**The plan comes before the first start** (2026-12-28). `smp_init` is called once, with
a PSCI or without one, and first asks of every CPU that is on in the device tree
whether it can be started: the numbers are 0 to N-1 with this CPU as 0, since a
CPU's slot is its number; each has a way to be started that we know; and one that
waits in a spin table has a word of its own, in our RAM, that is still zero. If any
answer is no, the boot stops and names the CPU and the reason. A CPU that has been
let go cannot be called back, so nothing is written before all have answered.

- **A word that two CPUs wait for lets both go**, and the second would take itself
  for the one that was meant. `waits_alone` counts the word over the whole tree, the
  CPUs that are off and this one included, for those wait there too.
- **A CPU without `enable-method` is PSCI's.** One with a method that nobody knows, no
  CPU at all, or more than `DTB_MAX_CPUS` stops the boot as well.

**The word of a spin table** is read by a CPU whose caches are off. So it is stored
through the direct map, cleaned to memory (`dc civac`, `dsb sy`), and then the event
is sent (`sev`). The other words of its line are firmware's, and go back as they were.
That CPU gets no argument from its loader: `secondary_spin_entry` takes the index from
MPIDR_EL1, which the plan has found to be the same thing. No emulator has caches, so
whether this suffices on a board is reasoned (Linux does the same), not seen.

**Secondary bring-up** (`kernel/smp.c`). PSCI `CPU_ON`, or the word, at the computed PA
of the `secondary_entry` trampoline; the trampoline flips `g_cpu_online`,
applies PAC keys, programs the MMU, and long-branches to `per_cpu_main`
at the high VA, the trampoline having installed VBAR there first (#214).
`per_cpu_main` verifies VBAR (`exception_vectors_verify` extincts unless it holds
the high-VA table; since 2026-10-27 it re-sets nothing), enables FP and EL0 counter
access, brings up per-PE debug and hardware identity, creates and parks
this CPU's idle in TPIDR_EL1, runs `sched_init`, brings up the per-CPU
GIC and attaches the IPI, then flips `g_cpu_alive` (release, for the waiter's
acquire) — the flag the boot
CPU actually waits on, because it is the one that proves PAC/MMU/VBAR all
worked.

Two gates keep secondaries out of the deterministic test phase: `#810`
defers each secondary's own timer arming until
`smp_enable_secondary_preemption`, and `sched_set_notify_enabled` keeps
wake-IPIs off. Before those flip, a secondary is parked in WFI and woken
only by an explicit IPI. (Without the timer gate, a secondary self-waking
on its own tick stole a test thread and surfaced as
`thread_free of RUNNING thread`.)

Production flips them in that order, the timer flag first. A secondary arms
its tick (`smp_secondary_arm_tick_once`) at whichever comes first: the top
of its idle loop, or the first IPI it takes after the flag. The IPI leg is
the one that matters. A parked secondary has no timer, so an IPI is its only
way out of WFI, and `gic_dispatch` runs the handler before
`preempt_check_irq` can dispatch what that IPI placed. A thread pushed onto
it, or stolen by it after a kick, therefore runs with the tick armed, bar
the few instructions before a thread the masked park dispatched first
unmasks (a masked region cannot be preempted either way). After the
broadcast every secondary is armed or holds an IPI that arms it. Before 2026-11-20 the arm was
at the loop top only and notifications went on first, so a thread pushed
onto a secondary between the two, or racing its first IPI, ran with no tick
until it blocked. Witness: `smp.push_onto_unarmed_secondary_arms_first`.

### Real silicon broke four things at once (#214, Pi 400 / KVM)

The first `-smp 4` boot on real hardware froze at bring-up. **Every
emulated substrate was structurally incapable of catching any of the
four defects**, which is the durable point: TCG and HVF had been green
on this path for months, and none of the four is a race — they are all
"the emulator was kinder than the architecture allows".

**Root cause: an UNKNOWN-reset register that QEMU happened to zero.**
`secondary_entry` never initialized `TPIDR_EL1`/`TPIDR_EL0`. Both are
architecturally UNKNOWN at PSCI entry — exactly as at cold boot, where
the boot path has zeroed them since P2-A. QEMU resets them to 0, so
`current_thread()` returned NULL and `spin_preempt_inc`'s `!t` guard
held **by accident**. KVM deliberately poisons UNKNOWN-reset sysregs
with `0x1de7ec7edbadc0de`, so the secondary's first `current_thread()`
dereference read through the poison and died (`ESR 0x96000004`, FAR =
the poison). The trampoline now zeroes `TPIDR_EL1`, `TPIDR_EL0` **and**
`TPIDRRO_EL0` — the third because the kernel never writes it and EL0
can always read it, so a boot leftover would be EL0-visible forever.

**The amplifier turned a fault into RAM corruption.** The poison fault's
own handler chain re-dereferenced the same poison (cons locks take
`spin_preempt_inc` too), so fault → extinction → print → fault
recursed. Each re-entry ran KERNEL_ENTRY on the same stack: **SP
arithmetic never faults**, so with a mapped SP every iteration landed a
288-byte frame and marched down past the kstack guard, scribbling
exception frames across physical RAM through the directmap until the L1
page tables themselves held `THRD`-magic frames. Two guards bound it —
a per-CPU synchronous-recursion depth counter in `exception.c`
([[sub-kernel-exception]]) and a per-CPU re-entrancy guard in
`extinction()`. The depth counter's subtlety is worth carrying: a
legitimate EL1h-sync handler CAN sleep (kernel-uaccess of a cold
demand-paged file page blocks in 9P), so the raw count is not bounded
under load. The audit's F1 fix is that **the scheduler clears the
counter at every context switch** — a switch proves forward progress,
while a genuine runaway is synchronous and IRQ-masked and never reaches
`sched()`. Reset-to-0 on unwind rather than decrement additionally stops
a migrated handler's exit from stranding a foreign increment.

**The bring-up timeout had never once fired, and rode a dead clock.**
`wait_for_flag` counted `g_ticks`, advanced only by cpu0's timer IRQ and
not guaranteed live in the `smp_init` context. Because secondaries had
always arrived first on every substrate, the loop had **never terminated
by timeout in its entire history** — so the first real failure froze
boot forever, silently. It now rides `timer_get_counter()` (CNTVCT_EL0,
always advances) with `SMP_BRINGUP_TIMEOUT_MS` = 1000. When it ends well, the CPU's byte in `g_cpu_online` is read
once by the mailbox protocol (2026-12-28): it was stored past the caches, one of which may still have the line from before,
and `/ctl` and the suite read it plainly afterwards. And `smp_init`
now **extincts on a partial bring-up** rather than continuing with
fewer CPUs: a partially-SMP boot is a lie waiting to be verified
around.

**The mailbox protocol** exists because the trampoline's MMU-off stores
are Device-nGnRnE writes straight to PoC, *not* coherent with the
primary's cacheable view — the caveat the old reference doc had
predicted for "bare-metal hardware" and deferred to Pi bring-up.
`g_cpu_online` is now a line-isolated mailbox (`SMP_MAILBOX_BYTES` = 64,
`_Static_assert`-pinned and `>= DTB_MAX_CPUS`): the primary writes it
once, `DC CIVAC`s the line before the first CPU_ON so no cached copy's
writeback can clobber a secondary's Device write, re-CIVACs before every
diagnostic read, and never writes the line again. `g_cpu_stage` gets
**one line per CPU** (`SMP_STAGE_NONE` … `SMP_STAGE_GIC`, 0–7) for the
same reason inverted: a cacheable store to a line another CPU is still
Device-writing would fill from a stale copy and clobber it on writeback.
The stage trace is what localized the root cause to the
`thread_init_per_cpu_idle` window **in a single boot**. `g_cpu_alive`
needs none of this — it is written with the MMU on and polled
coherently, which is exactly the online/alive distinction above earning
its keep a second time.

Cross-surface: the trampoline changes (TPIDR zeroing, VBAR_EL1 installed
before any C runs, `ic iallu` in `mmu_program_this_cpu` and its
frameless-leaf constraint now enforced by a post-link build gate) live in
`arch/arm64/start.S` — [[sub-kernel-boot-entry]]. `kernel/extinction.c`
has no dossier at all; only [[abi-boot-banner]] names it, so its
re-entrancy guard is recorded here and nowhere in a Mechanism section
(task #32).

## Data structures

| Symbol | Role |
|---|---|
| `g_cpu_online[]` | trampoline reached — the earliest signal |
| `g_cpu_alive[]` | `per_cpu_main` finished — the signal `smp_init` waits on |
| `g_secondary_boot_stacks[]` | 7 × (4 KiB guard + 16 KiB usable), page-aligned |
| `g_bootcpu_idle_stack` | the same shape, for cpu0's idle (#867) |
| `g_overflow_stacks[]` | 8 of the same shape: what a thread stack's overflow frame and the dump run on ([[sub-kernel-exception]]) |
| `g_pac_keys[8]` | derived once by the primary, applied by every CPU |
| `g_ipi_resched_count[]` | per-CPU IPI receive counter (observability) |
| `g_secondary_preempt_enabled` | the #810 production gate |
| `g_try_steal_rotate` | pull-side scan rotation |
| `g_idle_place_rotate` | push-side placement rotation |
| `g_wc_*` | work-conservation telemetry (park/starved/wake-source) |

## Concurrency

- **`spin_trylock` for every peer.** `try_steal` never blocks on a peer's
  lock; the tests' `sched_claim_for_test` *does* take the lock of the tree
  that holds its thread -- one at a time, so it cannot cycle. A claim that
  loses to a steal (`try_steal` sets `on_cpu` under the peer's lock) finds
  no tree and fails, and `thread_free` then refuses the thread (M87).
- **The RELEASE/ACQUIRE pair on `on_cpu`** is the only inter-CPU edge
  guarding context reuse. Set is RELAXED; clear is RELEASE; every waiter
  (`wake_rendez_waiter`'s spin, `thread_free`'s gate, `timer_base_expire`'s
  filter, the two run-tree asserts) ACQUIRE-loads.
- **The capacity publish** (#866-F3) uses `g_sched_hetero` as its
  release/acquire point: capacities are stored plain, then the flag is
  RELEASE-stored; `select_target_cpu` ACQUIRE-loads the flag *first* and
  only touches a capacity when it reads true. Dormant on uniform targets,
  correct the day a heterogeneous DTB activates it.
- **`per_cpu_main` asserts `cpu_idx == smp_cpu_idx_self()`** (RW-2 2A-F4).
  The PSCI context id names the slot the CPU initializes (behind a spin table it is
  the CPU's own number already); MPIDR.Aff0
  names the slot every *runtime* access resolves. On a sparse or
  cluster-MPIDR board they diverge, and the CPU then silently aliases
  another CPU's live `CpuSched` — whose single-slot handoffs would be
  written by two CPUs. A bounds check cannot detect aliasing; the
  equality check makes the dense-Aff0 assumption fail loud on the first
  board that breaks it. Since 2026-12-28 the plan refuses such a tree before anybody is
  started; this check is what is left for a tree that lies.

## Invariants enforced

- **[[inv-i21]]** — a Thread runs on at most one CPU, and its context is
  never written by two. The claim protocol, the pinned idle, and the
  `RUNNABLE && !on_cpu` asserts are its three enforcement points; the
  EL1h half is [[spec-sched-ctxsw]].
- **[[inv-i18]]** — IPIs from one CPU to another are processed in send
  order (modelled per-(src,dst) queues in [[spec-scheduler]]).
- **[[inv-i8]]** — the cross-CPU half of "eventually runs": stealing,
  push placement, the busy-side kick, and the backstop between them.
- The suite runs with `g_sched_notify_enabled` off, and puts it on for a step where a test asks for a
  kick. The three that bring work to a parked peer are each asked with the others out of the way:
  the placement's (`scheduler.notify_idle_peer_smoke`), that of a thread queued here
  (`scheduler.ready_here_kicks_an_idle_peer`) and the tick's (`scheduler.tick_kicks_an_idle_peer`).
  Two have no test: `sched_kick_thread`'s, which is counted where it is asked for
  (`sched_kick_watch_for_test`), and `tsleep_common`'s to CPU 0 for an earlier deadline. The tick and
  the backstop bound their loss, and the model has the rule. The broadcast of
  `smp_enable_secondary_preemption` only makes sooner what the first IPI does that a secondary
  takes: that arms its tick. A step that asks all
  CPUs to look (`smp_resched_others`: a job stop, a death, an exec's claim) is counted instead
  (`smp_resched_asked_for_test`).
- **[[inv-i9]]** — the idle arm-race: no work-arrival is lost between
  announcing idle and parking.
- **[[inv-i48]]** — thread reclamation. A user thread is freed by the
  resume half of its own last switch-out, after its context is saved and
  its `on_cpu` cleared, and by nothing else.

## Error paths

`smp_init` extincts rather than degrades: a plan that does not hold ends the boot
before the first start, and a CPU that PSCI refuses or that does not come up in its
second ends it after a line that says how far it got. There is no fallback to one CPU.

Inside `per_cpu_main` too every failure is an
extinction (invalid index, the MPIDR aliasing check, a failed
`gic_init_secondary`/`gic_attach`/`gic_enable_irq`, a NULL idle), because
a half-initialized CPU that reaches the idle loop is worse than no CPU.

## Performance

- Stealing is O(peers × band-prefix) under trylock, on the idle path
  only.
- `TICKLESS_IDLE_BACKSTOP_NS` is 4 ms (was 100 ms). The retune is an
  **HVF dev-loop knob, not a scheduler fix** — the measured wake path is
  push-complete (99.85% of tickless parks are IPI-woken, not
  backstop-woken), but resuming a *deep*-parked vCPU via SGI costs
  ~0.85 ms under HVF against ~7 µs hot, an emulation artifact. On bare
  metal an SGI to a WFI'd core is nanoseconds, so deep-park already gives
  both fast boot and ~0% idle there. The 4 ms re-poll keeps dev-loop
  vCPUs warm (HVF boot ~7 s vs ~17–35 s at 100 ms) at ~5% HVF idle.
- **4 ms is the shortest re-poll, not the only one** (S29-454;
  `idle_sleep_next_ns` over `struct idle_sleep`). A park that lasted until its
  re-poll doubles the next, up to 128 ms; a thread that ran here since halves
  it; a wake for nothing leaves it; over a peer's queued work it is 4 ms
  whatever the depth. An idle guest's re-polls go from about 9,250 to 1,140 in
  10 s on the Pi and from 6,450 to 900 on the Mac, with about as many IPIs as
  before and no longer start,
  so the re-poll had found nothing that nobody announced
  (docs/TICKLESS-IDLE.md 9.10). What an IPI to a vCPU that the host has stalled
  leaves lying is found by the tick of any CPU that runs, and is with a CPU that
  comes, or in the busy one's own queue, by as many ticks as there are CPUs.
- **A CPU learns whether its timer is coarse** (S29-851; `idle_sleep_ended`). A sleep of 2 ms or
  more that its one-shot ended over a quarter of itself late, or over 2 ms, says so, until eight of 0.5 ms or
  more have ended in time. While it holds, `idle_sleep_plan` ends the sleep early enough that half of it on top
  still meets the next deadline: two thirds of what is left, from 30 ms on 10 ms less, and all of it where two
  thirds would be below 0.5 ms. Without it the longer re-poll let single sleeps of 32 ms in a guest on macOS end
  8 ms late, where 4 ms had bounded that to 2. An exact timer costs nothing by it, and a host that was busy once
  up to four wakes at each deadline until the doubt ends (docs/TICKLESS-IDLE.md 9.13; `tickless.coarse_timer`,
  `tickless.a_doubt_ends`, `timerbase.a_cpu_learns_that_its_timer_is_coarse`).
- **A CPU's idle time counts a park that is under way.** `idle_clock` is one
  word for the sum and the start, so a reader on another CPU meets no moment
  between two; `sched_cpu_idle_ns` never tells less than it told before, for the
  end of a park is read off the clock a moment before the word says it.
- The work-conservation counters split total vs tickless deliberately: a
  starved *periodic* park ends at the next ≤1 ms tick and is the correct
  pre-tickless baseline, so only the *tickless* starved figures are a
  regression signal.

## Prosecution

- **The claim happens under the victim's lock.** Moving `on_cpu = true`
  outside the `peer->lock` hold in `try_steal` re-opens #801-F1
  directly.
- **`on_cpu == true` is never trusted for safety.** Any new reader that
  branches on true must wait for false instead.
- **The exited read precedes the `on_cpu` clear.** Moving the
  `THREAD_EXITING` test in `sched_resume_tail` after the RELEASE store lets
  two CPUs free one thread.
- **`idle_in_wfi` is maintained at BOTH sites.** The idle loop's explicit
  set and `sched()`'s `(next == cs->idle)` cover disjoint cases; dropping
  either re-opens a stale-idle advertisement.
- **The cross-CPU placement IPI must never become `idle_in_wfi`-gated.**
  A peer that places *onto* another CPU IPIs unconditionally; the flag is
  read only by `select_idle_target` and by the local-place notify. Gating
  the placement IPI on a bare-volatile flag a peer can read stale-FALSE
  reintroduces up-to-backstop placement latency — the exact class #363
  closed. The comment at the site forbids it in words for this reason.
- **An idle CPU covers its own timer base and no other.** Every other base
  has its own CPU ([[sub-kernel-rendez]]). A secondary marks `tick_armed`
  (`sched_mark_tick_armed`, inside `smp_secondary_arm_tick_once`, on either leg);
  until then its sleepers link on cpu0's base and kick cpu0, so no deadline
  sits on a base with no tick.
- **The park's ordering is fixed**: announce, then `sched()`, then the
  re-check loop, then arm, then WFI. Any reordering breaks either the
  register-then-observe or the #363 guard.
- **The wake restore must keep `timerwait_tick()` after `timer_arm_this_cpu()`.**
  Dropping it turns an expired deadline into a busy-spin.
- **The dense-Aff0 assertion stays.** It is the only thing standing
  between a cluster-MPIDR board and silent per-CPU slot aliasing.
- **Secondary quiescence during tests is a property, not a convenience.**
  Both gates (`g_secondary_preempt_enabled`, `g_sched_notify_enabled`)
  must flip after `test_run_all`, never before.

## Seams

- [[seam-hmp-push]] — `balance()` is pull-only; the misfit push the HMP
  shape exists for is deferred to real heterogeneous hardware.
- [[seam-affinity-mask]] — `thread_may_run_on` is consulted at both
  CPU-binding decisions and is unconditionally true.
- [[seam-tickless-bare-metal]] — the deep-park latency finding is owed a
  bare-metal confirmation.
- [[seam-sparse-mpidr]] — the dense-Aff0 assumption fails loud but is
  unimplemented.

## Caveats

- Only the frame of a thread stack's overflow leaves that thread's stack: every other
  exception frame is built on the interrupted thread's own kernel stack.
- A spurious IPI is harmless by design — the handler is a counter bump —
  which is what lets every `idle_in_wfi` read be a relaxed hint.
- The steal-invariant asserts in `pick_next` and `try_steal` are not
  paranoia: they exist because the alternative to failing loud is
  resuming a half-saved context, which presents as arbitrary corruption
  far from the cause.
- `THYLACINE_NO_TICKLESS` (a build flag) forces the old always-periodic
  idle. It exists so the redesign's numbers can be measured against the
  pre-tickless gold standard rather than against themselves.

## Provenance

Per-CPU dispatch, stealing and the handoff landed at P2-Cd/Ce/Cf
([[chg-2026-05-05-p2c-smp-dispatch]]); uniform EL1h at
[[chg-2026-05-15-el1h-uniform]]; the steal claim at
[[chg-2026-05-31-801-steal-claim]]. The redesign that retired the
off-tree boot idle is [[arc-deep-smp-review]]
([[chg-2026-06-05-863-smp-soundness-core]], audited [[adt-866-r1]]); the
per-CPU TOCTOU root fix is [[chg-2026-06-13-107-sched-toctou]]. Tickless
idle and the work-conservation response are [[arc-tickless-idle]]
([[chg-2026-06-21-ti-tickless-idle]],
[[chg-2026-06-22-ti4-work-conservation]]).

Absorbed `docs/reference/17-smp-bringup.md` and the SMP half of
`docs/reference/15-scheduler.md` at [[chg-2026-08-01-sched-sweep]]. Step 5
is [[chg-2026-10-22-thread-model-c1]].

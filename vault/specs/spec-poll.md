---
id: spec-poll
type: spec
title: "poll.tla"
models: [sub-kernel-poll]
pins: [inv-i9]
cfgs:
  - "poll.cfg -- clean: every invariant, HAS_TIMEOUT, one local fd beside one remote (22276 distinct states)"
  - "poll_notimeout.cfg -- poll(-1), the infinite wait; safety holds (6022)"
  - "poll_liveness.cfg -- Spec_Live: PollTerminates + StableReadyReturns + DeathTerminates + StopHonoured + CaughtTerminates (22276)"
  - "poll_liveness_notimeout.cfg -- Spec_Live, poll(-1): StableReadyReturns + DeathTerminates + StopHonoured + CaughtTerminates (6022)"
  - "poll_local.cfg -- Remote = {}: every fd local, the as-built configuration until NP-4 (29286)"
  - "poll_buggy_check_before_register.cfg -- sample-then-register: a readiness edge in the gap reaches no hook (NoMissedPoll counterexample)"
  - "poll_buggy_no_wake.cfg -- producer sets the flag but never signals the Rendez (NoMissedPoll counterexample)"
  - "poll_buggy_lazy_unregister.cfg -- poll returns still-listed (NoStaleHook counterexample)"
  - "poll_buggy_clear_after_sample.cfg -- the fresh hook's flag cleared AFTER its sample (NoMissedPoll counterexample)"
  - "poll_buggy_return_on_wake.cfg -- an empty re-sample returns 0 (NoSpuriousZero counterexample)"
  - "poll_buggy_no_loop_die_check.cfg -- death left to tsleep's die-check, which a set flag short-circuits (DeathTerminates counterexample; needs no bound disabled, since the point checks neither death nor stop)"
  - "poll_buggy_no_loop_stop_check.cfg -- a stop left to tsleep's detour (StopHonoured counterexample)"
  - "poll_buggy_verdict_before_settle.cfg -- a pass decides on a ready local fd without waiting for its snapshots; the socket beside it goes unreported (NoFalseNotReady counterexample)"
  - "poll_buggy_sweep_leaves_snapshot.cfg -- a death during the settle returns with a snapshot in flight (NoSnapshotOutlivesCall counterexample)"
  - "poll_buggy_no_loop_caught_check.cfg -- a caught note left to tsleep's arm, which a producer's noise keeps unreached (CaughtTerminates counterexample, poll(-1))"
  - "poll_buggy_caught_before_ready.cfg -- the verdict asks for the note before the readiness the pass found (EintrNotOverReady counterexample)"
  - "poll_buggy_deadline_before_caught.cfg -- a lapsed deadline returns 0 over a pending note (NoZeroOverCaught counterexample)"
  - "poll_armfail.cfg -- ARM_MAY_FAIL, one local fd beside two remote: any arm may fail; every invariant (461108)"
  - "poll_armfail_liveness.cfg -- ARM_MAY_FAIL, Spec_Live: the five liveness properties (26100)"
  - "poll_armfail_liveness_notimeout.cfg -- ARM_MAY_FAIL, Spec_Live, poll(-1) (6490)"
  - "poll_buggy_no_retry.cfg -- a park an arm failed to cover gets no retry timer (NoMissedPoll counterexample)"
  - "poll_buggy_retry_is_timeout.cfg -- the retry timer's expiry taken for the call's timeout returns 0 early (NoSpuriousZero counterexample)"
  - "poll_buggy_walk_drops_owed.cfg -- a batched walk loses an owed hook across a lock drop (NoMissedPoll counterexample)"
  - "poll_buggy_walk_stalls.cfg -- a started walk never reaches (StableReadyReturns counterexample, poll(-1))"
gate: "any change to the register/sample atomicity, the settle, the arm and its retry timer, a sample-only pass, the re-arm pass, the sweep, the loop's death/stop/caught-note checks, the verdict's order, or a producer wake site, or the walk's Walk/Reach split -- specs/check-poll.sh"
created: 2026-08-01
updated: 2026-10-28
---
## Abstraction

Two fds, one poller, flag-parameterized buggy variants. What neither
[[spec-scheduler]] (one Rendez) nor [[spec-tsleep]] (one deadline)
covers: ONE thread waiting on N readiness sources whose state lives
behind N DIFFERENT locks, with the `poll_waiter` flag as the
cross-lock handoff.

## What it pins

- **NoMissedPoll** — [[inv-i9]] across N fds: never asleep while a
  registered fd is ready. The register-then-observe order
  (`dev->poll` installs + samples in one locked step) is the
  mechanism under proof.
- **NoStaleHook** — a returned poll holds no hook; the hooks are
  stack memory, so a leftover is a dangling pointer the next
  readiness walk dereferences. In the impl this is the sweep — which
  must run on EVERY exit, including the `TSLEEP_INTR` death arm.
- **NoSpuriousZero** + **PollTerminates** + **StableReadyReturns**
  (2026-09-21, the re-arm): readiness is a LEVEL (`MakeReady` /
  `Retract`), a flag is a HINT (`OtherEvent` walks a list for an event
  the poller did not ask about), `seen` separates the sample from the
  flag. poll returns 0 only at its deadline; the loop's own deadline
  test bounds a producer that never stops walking; an fd that stays
  ready ends any poll.
- **DeathTerminates** + **StopHonoured** (audit round 4): `TSleepCommit`
  keeps tsleep's real order — cond, deadline, stop detour, die-check —
  because that order is the bug: a set flag short-circuits both checks,
  so the pass (`Rearm` → `LoopCheck` → `Resample`) makes them itself,
  unhooked (`ParkedLoopHoldsNoHook`). One stop per behavior: unbounded
  stop/continue can hold even a dying thread in tsleep's detour, a race
  [[spec-debug-stop]] owns.
- **IrqLatencyBounded is GONE (ARCH 8.12)**, with the preemption point it was
  about. It said the poller reaches a real sleep or its point again and again,
  and that between them the syscall was IRQ-masked. Syscall bodies now run
  interrupts-on throughout, so there is no masked span for this module to
  bound; the CPU-level obligation -- whose it always was (round-7 F2) -- is
  [[spec-syscall-irqs]]'s `CpuGetsItsInterrupts`.
- The pass RE-REGISTERS (`Rearm` takes every hook off; `Resample` is the
  first scan's install-and-sample again). Why that matters is not
  visible here — one list per fd — and is pinned by [[spec-cons-poll]],
  where the Dev chooses its list by state.
- **NoFalseNotReady** + **NoSnapshotOutlivesCall** (2026-09-28, #98;
  [[dec-2026-09-28-poll-sample-arm-split]]): REMOTE fds (`Remote`) are sampled
  by a snapshot their server answers at once, so every pass SETTLES before it
  decides, and they are hooked only by `Arm`, just before the park, where the
  server's level-on-arrival evaluation is a register-then-observe. A pass that
  returns whatever it finds (timeout 0, the TIMEDOUT pass, a wake past the
  deadline) hooks nothing. Every fd a returned poll reports not ready was not
  ready at some instant of the pass that decided, and no call returns with a
  snapshot in flight -- its answer would complete into the per-call batch the
  return releases. The server's side is [[spec-net-poll]]'s.
- **The retry timer** (NP-4a, 2026-09-28): under `ARM_MAY_FAIL` any arm may
  fail to be sent (no free tag, a full send ring, no memory). A park that any
  arm failed to cover is bounded by the retry timer -- `NoMissedPoll` forbids
  sleeping on a ready fd the park does not cover without it (`no_retry`) --
  and the timer's expiry, `RetryWake`, is a wake with no flag and never the
  call's timeout: the clock decides the deadline (`retry_is_timeout`, a
  `NoSpuriousZero` counterexample).
- **EintrNotOverReady** + **NoZeroOverCaught** + **CaughtTerminates**
  (2026-10-05, [[chg-2026-10-05-signal7-list]]; ARCH 8.8.3): a Linux
  `ppoll`/`pselect6` ends for a caught note. `NotePost` arms `caught` once and
  wakes a sleeping poller as `Die` does; `TSleepCommit` takes its caught branch
  LAST, after the die-check, as tsleep does; each verdict asks for the note
  itself (`CaughtNow`) in Linux `do_poll`'s order -- readiness the pass found,
  then the note (`Eintr`, which unhooks like every exit), then the deadline.
  EINTR never hides readiness the pass saw; the call never returns 0 with a
  note pending; and a note ends the call however a producer's noise keeps
  the park's own arm from running. Distinct states roughly doubled on every clean cfg
  with the one boolean; the three new buggy cfgs each violate the property
  they name.

- **The walk is a later step than the mutation** (2026-10-28,
  [[dec-2026-10-27-poll-walk-span]]): `Walk(f)` records that a walk OWES this
  poller's listed hook a reach (`owed`); `Reach(f)` sets the flag and wakes,
  under weak fairness. NoMissedPoll and HookedReadyIsFlagged accept an owed
  hook; **OwedIsListed** holds; the re-arm's unhook clears what walks owed (a
  re-listed hook samples afresh). The batching itself -- bookmarks, resumes,
  who a walk reaches -- is [[spec-poll-walk]]'s; walks owed past a lock are
  [[spec-poll-owed]]'s and [[spec-poll-defer]]'s. The re-pinned distinct-state
  counts above are the lease-A run's (2026-10-27).

## What it cannot see

The hook-lifetime UAF class ([[fnd-rw2-2cf1]]) is BELOW the model:
the spec has no object lifetimes, so a sibling thread freeing the
polled object mid-sleep is inexpressible. The retain discipline is
prose + audit territory, not a green-run guarantee — the same
blindness class [[spec-sched-tickless]] has for #363.

## Binding

`specs/SPEC-TO-CODE.md::poll.tla`: Register ↔ the first scan +
`dev->poll`; TSleepCommit ↔ the flag check + tsleep; Rearm ↔
`poll_sweep` at the end of a pass; LoopCheck / ParkDeath / StopResume ↔ the loop's
`thread_die_pending` + `proc_stop_sleeper_park`; Resample ↔ the
re-registering scan (round 5's SpinLapse / BackoffCommit / BackoffTimeout, and
then ARCH 8.12's Point / PointDone, are all GONE with the code they named);
MakeReady ↔ the producer's
mutation + its wake call (`poll_waiter_list_wake`, `proc_wake_or_owe`,
`poll_wake_deferred`); Walk ↔ the walk's start; Reach ↔ the batch that reaches
the hook; the timeout
composes with [[spec-tsleep]]; SnapshotAnswer / Arm / SettleDeath / RetryWake
are filled at NP-4, when the split lands. NotePost ↔ `notes_post` +
`proc_caught_note_wake`; TSleepCommit's caught branch ↔ `tsleep_common`'s
caught arm through `tsleep_noteintr`; CaughtNow / Eintr ↔ the verdict's
`thread_caught_note_unwinds` between `ready_count > 0` and `poll_expired`, and
`sys_poll_sleep_for`'s check after a lapsed or zero timeout. `specs/check-poll.sh` asserts every
cfg's verdict (each buggy cfg's NAMED property, with the counterexample's
actions printed).

## The CPU half moved, twice

Round 7 F2 established that this module cannot carry the CPU-level claim: it
has ONE poller, so `[]<>(pc \in RealSleep)` implies its property by set
inclusion, and a behaviour in which the poller sleeps for ever and never
reaches the point satisfies it -- round-6 S1's exact shape. The obligation went
to `poll_cpu.tla`, which modelled K pollers on one CPU.

**Both are now gone.** `poll_cpu`'s stated premise was the MASKED syscall body,
so ARCH 8.12 made it VACUOUS rather than wrong, and it was deleted with the
point. The obligation lives in [[spec-syscall-irqs]] as `CpuGetsItsInterrupts`
(`[]<>(~masked)` -- the same sentence about the same CPU), whose
`syscall_irqs_buggy_masked_body` cfg reproduces the old defect under noise.

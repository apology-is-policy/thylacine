---
id: spec-poll-due
type: spec
title: "poll_due.tla"
models: [sub-kernel-poll]
pins: [inv-i9]
cfgs:
  - "poll_due.cfg -- clean: two objects, a deadline; NoMissedDue + DeadlineKept + NoSpuriousZero + ParkIsAhead (166168 distinct states)"
  - "poll_due_notimeout.cfg -- clean: poll(-1) (208609)"
  - "poll_due_liveness.cfg -- TimedReturns + DueReturns, the clock and the poller weakly fair (166168)"
  - "poll_due_liveness_notimeout.cfg -- DueReturns for poll(-1) (208609)"
  - "poll_due_clock_wakes.cfg -- red on purpose: a park the clock ends can end the call ready (ClockNeverHelps fails)"
  - "poll_due_buggy_ignored.cfg -- the park is bounded by the deadline alone (NoMissedDue counterexample)"
  - "poll_due_buggy_ignored_live.cfg -- the same as progress (DueReturns counterexample)"
  - "poll_due_buggy_is_timeout.cfg -- the end of the park taken for the call's timeout (NoSpuriousZero counterexample)"
  - "poll_due_buggy_no_walk_earlier.cfg -- a time moves earlier and nobody walks (NoMissedDue counterexample)"
  - "poll_due_buggy_replaces.cfg -- a due time replaces the deadline (DeadlineKept counterexample)"
  - "poll_due_buggy_last.cfg -- the last time named bounds the park, not the first (NoMissedDue counterexample)"
  - "poll_due_buggy_kept.cfg -- a due time outlives its pass (ParkIsAhead counterexample)"
gate: "any change to poll_waiter_due, struct poll_park or the park's bound, and any new object whose readiness falls due -- specs/check-poll.sh"
created: 2026-12-25
updated: 2026-12-26
---
## Abstraction

One poll call, two objects and a clock ([[dec-2026-12-25-pollable-waits]]). An object holds
the time at which it is ready, or none; an event is a time that is already now. The clock may
move between any two steps of the poller.

## What it pins

- **NoMissedDue** -- a poller asleep while an object is ready has a flag set or a park that
  has ended.
- **DeadlineKept** -- a due time never carries the park past the call's deadline.
- **NoSpuriousZero** -- the end of a park is a wake: 0 comes only at the deadline.
- **ParkIsAhead** -- each time that bounds a park was ahead when this pass looked. One kept from
  an earlier pass would end every later park at once.

## The contract it leaves to the object

Name a time only while it is ahead and the object is not ready. Walk the hook list when the time
moves earlier. A later time, or none, owes no walk.

## What it cannot see

The hook's lifetime, lost walks, death, stop, notes and remote fds ([[spec-poll]]), and the wrap
of the clock.

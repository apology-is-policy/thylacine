---
id: spec-pressure
type: spec
title: "pressure.tla"
models: [sub-kernel-accounts]
pins: [inv-i9]
cfgs:
  - "pressure.cfg -- clean: two chargers, five moves, two looks by another; TypeOk + NothingMissed + Rested (not run yet)"
  - "pressure_reached.cfg -- red on purpose: everything comes to rest at WARNING (Reached fails)"
  - "pressure_one_look_buggy.cfg -- no second look at the count once the thresholds are up (NothingMissed counterexample)"
  - "pressure_clears_late_buggy.cfg -- the teller clears after its walk (NothingMissed counterexample)"
  - "pressure_looks_first_buggy.cfg -- the poller looks before it is on the list (NothingMissed counterexample)"
  - "pressure_quiet_judge_buggy.cfg -- a judgement that finds a change tells nobody (NothingMissed counterexample)"
  - "pressure_blind_clear_buggy.cfg -- a crossing takes down a threshold that is not the one it crossed (NothingMissed counterexample)"
gate: "any change to how a level is judged or told, to the order of the count and the thresholds, or to the teller -- specs/check-pressure.sh"
created: 2026-12-25
updated: 2026-12-25
---
## Abstraction

One limit with two levels, a count that charges and refunds move with no lock, two judges that take the lock (a poller
and a program that only asks), and the teller with its two flags.

## What it pins

- **NothingMissed** -- when nothing runs and the poller sleeps, the level is the one that the count gives, and the poller
  has read the generation that stands.
- **Rested** -- the teller does not sleep on something that it was told.

## What it cannot see

A weaker memory order than sequential consistency, CRITICAL, a chain of accounts, limits and reservations that
change, refusals, and the wake of the poll itself ([[spec-poll]]). The kernel tests `pressure.*` have those.

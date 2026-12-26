---
id: spec-pressure
type: spec
title: "pressure.tla"
models: [sub-kernel-accounts]
pins: [inv-i9]
cfgs:
  - "pressure.cfg -- clean: two chargers, four moves, below CRITICAL; TypeOk + NothingMissed + Rested (3393219 distinct states)"
  - "pressure_beside.cfg -- clean: two chargers, two moves with a refusal, a look by another; the same three (2154388)"
  - "pressure_levels.cfg -- clean: one charger, three moves with a refusal, all three levels, a look by another; the same three (3798612)"
  - "pressure_reached.cfg -- red on purpose: everything comes to rest at CRITICAL after a refusal (Reached fails)"
  - "pressure_one_look_buggy.cfg -- no second look at the count once the thresholds are up (NothingMissed counterexample)"
  - "pressure_clears_late_buggy.cfg -- the teller clears after its walk (NothingMissed counterexample)"
  - "pressure_looks_first_buggy.cfg -- the poller looks before it is on the list (NothingMissed counterexample)"
  - "pressure_quiet_judge_buggy.cfg -- a judgement that finds a change tells nobody (NothingMissed counterexample)"
  - "pressure_blind_clear_buggy.cfg -- a crossing takes down a threshold that is not the one it crossed (NothingMissed counterexample)"
  - "pressure_tells_first_buggy.cfg -- a refusal is told before it is counted (NothingMissed counterexample)"
  - "pressure_no_due_buggy.cfg -- a poll that is too early for news names no time (NothingMissed counterexample)"
gate: "any change to how a level is judged or told, to the order of the count and the thresholds, or to the teller -- specs/check-pressure.sh"
created: 2026-12-25
updated: 2026-12-26
---
## Abstraction

One limit with its three levels, a count that charges and refunds move with no lock and by any amount, refusals that are
counted with no lock, two judges that take the lock (a poller and a program that only asks), a poll that ends by the
clock, and the teller with its two flags. The generation of the last look and the sum of what it read are one number
here, because one account reads one level.

## What it pins

- **NothingMissed** -- when nothing runs and the poller sleeps, the level is the one that the count gives, and the poller
  has read the generation that stands.
- **Rested** -- the teller does not sleep on something that it was told.

## What it cannot see

A weaker memory order than sequential consistency, a chain of accounts, limits and reservations that change, how a
look tells one set of levels from another, and the wake of the poll itself ([[spec-poll]]; its end by the clock
is [[spec-poll-due]]'s). The kernel tests `pressure.*` have those but the first.

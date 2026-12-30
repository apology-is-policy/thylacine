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
  - "pressure_spare.cfg -- clean: two who move either half of the pool's word, three moves, a cache's pages, a look by another; the same three (@@SPARE@@)"
  - "pressure_reached.cfg -- red on purpose: everything comes to rest at CRITICAL after a refusal (Reached fails)"
  - "pressure_one_look_buggy.cfg -- no second look at the count once the thresholds are up (NothingMissed counterexample)"
  - "pressure_clears_late_buggy.cfg -- the teller clears after its walk (NothingMissed counterexample)"
  - "pressure_looks_first_buggy.cfg -- the poller looks before it is on the list (NothingMissed counterexample)"
  - "pressure_quiet_judge_buggy.cfg -- a judgement that finds a change tells nobody (NothingMissed counterexample)"
  - "pressure_blind_clear_buggy.cfg -- a crossing takes down a threshold that is not the one it crossed (NothingMissed counterexample)"
  - "pressure_tells_first_buggy.cfg -- a refusal is told before it is counted (NothingMissed counterexample)"
  - "pressure_no_due_buggy.cfg -- a poll that is too early for news names no time (NothingMissed counterexample)"
  - "pressure_spare_quiet_buggy.cfg -- pages become spare, or are taken again, and nobody looks (NothingMissed counterexample)"
  - "pressure_reads_first_buggy.cfg -- whoever moves the word goes by what was read before the step (NothingMissed counterexample)"
gate: "any change to how a level is judged or told, to the order of the count and the thresholds, or to the teller -- specs/check-pressure.sh"
created: 2026-12-25
updated: 2026-12-30
---
## Abstraction

One limit with its three levels, a count that charges and refunds move with no lock and by any amount, refusals that are
counted with no lock, two judges that take the lock (a poller and a program that only asks), a poll that ends by the
clock, and the teller with its two flags. The generation of the last look and the sum of what it read are one number
here, because one account reads one level.

The pool's level goes by two counts, the charged pages and those that caches give back ([[sub-kernel-mm-phys]]), which are the
halves of one word. An image's pages change sides with a step of the one half, and a cache's page comes and goes in both
at once. Where `SPARES` is 0 there is one count, as for an account. What the word itself says is [[spec-pool-counts]]'s.
Until 2026-12-30 they were two words; the three configurations with one count have the same number of states before and after.

## What it pins

- **NothingMissed** -- when nothing runs and the poller sleeps, the level is the one that the count gives, and the poller
  has read the generation that stands.
- **Rested** -- the teller does not sleep on something that it was told.

## What it caught of its own

Two of the three mistakes of the second count showed nothing at first (2026-12-28). `reads_first` read and moved in one step, which
is the right algorithm, and TLC said so: the whole space, and no counterexample. `quiet_last`, which went with the second word,
stopped on a count below zero, a fault of the model. And with WARN at 3 of 3 pages neither could have been missed. So a red configuration counts only when it is red by
the invariant that it names, which `specs/check-pressure.sh` asks.

## What it cannot see

A weaker memory order than sequential consistency, a chain of accounts, limits and reservations that change, how a
look tells one set of levels from another, and the wake of the poll itself ([[spec-poll]]; its end by the clock
is [[spec-poll-due]]'s). The kernel tests `pressure.*` have those but the first.

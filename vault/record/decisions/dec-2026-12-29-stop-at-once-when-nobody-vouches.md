---
id: dec-2026-12-29-stop-at-once-when-nobody-vouches
type: dec
title: "When nobody vouches for the card's slot any more, the card is let go at once, a pool that is written too"
date: 2026-12-29
status: standing
decided-by: user-vote
affects:
  - sub-board-owner
  - sub-cardfs
  - sub-warden
created: 2026-12-29
---
## Fork

The program that asks the firmware about the uConsole's card slot may end, or get no answer, while people's files on that card are written. A comparison is void then and
is done again. A pool has open work behind it.

## Options

Stop the card's server at once, in every case; save first when the program is only silent, and stop then; say so and go on until somebody switches off.

## The call

The operator, 2026-12-29 (vote 46), as recommended: at once, in every case. The machine says so and wants a restart, and false alarms are made rare: the firmware gets three
seconds for an answer.

## Rationale

A slot that is wrong and one that nobody can ask look the same from outside, for the program can die before it says which it was. Nothing is written to a slot
that nobody vouches for. What was written more than about six seconds before is on the card already, by the save by the clock.

## Consequences

An unsaved text in an open program is lost. BOARD-STORAGE-DESIGN 12 has what comes before the first pool on the unit: the three seconds, a line for each answer
that is slower than any before, and a sentence that reaches the person and not the log alone. A last save can come later and falls back to this rule.

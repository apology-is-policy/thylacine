---
id: dec-2026-12-31-a-write-without-a-pool-first
type: dec
title: "The first start of the uConsole that writes to a card writes listed places from RAM, and no pool"
date: 2026-12-31
status: standing
decided-by: user-vote
affects:
  - sub-board-owner
  - sub-cardfs
  - sub-warden
created: 2026-12-31
---
## Fork

The reading start is through and right. The design had a pool on a card that may be lost as the next one. On the unit nobody can type yet and nothing switches it off in order.

## Options

A program that starts from RAM, writes known bytes to listed places and reads them back, with the whole card compared at the Mac before and after; the whole system at once; no
writing start for now.

## The call

The operator, 2026-12-31 (vote 65), as recommended: the program first. It is a yes to build it and to rehearse it. The preparation of the card and the start on the unit are
questions of their own.

## Rationale

A pool would tell late and in its own words that a sector went to the wrong place, and it would write to places that nobody has listed. With a list each byte that may change is
known before the start.

## Consequences

BOARD-STORAGE-DESIGN 13 has the course, what each outcome means and what it does not show. A pool on a card that may be lost comes behind it, and the cuts of the power behind that.

---
id: dec-2026-12-28-who-vouches-for-the-slot
type: dec
title: "A program of its own asks the firmware for the slot's voltage and clock, and the card's driver lives no longer than it"
date: 2026-12-28
status: standing
decided-by: user-vote
affects:
  - sub-cardfs
  - sub-warden
created: 2026-12-28
---
## Fork

The driver of the uConsole's SD slot has to know that the signals are at 3.3 V and how fast the controller's input clock is. Neither can
be read from the controller. The firmware knows both, behind a mailbox that no other driver may share.

## Options

A small program that asks the firmware and has to live while the card is used; both facts as fixed numbers in the image; no card at all at the
first start of the unit.

## The call

The operator, 2026-12-28 (vote 44), as recommended: the program. It takes 3.3 V alone and a clock between 71 and 140 MHz (the unit gave 100). When it ends
the card's driver is stopped, and neither comes back before the next boot. The first start with a card reads only, from a system in RAM, on
a card that may be lost.

## Rationale

A number in the image is right until a firmware sets something else, and then the card gets wrong signals in silence. A program that asks can refuse.

## Consequences

One more process has to live for the machine's disks. A sample still proves nothing about the time between two samples: the reason for
the clock's bounds is open (BOARD-STORAGE-DESIGN 11), and the unit's own Linux has to be asked for it before the first start with a card.

---
id: dec-2026-12-30-the-kernel-draws-its-log
type: dec
title: "On a board, the kernel draws its log on a monitor, when the card asks for it"
date: 2026-12-30
status: standing
decided-by: user-vote
affects:
  - sub-kernel-uart
created: 2026-12-30
---
## Fork

The first start on the uConsole has to be seen, and no wire of its console reaches the outside. The firmware shows a picture on HDMI before any code of ours runs. Who draws the text there, when, and what happens if the firmware does not
answer?

## Options

The kernel, or a program. Only when the card's boot settings ask for it, or whenever a monitor is there. Behind a question that nobody answered: go on without the card, or end the start where the monitor may show memory of ours; or always
go on.

## The call

The operator, 2026-12-30 (votes 55, 56 and 57), each as recommended by Leda and Astra: the kernel draws; only with `thylacine.log-screen=firmware` in the card's `cmdline.txt`; a lost question that changes nothing costs that start the card,
and a lost question for the picture, or a refused one that was not surely given back, ends the start.

## Rationale

A first start fails before a program runs, or by ending them all. What programs print should not appear on a wall because a cable was plugged in. And a picture that nobody can vouch for may be memory with secrets in it.

## Consequences

In such a start the unit's own panel stays dark, for the kernel holds the display hardware until the machine is reset. Nothing on that screen may be believed when it asks for a secret. The design is BOARD-SCREEN-DESIGN; nothing of it is built
at this date.

---
id: dec-2026-12-26-end-of-input
type: dec
title: "Ctrl-D ends the input of a line mode, a script's commands get its input, and a terminal is taken from a named group"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-kernel-cons
  - sub-kernel-pts
  - sub-ptyfs
  - sub-utopia-eval
created: 2026-12-26
---
## Fork

Three questions about a program's input. Ctrl-D did nothing on a terminal or on the console, so nobody could end the input of a
program that reads to its end (S29-490). The commands of a ut script read from nothing, though the script itself was given an
input (S29-528). And a shell that hands the terminal over could take it from a job that had just come to the front (S29-502).

## Options

1. Ctrl-D is the end of input in line mode, and a key for a program that reads keys. Or it stays a key everywhere.
2. A script passes its input on to the commands in front; those started with `&` get an empty one. Or it keeps it.
3. The terminal's command gets one more form, which names the group that must be in front, and says so when another is. Or the
   shell asks and then takes, and the moment between the two stays open.

## The call

The operator, 2026-12-26, three answers, each as recommended: yes to the first form of each.

Decided within it:

- A Ctrl-D belongs to the one line mode it was typed in. What nobody has read when that mode ends does not end the input of the
  program after it, whether it waited in the ring, behind it, or in the writer's hand.
- The group expected in front is the high half of `SYS_TTY_SET_FG`'s argument, and 0 is the old form. The refusal is `-EBUSY`.

## Prior art

POSIX (VEOF in canonical mode). rc and sh give a script's input to its commands, and POSIX gives a background command an
empty one when there is no job control. Its `tcsetpgrp` seats whatever it is told, so it has the third gap too.

The contract is `docs/PTY-DESIGN.md` 5 and `docs/UTOPIA-SHELL-DESIGN.md` 10.5.

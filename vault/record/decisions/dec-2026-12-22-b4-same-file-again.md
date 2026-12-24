---
id: dec-2026-12-22-b4-same-file-again
type: dec
title: "Only a directory is a starting point for an open, a pipe that finds no memory says so, and a confined process does not control its terminal"
date: 2026-12-22
status: standing
decided-by: user-vote
affects: []
created: 2026-12-22
---
## Fork

Audit round 3 of B-4 found that a child without a root could open a file it was given for reading
again, for writing: `SYS_OPEN(file, "/", OWRITE)`. The path has no component, so the lookup ends
on the starting file itself, and the new handle has the rights of the new open. The same round
found that `SYS_PIPE` answers -1 when the user pool is full, and that a child which inherited
the terminal can take the foreground from the shell.

## Research

- Every real name, `.` and `..` already answer `ENOTDIR` from a file (`stalk`). Only a path made of
  slashes did not. Linux's `openat` answers `ENOTDIR` for such a descriptor too.
- Nobody uses it: programs, ports and tests that open a bare `/` do so from the root, and Pouch and
  the Go fork pass no other starting point.
- `SYS_WALK_OPEN` refuses an empty name and a file to walk from, and `SYS_CHROOT` refuses a file.
  `SYS_MOUNT` takes a file as its source, for the read right.
- `SYS_HYPHA` and `SYS_WATERHOLE` answer `ENOMEM` for the same shortage. Linux's `pipe2` answers
  `ENFILE`. Pouch turned every failure of `SYS_PIPE` into `EMFILE`.
- The audit also proposed that `SYS_WEFT_MAP` ask for the write right, because its mapping can be
  written. libtapestry, SDL, Mesa, Lictor and two probes open that file for reading and write through
  the mapping: it would have stopped every graphical program. It was not put to the vote.

## Options

For the starting point: refuse it to every program, or to confined ones only. For the pipe:
`ENOMEM`, or keep -1. For the terminal: refuse the three calls to a confined process, or tell
parents not to hand one over.

## The call

The operator, 2026-12-22, round 8, each as recommended (votes 21 to 23):

21. `SYS_OPEN` and `SYS_OPEN_CREATE` answer `ENOTDIR` for a starting handle that is not a directory,
    to every program.
22. `SYS_PIPE` answers `ENOMEM` when there is no memory for the pipe. A full table stays `EMFILE`.
    Pouch passes `EMFILE` on and answers `ENFILE` for the other.
23. `SYS_TTY_ACQUIRE`, `SYS_TTY_SET_FG` and `SYS_TTY_CONT` answer `EACCES` in a confined process.

## Rationale

The first keeps a promise the design had already made for confined processes, with one rule for
everybody. Two refusals follow from that promise alone, for confined processes only: a file is no
source for `SYS_MOUNT`, and `SYS_WEFT_MAP` asks for the write right. The third can be loosened later;
the other direction would break programs.

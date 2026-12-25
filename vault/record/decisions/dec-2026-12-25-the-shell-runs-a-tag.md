---
id: dec-2026-12-25-the-shell-runs-a-tag
type: dec
title: "The program that a pane's tag names is run by the shell, which gives it its terminal"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

A pane's tag is its tile's command line. The terminal's host started that program itself, on the
slave of its pseudo-terminal, and what a program has at a prompt comes from `ut` alone: the session
that claims the terminal, the line mode by the program's name, and `/tmp` in the user's home. Seen on
a guest with `nora` and `cat` as tags: the editor's keys did not come one by one, it did not follow
its tile's size, `^C` ended nothing, and the editor was still there after its tile had closed.

## Options

1. **(A)** The shell runs the tag: `ut --home H --run WORD...`, one program, its words never read as
   the shell's language.
2. **(B)** A small starter program makes the session and claims the terminal, then becomes the
   program. The line mode stays unsolved unless it has a second copy of the shell's list.
3. **(C)** Fields in the kernel's spawn call for the session and the terminal. An interface of the
   kernel's, with the same gap for the line mode.

## The call

The operator, 2026-12-25: (A), as recommended (vote M136). `^Z` leaves a prompt in that pane, and the
pane closes when the program ends.

## Rationale

It is Plan 9's way: rio's `window cmd` starts `rc -c cmd`. The list of what a program needs from its
terminal has one owner, and a pane's program can miss nothing that a typed one has. It costs one `ut`
for each such pane. A program that is stopped leaves a shell, since a pane with a stopped program and
no prompt could only be closed.

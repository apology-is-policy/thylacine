---
id: dec-2026-12-25-the-log-off-the-screen
type: dec
title: "What services say about themselves goes to the serial log when the screen has the console"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

`SYS_PUTS` is how a program says something about itself without a descriptor. Until #76 those lines were on
the serial line only, by an oversight, and were then brought to the renderer too. In the Mac app they came up
between a person's words: at the first start five lines of the compositor and aurora followed `name: `, and one
of them tore the name that was being typed.

## Options

1. **(A)** With `thylacine.display=gpu` the lines go to the serial line, which is a log there, and not to the
   screen. What a program writes to its console descriptors stays on the screen.
2. **(B)** Everything stays on both media, and joey waits with its questions until the renderer is up. The
   lines that come later still tear.
3. **(C)** The services say less. The lines are what a failure is found by.

## The call

The operator, 2026-12-25: (A), as recommended (vote M134).

## Rationale

(A) gives each kind of text one place. The renderer asks for it by a consctl verb, as it asks for the
silence of the serial line, so the kernel needs no command line and every other posture is as it was. The
recovery phrase, which is written to a descriptor, stays off the serial line as before.

Two kinds of line had been read on the screen by a person who had to act on them, and are not lost. A
failed login, a disk that does not answer and a text session in place of a graphical one are now said on the
console by login and joey, with the cause in the log. The steps of a shutdown come from a driver that has no
console descriptor and is to have none. The kernel shows what it says on both media, and knows it by its open
of `/ctl/power`. A rule by time, everything of the log on the screen once the sessions are being closed, was
built first and given up: the shutdown's first line came before that moment, and what ended with the sessions
wrote its last lines between the driver's.

DISPLAY-MODES.md 3.5 has the design.

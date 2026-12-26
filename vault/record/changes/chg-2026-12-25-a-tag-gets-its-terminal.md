---
id: chg-2026-12-25-a-tag-gets-its-terminal
type: chg
title: "A program that a pane's tag names has what a program has at a prompt, and a closed pane ends its terminal at once"
date: 2026-12-25
arc: arc-mac-runner
commits: ["6dc12530f", "4e01a6589"]
touched:
  - sub-libhalcyon
  - sub-halcyond
  - sub-kaua-term
  - sub-utopia-eval
  - sub-utopia-interactive
  - sub-mechanism-drivers
established:
  - dec-2026-12-25-the-shell-runs-a-tag
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
A tag's program was started by its terminal's host, with no session, no foreground group and the line mode of a shell. The shell runs it now (`ut --run`, [[sub-utopia-interactive]]), and the hosts ask one pure function what to start ([[sub-libhalcyon]]). A pane that is closed ends its terminal as soon as the shell is reaped ([[sub-kaua-term]]).

Two reviews, both by the author's own model family. The first (3 P2, 4 P3 on this part): two scenarios waited for a spawn line that is not printed any more; the scenario of the change waited for an end that nobody brought about; and every pane with a tag was called `ut`. The second, of the answers (1 P2, 2 P3): a third scenario took the terminal's new end for the failure, and four took the tour's spawn line for a new shell's.

`tag-tile` passes with the new programs. With the `kaua-term` of before it is red at the closed pane and nowhere else. `ls-gfx-session`, `ls-halcyon-session-instrument` and `ls-halcyon-manual` pass with them too, and with a `halcyond` that puts the shell's name in the header `ls-halcyon-session-instrument` is red at the tour's pane. 16 planted faults of the parts that run on the host turn a test red.

A program that was stopped while it read the terminal keeps that read and takes the shell's next keys: there is no `tty:ttin` yet, so `fg` is driven with a program that reads nothing. The changed waits of `ls-halcyon-hidden-storage`, `ls-halcyon-clipboard-pty-capacity`, `ls-halcyon-paste-flow` and `ls-halcyon-paste-latency` were tried on the lines of a log and not on a guest: these scenarios need an image with the interaction qualification.

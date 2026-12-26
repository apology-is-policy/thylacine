---
id: dec-2026-12-26-log-lines-are-kept-behind-the-panel
type: dec
title: "While a trusted panel is open, log lines are kept and printed after it"
date: 2026-12-26
status: standing
decided-by: user-vote
affects: [sub-kernel-cons]
created: 2026-12-26
---
## Fork

While a trusted panel is open (IMPERIUM-DESIGN 11.3) nothing but the trusted program may write to the console. Everybody else was
stopped at its next line until the person had answered. warden says what it does before it does it, so a driver that died
meanwhile was not started again; a service that starts says its lines before it is ready.

## Options

1. **(A)** The kernel keeps a few KiB of log lines while a panel is open and prints them when it closes. When that is full, a writer waits as before.
2. **(B)** Everything waits, as ratified with the episode (F2). A person who leaves the panel open stops the services that have something to say.
3. **(C)** warden and the services write their lines from a thread of their own. This cures the first half only: what a service
   says before it is ready still holds up its start.

## The call

The operator, 2026-12-26: (A), as recommended (vote 235).

## Rationale

F2 decided that nothing is dropped, and nothing is: a line is late instead of its writer. What the panel is for holds as well, since no byte
reaches the console before it closes. The kernel is the one place that sees every line, so no program has to be changed. The store
is small and shared; whoever fills it brings back what was there before, for the lines alone.

A write to a console descriptor still waits: it is part of a conversation with the person, and its count is looked at. So do the lines of a shutdown.

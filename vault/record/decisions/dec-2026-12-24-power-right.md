---
id: dec-2026-12-24-power-right
type: dec
title: "Powering off has a right of its own, CAP_POWER, and a shutdown ends every login session first"
date: 2026-12-24
status: standing
decided-by: user-vote
affects: []
created: 2026-12-24
---
## Fork

[[dec-2026-11-14-power-off]] made the power a kernel control file "only the host owner can open",
written by `fshalt`, which the power-key driver starts. The host owner's authority is
`CAP_HOSTOWNER`, an elevation-only capability: the kernel strips it at every spawn, and only corvus
confers it, on a session. So a program that a driver starts can never hold it, and Quit could not
have worked as written. The second question was what becomes of the people who are logged in: login,
`joey` and `fshalt` run as the system, and none of them may end a user's process (I-26).

## Options

Who may write the file:

1. The host owner, and every process of the system's identity.
2. A new fork-grantable capability for this alone, given to the driver by its manifest and passed to
   `fshalt`, beside the host owner's.

The sessions:

1. The kernel ends every login session at the file's word, as it does when a session's leader exits,
   and refuses new ones.
2. No session is ended: the shutdown syncs and switches off, and what a program has not closed or
   synced is lost.
3. Login gets the right to end its own child's session, a third axis on the kill gate.

## The call

The operator, 2026-12-24: 2 for the right (vote M124) and 1 for the sessions (vote M125), both as
recommended.

## Rationale

Any service could power the machine off under the first option, which is the ambient authority I-22
refuses. One bit names exactly the two programs that need it. Ending the sessions in the kernel gives
nobody a power over other people's processes, and the files of the ended programs are closed, so
written, before the file server is stopped. A program's unsaved work is lost, as at a logout; a
warning before that would be a step of its own.

`docs/POWER-DESIGN.md` is the design.

---
id: dec-2026-12-21-tapestry-login-mount
type: dec
title: "Each login mounts /dev/tapestry for itself, and halcyond mounts it again after a compositor restart"
date: 2026-12-21
status: standing
decided-by: user-vote
affects: [sub-newns, sub-kernel-joey, sub-stratum-boot, sub-halcyond, sub-tapestryd]
created: 2026-12-21
---
## Fork

joey mounted `/srv/tapestry` at `/dev/tapestry` once at boot, and every login inherited the mount.
After a compositor restart (dec-2026-12-15-compositor-supervision) it named the dead compositor in
every namespace, new logins included. `cat /dev/tapestry/ctl` and `halcyon layout save` failed until
a reboot, while libtapestry clients and `halcyon layout restore` recovered, because they open
`/srv/tapestry` themselves.

## Research

- Plan 9 leaves a dead mount dead. newns builds each login's namespace, and recovery is mounting
  again; aan(8) re-dials only a network link.
- newns already mounts `/srv/mac` for each login (vote M13) and becomes the session's program in the
  same Proc, so a mount it makes carries the session's identity.
- tapestryd accepts eight connections in all (`MAX_CONNS`), and a mount holds one until the last
  process in its namespace ends. Only joey's own boot check reads joey's mount.
- A program halcyond starts inherits halcyond's namespace, so terminals opened after a restart in the
  session that survived would have the dead mount too.

## Options

First question: the login mount alone; the tools opening `/srv/tapestry` themselves; both; a kernel
mount that finds its service again by name. Second question, once the connection limit and the
surviving session's new terminals were found: joey unmounts after its check, or keeps its mount, or
keeps it under a higher limit; and halcyond mounts again after it re-attaches, or only a new login
does.

## The call

The operator, as recommended each time. M104 (asked 2026-12-16T22:35:47Z, answered
2026-12-21T08:00:50Z): both the login mount and the tools. M105 and M106 (asked
2026-12-21T08:14:34Z, answered 2026-12-21T08:19:41Z): joey unmounts after its check, and halcyond
mounts again. COMPOSITOR-SUPERVISION section 10 item 7 says so.

## Rationale

Each mount is made by whoever needs it, with their own identity, and no kernel mechanism is added.
With joey's gone, one login costs the compositor as many connections as before. Shells that were
running through the restart keep a dead mount, as in Plan 9.

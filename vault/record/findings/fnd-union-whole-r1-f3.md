---
id: fnd-union-whole-r1-f3
type: fnd
round: adt-union-whole-r1
severity: P2
status: fixed
title: "A confined child with a root starts a session by opening a name"
surface: [sub-kernel-devsrv]
threatens: [inv-i28]
regression: "spawn_root.no_session_by_name"
created: 2026-12-31
---
## Prosecution

A confined Proc attaches no server: the attach calls refuse it. The open of a 9P-mode service in `/srv` starts a session
as well, and nothing asked there, for until now such a Proc had no name to open.

## Disposition

`devsrv_open_connect` answers `EACCES` to a confined Proc before the poster hears of a connection. What `/dev/pts` and
`/proc` answer goes by the caller's identity, so a spawner leaves them out of such a root (BROWSER-IPC-DESIGN 10).

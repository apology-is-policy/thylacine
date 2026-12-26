---
id: spec-srv-drain
type: spec
title: "srv_drain.tla"
models: [sub-kernel-srvconn, sub-kernel-ninep-dev9p-poll, sub-kernel-ninep-client]
pins: [inv-i9, inv-i29]
cfgs:
  - "srv_drain.cfg -- clean: two callers, four requests, one interruption"
  - "srv_drain_liveness.cfg -- Goes, Buys and Gone: one caller, three requests"
  - "srv_drain_buggy_nobody_drains.cfg -- BUGGY_NOBODY_DRAINS: no thread looks for a starved server, the kernel before this (NoStrand)"
  - "srv_drain_buggy_walk_first.cfg -- BUGGY_WALK_FIRST: the bell rings before the mark is up (NoStrand)"
  - "srv_drain_buggy_look_first.cfg -- BUGGY_LOOK_FIRST: the thread looks before it samples the bell (NoStrand)"
  - "srv_drain_buggy_thread_clears.cfg -- BUGGY_THREAD_CLEARS: the thread takes the mark down when it looks (NoStrand)"
  - "srv_drain_buggy_no_role_hook.cfg -- BUGGY_NO_ROLE_HOOK: a held reader's role is not hooked (NoStrand)"
  - "srv_drain_buggy_ref_at_zero.cfg -- BUGGY_REF_AT_ZERO: the look takes a reference on a session that is going (NoStale)"
  - "srv_drain_buggy_parks_over_empty.cfg -- BUGGY_PARKS_OVER_EMPTY: the thread parks over a ring it has emptied (Gone)"
  - "srv_drain_buggy_checks_first.cfg -- BUGGY_CHECKS_FIRST: it asks whether it is done there before it hooks (Gone)"
  - "srv_drain_buggy_falls_at_end.cfg -- BUGGY_FALLS_AT_END: the mark falls with the server's write, so each answer costs a grace (Buys)"
  - "srv_drain_buggy_silent_teardown.cfg -- BUGGY_SILENT_TEARDOWN: a teardown takes the mark down and rings nobody, after the client died between its two steps (Gone)"
  - "srv_drain_buggy_silent_link.cfg -- BUGGY_SILENT_LINK: a session registered with its mark up rings nobody (NoStrand)"
gate: "specs/check-srv-drain.sh, on any change to srvconn_server_send_blocking, the starved mark or its bell, the poll pump's collect, park and release, or the session's last reference"
created: 2026-12-23
updated: 2026-12-26
---
## Abstraction

A service writes its answers into a ring that the kernel's 9P client reads. The
client has no reader of its own: a caller that waits for an answer reads for
all. When nobody waits, nobody reads, and a service that answers from one
thread stands still at a full ring for every client it has.

The model is one server thread, the poll pump thread, callers that come, are
killed inside a call and hand the reader's role on, asynchronous requests, and
the references that keep the session. A frame is two halves, so the ring may
end inside one. A session is looked for once it is registered, and its server
may have asked before that. The connection ends in two steps, its state and then
the ring's end with the mark, and the client may die between them.

## What it pins

- **`NoStrand`**: the server never sleeps at a full ring while no reader is
  there or named and the pump thread sleeps with nothing to wake it.
- **`NoStale`**: the thread never holds a session that is being torn down.
- **`Goes`**: a server that waits for room goes on.
- **`Buys`**: a marked ring is read to its end, so one wait of the grace buys a
  whole ring of answers and not one.
- **`MarkTrue`**: the mark stands only over bytes.
- **`Gone`**: a session that nobody uses is torn down. The thread holds a
  reference while it is parked, so it may not park over a ring it has emptied:
  after the server's last byte nothing would wake it.

## What it cannot see

How a departing reader picks its heir (`loom_role.tla`), the sleeper's own
recheck (`tsleep.tla`), and the grace of 1 ms before the server asks, which is
only a delay here. It has one session: that a second client of the same service
is served follows from `Goes`, since the server is one thread.

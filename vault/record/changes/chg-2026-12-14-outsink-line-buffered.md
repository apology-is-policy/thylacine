---
id: chg-2026-12-14-outsink-line-buffered
type: chg
title: "OutSink holds output to the line: a row built from pieces leaves in one write"
date: 2026-12-14
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-libthyla-rs
  - sub-coreutils-presenters
  - sub-lantern
established: []
closed: []
opened: []
mirrors-checked:
  - "no ABI: a userspace library's buffering; no syscall, wire or on-disk change"
depth: skeletal
created: 2026-12-14
---
`io::OutSink`, the payload sink of the coreutils, lantern and manual, wrote each `put` and each `core::fmt` piece in its own write. A hexdump row was about forty writes, padding went out a character at a time, and another writer's line could land inside a row (the plb1 evidence, 2026-12-10). The operator chose line buffering (vote M80, 2026-12-14): Rust's `Stdout` rule, where C stdio line-buffers only a terminal and Plan 9's print(2) writes once per call.

**The sink.** A 4 KiB buffer holds output until its line ends. Everything through the last newline of a `put` leaves with what was held before it, as one write when it fits; the buffer is also written when it fills, before the failure latch is read (`failed`, `reader_gone` and `finish` flush first, so the latch covers everything put), on drop, and on `flush`, for a prompt or a frame that ends with no newline. `put_whole` writes what is held and then a whole buffer in one write. A line longer than the buffer leaves in more than one write.

**The users.** grep's `stopped` and lantern's `Out::failed` take the sink mutably, as the latch's readers now do. lantern's frames go through `put_whole`, so a slide change stays one synchronized frame in one write, and lantern flushes before each blocking read.

**Witnesses.** `out_line_leaves_whole` (pieces of a row leave as one write; the next line's start is held), `out_line_full_and_long`, `out_line_stops_at_a_refused_send` and `out_sink_latch_is_asked_after_the_flush` (under the host-test stubs a held line has not failed until the latch is asked; a newline writes at once). LEASE-PENDING: the foreign-line leg and lantern's interactive scenario.

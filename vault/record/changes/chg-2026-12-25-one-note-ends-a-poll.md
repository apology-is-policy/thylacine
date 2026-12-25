---
id: chg-2026-12-25-one-note-ends-a-poll
type: chg
title: "One note can end a program's poll while the others keep their defaults, and prowl and quarry follow a resize with it"
date: 2026-12-25
arc: arc-mac-runner
commits: ["c31af1d8c"]
touched:
  - sub-libthyla-rs
  - sub-kaua
  - sub-prowl
  - sub-quarry
  - sub-kernel-syscall-abi
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
prowl and quarry kept the size they were started with when their tile was resized. The way nora hears of a resize, a note queue of its own, was not for them: a program that opens its queue is ended by `kill` alone. libthyla-rs has `PollNote` now, one caught note whose class is masked but for the time inside `PollSet::poll_or_note` ([[sub-libthyla-rs]]), and kaua's `PollSource::follow_size` turns `tty:winch` into an `Event::Resize` with it ([[sub-kaua]]). The kernel is unchanged: the note table, `SYS_NOTIFY` and the poll form of `SYS_NOTE_WAIT` were there.

quarry's loop runs a child behind the burst of keys now and does not follow while it waits for one, so that a hangup reaches it at once ([[sub-quarry]]).

Review: 0 P0, 0 P1, 1 P2, 5 P3. The P2 was quarry's: behind a benchmark it drew only what differed from its last picture, over the engine's text. It draws the whole screen after every child now. An ESC that is held keeps one holdoff however many sizes come, and a wait keeps one deadline. A pts without its ready file is not followed. One P3 is the kernel's and open: a stop that crosses the start of a wait with a mask is held until the wait ends.

`tile-follow.exp` is the witness on a guest. A program of its own checks the wait: a note that comes while it works, one that comes inside, a readable fd, the deadline, `interrupt`, and `usr1` after the watch was put down. Then prowl and quarry run in a tile that gets more rows and fewer, `interrupt` and a hangup each end a prowl, and quarry runs a benchmark in a tile that is smaller for a while. Seven planted faults are red, each in its own words. The registry `abi-boot-banner` names the scenario, since it matches the extinction prefix.

---
id: chg-2026-12-25-a-gone-terminal-refuses-a-write
type: chg
title: "A write to a terminal whose master has closed is an error, and not taken as written"
date: 2026-12-25
arc: arc-mac-runner
commits: ["a7f2457be"]
touched:
  - sub-ptyfs
  - sub-utopia-eval
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
`ptyfs` answered a slave's write by what the ring had room for, also when the master had closed ([[sub-ptyfs]]). The bytes went where nobody reads, and the writer was told that they were written; only a full ring said 0, which ends a native program and a Pouch one and which a Linux program's stdio tries again for ever. It is `EIO` now, as on Linux, for a new write and for one that was parked when the master went.

nora's farewell found it. With the log off the screen ([[chg-2026-12-25-the-log-off-the-screen]]) nora says on its standard error where it has put the text of a pane that was closed over it, and in the log if that write fails. A review had asked for the second half, and the answer to it was read and not run: nobody had seen such a write fail, and it did not. `tag-tile`, which came to main meanwhile, closes such a pane and waits for the line.

The review (Opus on Opus, five P3) found the mechanism sound and its witness weak. The selftest looked for the parked write's answer in the buffer where the answer to the write before it still stood, so a server that never answers a parked write passed. Each write has its own tag now and the tag is part of what is looked at; two parked writes are answered in their order, which nothing had driven. The review's 14 faults of the server are all refused, 9 of them before; two were run in a guest, whose boot ends at the selftest.

It also saw what the change does to `ut` ([[sub-utopia-eval]]): the shell wrote a line to the machine's log when its terminal did not take it. That was the case of a full ring, and would have been the first line of every job that outlives its closed tile. Such a line is dropped now. The manual said that a write to a gone terminal transfers nothing; it says `EIO`.

`pty.tla` is as it was: its `SlaveWrite` has no guard against a closed master, so the code does less than the model, and what holds of the model's states holds of the code's.

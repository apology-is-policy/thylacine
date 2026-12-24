---
id: chg-2026-12-22-handle-table-grows
type: chg
title: "The handle table grows on demand, to a limit that depends on who runs the program"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-handle
  - sub-kernel-mycelium
  - sub-kernel-vivarium
  - sub-kernel-syscall-dispatch
  - sub-kernel-poll
  - sub-kernel-pipe
  - sub-kernel-devctl
  - sub-pouch-net
  - sub-pouch-seam
  - sub-ptyfs
established: []
closed:
  - seam-pouch-select-fd-bound
opened: []
mirrors-checked:
  - "usr/lib/pouch 0074: getdtablesize() answers PROC_HANDLE_LIMIT_EXEMPT (16384); joey's census run compares it with the kernel"
  - "usr/lib/pouch 0074: the socket tag bit sits above HANDLE_NUMBER_MAX (65536)"
  - "usr/lib/libthyla-rs/src/poll.rs: POLL_MAX_NFDS stays 64, and no text there gives the table's size any more"
depth: skeletal
created: 2026-12-22
---
Operator vote M116. The table of 1024 slots becomes a header and blocks of 128, a page each, made on demand and never moved ([[sub-kernel-handle]]). A program may hold 4096 handles, a system service 16384, a Linux program 1024.

**Why.** The compositor holds a handle for each buffer of each GPU client, so a program with many buffers filled a table that it shares with every other client.

**What it changed elsewhere.** No call that can take a number may hold a spinlock now, so `allowance_handle_alloc` and `devsrv_post_listener` take theirs first and fill it under their lock. A claim that finds no room starts over ([[sub-kernel-mycelium]]). `rfork` can fail in the copy of the table. Installers have a second refusal, ENOMEM. pselect6 is clamped to the table as it is ([[sub-kernel-vivarium]]).

**What it closes.** Pouch's `select` read no fd of 64 or more. It reads every number below `FD_SETSIZE` now, and refuses a 65th set fd ([[sub-pouch-net]]).

**The model.** `handle_slots.tla` has the growth for one call beside a peer, with two new planted faults: a number, and a source, used after the lock was dropped.

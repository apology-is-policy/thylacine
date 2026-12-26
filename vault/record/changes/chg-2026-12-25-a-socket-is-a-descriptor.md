---
id: chg-2026-12-25-a-socket-is-a-descriptor
type: chg
title: "An AF_UNIX socket is a descriptor of the kernel's own"
date: 2026-12-25
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-pouch-net
  - sub-pouch-fs
  - sub-pouch-seam
  - sub-pouch-tty
  - sub-kernel-devsrv
established: []
closed: [seam-pouch-sock-single-user, seam-pouch-readyfd-aba]
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
Pouch 0084 (operator vote 219) takes AF_UNIX out of the table of eight slots, as 0079 took AF_INET, and deletes the table, its lock and the numbers from `0x40000000` up ([[sub-pouch-net]]).

**What stands for a socket that is nothing yet.** The kernel has no such object, and vote 219 asked for none. A hypha end whose other end is closed is one: it stats as a socket, polls as hung up, is inherited and flagged like any descriptor, and with the transfer right alone it can be neither read nor written. The kind and the wish for large rings are the size of its queue, so every holder can tell, a child too.

**What it cost to leave the number where it is.** `bind` and `connect` make their object on a number of its own and move it. `dup2` followed by `close` would have been two steps, with a number that is nobody's between them for another thread to meet.

**Answers that changed.** `socket()` takes `SOCK_NONBLOCK`; a listener can be asked not to wait (vote 222, the kernel's half in [[sub-kernel-devsrv]]); `sendmsg` and `recvmsg` work; `dup`, `F_SETFD` and `select` work; `SO_PEERCRED` at the client's end is `ENOPROTOOPT` (was `ENOTSOCK`); `shutdown` at the client's end is `EOPNOTSUPP` (was 0, and did nothing); a `connect` to a file of a 9P service gives that file, so `send` on it is `ENOTSOCK`. Stratum's corvus client called `send` there and now writes.

**The lock is gone too** ([[lock-pouch-sock-table]], a note kept for [[fnd-sockets12-r1-f8]]).

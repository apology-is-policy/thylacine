---
id: lock-pouch-sock-table
type: lock
title: "g_lock — the pouch socket slot table's lock (gone with the table, Pouch 0084)"
kind: spin (userspace; musl LOCK/UNLOCK)
guards: "nothing since 2026-12-25: a socket is a descriptor of the kernel's own, and the library keeps no table"
orders-before: []
created: 2026-08-01
updated: 2026-12-25
---
## What it protected

The process-global table of eight socket slots of `src/network/_pouch_socket.c`, a file that
Pouch 0084 deleted ([[sub-pouch-net]], [[chg-2026-12-25-a-socket-is-a-descriptor]]). This note stays
because the record points at it ([[fnd-sockets12-r1-f8]]).

## Discipline

A resolver read both the slot's state and its descriptor inside one critical section and decided from
the locals. It was a leaf, and it was dropped across every system call.

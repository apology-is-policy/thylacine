---
id: dec-2026-12-22-b4-sessions-and-rings
type: dec
title: "A confined process starts no session with a file server, a Loom ring takes only 9P files, and Pouch leaves SCM_RIGHTS out"
date: 2026-12-22
status: standing
decided-by: user-vote
affects: []
created: 2026-12-22
---
## Fork

Audit round 2 of B-4 counted what a child without a root can make the kernel keep. Two things
were in no budget. Such a child could be its own 9P server, over two pipes, and the client's
cache of that server's files is kernel memory. And a Loom ring kept any file open that was
registered with it, though its operations can use only 9P files. Beside these, the design's
description of `SCM_RIGHTS` in Pouch had turned out not to work.

## Research

- One session's cache may hold 128 MiB (`docs/LARDER-DESIGN.md`), and the server says which
  files may be kept. The cache is shared by everybody who uses the session, so it has no
  one payer.
- 955 rings of 64 pipes each held about 477 MiB, by the reading of the code. The pages of a pipe
  come from the user pool since then, which protects the machine and not the process's budget.
- Every operation of a ring answers `EINVAL` for a file that is not 9P's. No program in the tree
  registers one. `io_uring` takes most files, because its operations can use them.
- With the number of an offer in a header of each message, a plain `read` returns the header, a
  short read leaves a rest without one, and a child that inherits the end does not know. Only
  memory and channel ends could cross. `sshd`, `nginx` and `tmux` pass ordinary files or terminals.

## Options

For sessions: refuse them to a confined process; allow them and charge the cache; leave it. For
rings: refuse such a file to everybody; to a confined process only; leave it. For `SCM_RIGHTS`:
leave it out; a mark in the kernel's message; the header in every message.

## The call

The operator, 2026-12-22, round 7, each as recommended (votes 18 to 20):

18. `SYS_ATTACH_9P` and `SYS_ATTACH_9P_SRV` answer `EACCES` in a confined process. Its parent can
    start the session and give it a directory.
19. `SYS_LOOM_REGISTER` answers `EINVAL` for a file that is not a 9P server's, to every program.
20. `SCM_RIGHTS` is left out. A `sendmsg` with it answers `EOPNOTSUPP`.

## Rationale

The first can be loosened when the cache has a payer. That any program with a root can still fill
the cache through a session it serves itself is an open bug, and not closed by this. The second
moves an answer that every operation gave to the call that could have given it first. The third
adds no kernel interface for a program that does not exist yet.

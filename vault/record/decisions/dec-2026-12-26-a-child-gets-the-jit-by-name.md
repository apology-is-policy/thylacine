---
id: dec-2026-12-26-a-child-gets-the-jit-by-name
type: dec
title: "A process that can name nothing gets the JIT at its parent's request; the browser's pages stand in a line of tabs"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-corvus
  - sub-kernel-srvconn
  - sub-kernel-syscall-abi
  - sub-kernel-syscall-dispatch
created: 2026-12-26
---
## Fork

A web page's process is to be born without a root, so it reaches no file, no service and no network. JavaScript needs `CAP_JIT` to
run fast, no capability of that kind passes at a fork, and corvus could only be asked by the process that gets it.

Beside it: where the open pages of one browser stand in a tiling desktop.

## Options

1. The parent asks corvus for its child, and the kernel says whether it is one. One new system call, one new verb.
2. The page's process starts with a way to corvus, asks, and gives the way up before any content of the web arrives. No new
   call; the process keeps the rights that only a birth without a root takes away.
3. No JIT in pages.

For the pages: a line of tabs in the browser's tile; a list at its side; one page a tile, with Halcyon's stack as the tab bar. The
operator saw a drawing of each.

## Decision

Vote 238: option 1. Vote 239: the line of tabs. Both as recommended.

## Consequences

`SYS_SRV_PEER_CHILD` (147) and corvus's verb 22, CORVUS-DESIGN.md 5.7 and 6.3. Only the level `jit` may go to a child.
docs/BROWSER-CHROME-DESIGN.md is the design of the browser's window.

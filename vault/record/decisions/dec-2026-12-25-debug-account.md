---
id: dec-2026-12-25-debug-account
type: dec
title: "An owner debugs only what is charged to its own memory account or below it"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: [sub-kernel-devproc, sub-kernel-accounts]
created: 2026-12-25
---
## Fork

A limit on a memory account binds the programs born under it. Such a program has its maker's
principal and may have all of its capabilities, which is what the owner axis of the debug gate
compares (I-39). So it could attach to a peer of the same user outside the account and have that
one allocate. The holder of an account's control was already sealed against this; the peers beside
the account were not. I-39 is binding, so it went to the operator.

## Options

1. Debugging also requires that the target is in the debugger's own memory account or below it: one
   more condition when a debugger attaches, and one sentence in I-39.
2. Nothing changes, and the design says that a memory limit is no boundary against other programs of
   the same user.

## The call

The operator, 2026-12-25: 1, as recommended.

Decided within it, and written in DEBUG-FS-DESIGN 3.5:

- The rule is the owner axis's alone, as the cover rule is (DEBUG-FS-DESIGN 3.1). A session and the
  boot services are charged to accounts beside each other, so on the capability axes it would leave
  nobody able to debug a service.
- It asks where the accounts stand and never whether a limit is set. That never changes while the two
  Procs live, and a refusal tells nobody about a limit.

## Cost

Each login has an account of its own, so one login of a user cannot debug a program of another
without `CAP_DEBUG`.

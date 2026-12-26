---
id: dec-2026-12-26-memory-comes-back
type: dec
title: "A dead program's memory is free at its exit, the pool counts what is free, and a program may watch its account"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-kernel-accounts
  - sub-kernel-mm-phys
  - sub-kernel-death
created: 2026-12-26
---
## Fork

Three questions about when memory is there. A program that had ended kept all its memory until its parent waited for it, so
ending a process under pressure freed nothing (S29-526). The pool for programs was a sum reckoned from the machine's size, and
promised memory that the kernel had already taken (S29-543). And only the maker of an account could wait on it, so a desktop
session could not wait on the limit it is held to (S29-520).

## Options

1. Exit: the last thread gives the address space up before the process becomes a zombie. Or leave it with the parent's wait.
2. Pool: what is free when the first program starts, less the same 256 MiB reserve. Or the sum as before.
3. Watch: one more operation of `SYS_ACCOUNT`, which gives a read-only handle on the caller's own account, to query and to
   poll; and the room of each class in the query's record. Or one of the two. Or a session that asks again and again.

## The call

The operator, 2026-12-26, three answers, each as recommended: the exit frees it; the pool counts what is free; both halves of
the watch.

Decided within it:

- A watch is a kind of its own (`KOBJ_ACCOUNT_WATCH`), so that no check of rights stands between it and the control. It sets no
  limit, cannot be passed to another program, and is reached through the self selector only.
- Each watch remembers what was read through it, for a session's programs share one account.
- The query's record has a new version with the room of each class behind the old fields.

## Prior art

Plan 9's `pexit` and Linux's `exit_mm` free the memory at the exit. cgroup v2 lets a group read its own `memory.events` and
wait on it, and keeps `memory.max` with the parent.

The contract is `docs/ARCHITECTURE.md` 6.5 and 7.9 and `docs/SHARED-MEMORY-ACCOUNTING.md` 13 and 18.

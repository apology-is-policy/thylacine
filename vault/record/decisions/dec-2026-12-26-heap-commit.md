---
id: dec-2026-12-26-heap-commit
type: dec
title: "A program may ask for memory before it touches it: one more call, SYS_BURROW_COMMIT"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-kernel-burrow
  - sub-kernel-syscall-abi
  - sub-thyla-heap
  - sub-libthyla-rs
  - sub-halcyond
created: 2026-12-26
---
## Fork

The native heap reserves address space, which is free, and its pages are charged at the first touch. A touch past the account's
limit cannot be answered, so the kernel ends the program (S29-518). For a desktop session that is every terminal in it. A
`try_reserve` in Rust succeeded and said nothing about memory.

## Options

1. A commit call, the twin of `SYS_BURROW_DECOMMIT`: the missing pages of a range are charged and mapped, all or none, else
   `-ENOMEM`. The heap commits as it grows, and Halcyon keeps a ballast that the heap gives up at the first refusal.
2. The heap grows by eager attaches, which are refused cleanly today. No new call, but one mapping for each step, and no single
   growing reservation.
3. The kernel holds the toucher until there is room. A thread that sleeps in a fault with its locks held stops a compositor
   just as dead, and a program at its own limit waits for ever.
4. Leave it.

## The call

The operator, 2026-12-26: option 1, as recommended, number 148. The price named with the question was up to 1 MiB for each
program that is counted and not used.

Decided within it:

- A hole in the range is `-EINVAL` and not Linux's `-ENOMEM`, so that `-ENOMEM` means want of memory and nothing else.
- The call is not confined to the burrow window: a program may commit its stack.
- There is no undo. Every page is in hand before the first is put in, because a sibling thread may write to a page as soon as it is
  mapped.
- The heap commits in dlmalloc's own steps of 64 KiB and not in steps that double to 1 MiB, so the price is lower than the one named.

## Prior art

Windows reserves and commits in two steps, and a job's commit limit refuses the second only. Fuchsia has `ZX_VMO_OP_COMMIT`
beside `DECOMMIT`. Linux charges at the touch; its `MADV_POPULATE_WRITE` answers `ENOMEM` and may leave a part populated. In Plan 9
a touch that finds no memory ends the process.

The contract is `docs/ARCHITECTURE.md` 6.5 ("Commit") and `docs/SHARED-MEMORY-ACCOUNTING.md` 21.

---
id: dec-2026-12-26-standstill
type: dec
title: "An address space stands still while a fork copies it in pieces"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-kernel-addrspace
  - sub-kernel-burrow
  - sub-kernel-vma
  - sub-kernel-fault
created: 2026-12-26
---
## Fork

[[dec-2026-12-26-long-loops]] left two calls that are one hold of the address space's lock: a
fork's copy (68 ms on the Pi for 32,768 mappings) and the unmap of memory that another program lent
(27 ms for 16,384 pages). A sibling that takes a page fault in that time spins with interrupts
masked. Both sentences stand in ARCHITECTURE.md 6.5.

## Options

1. The copy goes in pieces, and the program's other threads wait for it asleep. Or it stays one
   step and is made cheaper (about 45 ms at the most mappings allowed, if three times faster). Or it
   goes in pieces and nobody waits, and the child may have a later store without an earlier one.
2. Lent memory is given back in pieces like ordinary memory. Or it stays one step.

## The call

The operator, 2026-12-26 (votes 32 and 33): the first of each, as recommended, with the text as it
now stands in ARCHITECTURE.md 6.5.

## Rationale

Linux holds `mmap_lock`, a lock that sleeps, over all of `dup_mmap`; Plan 9 holds a segment's
`QLock` over `dupseg`. In both a sibling waits asleep and the child has the memory of one instant. A
sleeping lock in place of `AddrSpace.lock` would reach some 60 places, a few of them with other spin
locks held, for the sake of one call.

## Consequences

Every call that changes a space's mappings waits for a copy, and so does a page fault.
[[spec-fork-copy]] is the model and was written first. A fork is refused at once when another
program lent the parent memory, as it was refused in the end before.

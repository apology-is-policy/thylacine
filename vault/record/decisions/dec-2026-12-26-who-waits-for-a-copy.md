---
id: dec-2026-12-26-who-waits-for-a-copy
type: dec
title: "Who waits for a fork's copy, in what order, and which waits no death ends"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-kernel-addrspace
  - sub-kernel-fault
  - sub-kernel-notes
  - sub-kernel-death
  - sub-kernel-burrow
created: 2026-12-26
---
## Fork

[[dec-2026-12-26-standstill]] approved that a space stands still while a fork copies it. Tests and
the audit rounds 36 to 40 then changed who holds copies off, who goes first, and how a dying thread
waits. ARCHITECTURE.md said nothing of the first two, and in two places it said what was not so: 6.5,
that a thread that is to die never waits, and 7.9.1 (part B), that one wait goes on through a death.

## Options

For the texts: say what the kernel does, or change the kernel. For the decision of an unmap, the
longest hold left (19 to 21 ms on the Pi for 16,384 maps of one waterhole, each in a GiB of its own;
30 before): leave it as one hold, or design a way to split it first.

## The call

The operator, 2026-12-26 (votes 34 to 36), as recommended: both texts as they now stand in
ARCHITECTURE.md 6.5 and 7.9.1, and the hold stays.

## Rationale

A thread that has still to change its space as it ends (the store to its thread-id word, a close that
unmaps, the end of a ring) cannot leave that out, and a copy waits for nothing but a CPU, so its wait
is bounded. The hold stays because a refused unmap must change nothing.

## Consequences

`Thread.death_held` marks both waits. [[spec-fork-copy]] and [[spec-fork-turns]] model the order. A
split decision of an unmap would need a design of its own.

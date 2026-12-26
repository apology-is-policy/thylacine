---
id: dec-2026-12-26-long-loops
type: dec
title: "A long unmap gives way, a payer is one count, and a fault may free with interrupts on"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-kernel-vma
  - sub-kernel-burrow
  - sub-kernel-fault
  - sub-kernel-addrspace
  - sub-kernel-sched
created: 2026-12-26
---
## Fork

A program chooses how much it maps, and three pieces of the kernel worked through all of it in one
step: an unmap, the hand-over of the payment for shared file memory, and the freeing of a file image by
the page fault that held it last. The second and the third ran with interrupts off. The cures change
sentences of ARCHITECTURE.md (6.5, 8.1, 25.4 and I-32), so they needed a vote.

## Options

1. Unmap: one step takes the range from its addresses, and what lies beyond its first 256 pages is given
   back 256 pages at a time. Or cut the copy at a fork the same way first. Or leave it.
2. Payer: one count for each shared mapping, so that a hand-over is one short step. Or one walk over all
   pages, up to 100 ms with interrupts off.
3. Fault: it frees the image with interrupts on, as an exit does. Or a kernel thread frees it. Or leave
   it.

## The call

The operator, 2026-12-26: the first of each, as recommended, with the text as it now stands in
ARCHITECTURE.md. Two things were said with the question. The copy of an address space at a fork stays
one step (68 ms on the Pi for 32,768 mappings), and so does the unmap of memory that another program
lent (27 ms for 16,384 pages).

## Rationale

Nothing that a program sees changes: a refused unmap changes nothing, a sibling finds the range whole or
gone, and who pays, and from when, is as before. What changes is how long others wait.

## Consequences

The fork's copy is an open entry with work of its own: the parent has to stand still while it is copied.
[[spec-capacity]] and [[spec-payer]] are the models.

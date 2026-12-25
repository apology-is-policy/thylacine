---
id: dec-2026-12-25-one-page-stock
type: dec
title: "Each CPU's stock of free memory holds single pages alone"
date: 2026-12-25
status: standing
decided-by: user-vote
affects:
  - sub-kernel-mm-phys
created: 2026-12-25
---
## Fork

The page allocator kept two stocks for each CPU: up to 16 single pages, and up to 16 blocks of 2 MiB
(ARCH 6.3). With eight CPUs the second could hold 256 MiB that nobody else got, as much as the whole
least reserve. The allocator already empties every stock before it refuses anybody, so no memory was
lost; what was left was a walk over all CPUs for it, and a rule more to keep.

## Options

1. Drop the big blocks; the single pages stay.
2. Keep both.

## The call

The operator, 2026-12-25: 1, as recommended.

## Rationale

A stock saves the zone's lock on a path that is short and often taken. A single page's is. A block of
2 MiB goes to a large buffer, mostly graphics, a few for each window, and is zeroed first, which takes
far longer than the lock (by reading; not measured).

## Consequences

The last try before a refusal stays (`mag_alloc_last`): one parked page keeps the block around it from
merging. A magazine for another order needs a measurement of the lock it would save.

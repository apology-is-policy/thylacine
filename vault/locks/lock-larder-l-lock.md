---
id: lock-larder-l-lock
type: lock
title: "larder.lock — the cache leaf"
kind: spin
orders-before: [lock-buddy-zone, lock-kmem-cache]
guards: "all three sub-cache arrays + hashes + the gen ring + the diagnostics counters of one p9_client's Larder"
created: 2026-07-31
updated: 2026-11-02
---
## Discipline

A dedicated NEAR-LEAF spinlock on `struct larder` (one per `p9_client`).
Every entry point is a single acquire/release pair — no cross-op held
state, no mid-op release. The ONLY lock ever taken below it is the buddy
zone lock via the non-blocking `kmalloc`/`kfree` (the lazy entry arrays,
the per-slot 4 KiB page buffers) — the established `l->lock → buddy`
order. In a session on the user pool the last page of a dead account also
frees the account to its slab ([[lock-kmem-cache]]), a leaf. One edge comes down to it: `c->lock` -> `l->lock`, where an op that lost its
owner forgets the Larder (9p_client.c, three sites, one store each). Nothing takes them
the other way (an RPC that takes
`c->lock` runs entirely outside it — the #360 lock-across-sleep rule),
and it is never held across a blocking op of any kind. Sleep-illegal under it.

The serves deliberately COPY OUT under the hold (≤ 88 B attr, ≤ 4 KiB
page, ≤ 128 KiB cached-open snapshot — bounded upstream) — the lock hold
IS the buffer-lifetime argument (an invalidate/evict/destroy cannot free
or rebind a buffer mid-copy). A pin-and-copy-outside-lock refinement must
bring a #847-style refcount with it. Process-context only (no IRQ path
takes it).

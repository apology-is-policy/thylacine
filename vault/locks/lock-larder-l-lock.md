---
id: lock-larder-l-lock
type: lock
title: "larder.lock — the cache leaf"
kind: spin
orders-before: [lock-buddy-zone, lock-kmem-cache]
guards: "all three sub-cache arrays + hashes + the gen ring + the diagnostics counters of one p9_client's Larder"
created: 2026-07-31
updated: 2026-12-24
---
## Discipline

A dedicated NEAR-LEAF spinlock on `struct larder` (one per `p9_client`).
Every entry point is a single acquire/release pair — no cross-op held
state, no mid-op release. The only locks ever taken below it are the
allocator's, via the non-blocking `kmalloc`/`kfree` or, in a session on the user
pool, `alloc_user_pages_spare`/`free_pages` (the lazy entry arrays, the per-slot
4 KiB page buffers): a CPU's magazine lock for a block of order 0 or 9, then the buddy
zone's, and no account's: `alloc_user_pages_spare` counts on the system cache account and asks
no limit ([[sub-kernel-accounts]]). All are leaves. Above it stands `g_pooled_lock` (larder.c), which
guards the list of the sessions on the pool: `larder_reclaim` holds it while it compares
them (`page_bufs`, read without their locks) and takes one `l->lock` at a time. An allocator's caller may hold `as->lock` there, and nobody
may hold an `l->lock`, which is why a fill never reclaims. It may hold a `c->lock` too: a 9P
session's tables grow under one ([[lock-9p-client-c-lock]]). One edge comes down to it: `c->lock` -> `l->lock`, where an op that lost its
owner forgets the Larder (9p_client.c, three sites, one store each). Nothing takes them
the other way (an RPC that takes
`c->lock` runs entirely outside it — the #360 lock-across-sleep rule),
and it is never held across a blocking op of any kind. Sleep-illegal under it.

The serves deliberately COPY OUT under the hold (≤ 88 B attr, ≤ 4 KiB
page, ≤ 128 KiB cached-open snapshot — bounded upstream) — the lock hold
IS the buffer-lifetime argument (an invalidate/evict/destroy cannot free
or rebind a buffer mid-copy). A pin-and-copy-outside-lock refinement must
bring a #847-style refcount with it. What else a hold may cost is bounded by three constants
of larder.h (`LARDER_CHAIN_MAX`, `LARDER_CHANCES`, `LARDER_RANGE_FINDS`), since the reclaim of
any process may wait for it; dropping a whole file is the one hold that grows with the cache. Process-context only (no IRQ path
takes it).

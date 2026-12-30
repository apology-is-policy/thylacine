---
id: sub-kernel-mm-slub
type: sub
parent: moc-kernel-memory
title: "SLUB — the kernel object allocator"
code: ["mm/slub.c", "mm/slub.h", "kernel/test/test_slab_refusal.c"]
audit: hard
guarded-by: []
validated-by: [gate-smp]
locks: [lock-kmem-cache, lock-cache-list, lock-buddy-zone]
created: 2026-08-01
updated: 2026-12-29
---
## Purpose

Variable-size kernel objects over single-page slabs with the freelist
embedded in the free objects themselves (zero per-free-object
metadata). `kmalloc-{8..2048}` power-of-two caches plus typed caches
(`kmem_cache_create`) for Proc/Thread/Spoor/Burrow/Handle-class
structs; requests above `SLUB_MAX_OBJECT_SIZE` (2048) bypass to
`alloc_pages` and `kfree` reads the order back from the page.

## Contract

- `kmalloc(n, flags)` — smallest fitting cache, or the large path for
  n > 2048 (returns a direct-map KVA). n == 0 ⇒ NULL. The
  **near-SIZE_MAX wrap guard** (RW-1 A-F1, [[fnd-rw1-af1]]): the
  page-rounding of an n within `PAGE_SIZE-1` of SIZE_MAX wrapped to a
  1-page success — which also defeated `kcalloc`'s n*size overflow
  check for size == 1 — now rejected before rounding.
- `kmalloc_user(n, exempt)` — kernel memory that a call holds for a user Proc while
  it sleeps: whole pages out of `alloc_user_pages`, so charged to the user pool by
  the block's real size and refused with it ([[inv-i32]]). `kfree` returns the block
  and, through `free_pages`, the charge. For poll's long calls and for a transfer
  past the bounce budget. `capacity.kmalloc_user_is_the_pools`. A call takes it through
  `proc_call_alloc`, which counts it on the Proc as well ([[inv-i32]]);
  `kmalloc_user_pages(n)` says what such a block takes, 0 where there is none, and
  `kmalloc_is_user(p)` whether a live block is one, by its head page's `PG_USER`
  (`proc_stage_free`, whose blocks come from either heap).
- `kzalloc` = `| KP_ZERO`; `kcalloc` (tests build only) overflow-checks n*size.
- `kfree(p)` — NULL no-op; slab pages validate **slot-boundary**
  (F32: an interior pointer would corrupt the freelist or deref the
  wrong slab metadata); large pages validate pointer ==
  head-page PA (F32: an interior pointer lands on a tail struct page
  whose flags/order are post-split garbage). Both violations extinct.
- `kmem_cache_create(name, size, align, flags)` — NULL if size >
  2048 or if the align/size combination yields zero objects per slab
  (RW-1 F-S3 — pre-guard, an impossible geometry left an empty
  freelist that NULL-deref'd at first alloc). No flag is defined: a shortfall
  is NULL, and each caller refuses or, at boot, extincts (I-32). The thread,
  proc, vma and territory caches panicked until 2026-11-05. `slab_refusal.*`
  injects the shortfall one allocation at a time, on the calling thread only
  (`kmem_cache_test_refuse`, tests build), and asserts each unwind leaves nothing.
  `kmem_cache_test_balance` is what the thread has allocated since then, less what it has
  freed. Both see kmalloc's requests above 2048 bytes too, which no cache serves: the
  refusal has the name `kmalloc-large` for them. `kmalloc_user` takes part in both under that
  name, since `kfree` counts what it gave.
  The lever sits beside the real allocation, so a refusal leaves by the path a
  shortfall takes. A thread's fork shape, with a copied handle table, is not driven.
- `kmem_cache_destroy(c)` (tests build only) — **caller-quiesce contract** (RW-1 F-S2:
  no concurrent alloc/free on any CPU; the live-count read and the
  drain run without `c->lock`). A cache holding ANY live object
  extincts (RW-1 F-S1, [[fnd-rw1-fs1]]): `alloc_count - free_count`
  is the exact live count across full AND partial slabs — the
  pre-fix guard tested only `nr_full`, so a partial slab with a live
  object slipped through as a **silent free** (page recycled under
  the object → UAF) while the less-dangerous full-slab case was
  already loud.

## Mechanism

Alloc: pop the cache's first partial slab (or `slab_new`, a page from
`alloc_pages`, which gets the caller's `KP_NOWAIT` and no other flag), pop its freelist head, bump the inuse count; a now-full slab
moves partial → full (**F33** — the explicit full list exists
precisely because untracked full slabs leaked at destroy). Free:
wipe the object, all of its `actual_size` and before the lock is taken (operator
vote 2026-12-29: a dead thread's registers, a name, a message do not wait in a free
object for the next owner; `slub.what_comes_back_is_wiped`), then
push onto the slab freelist; full → partial on the transition;
inuse == 0 ⇒ drain the page back to the buddy. Bootstrap: a static
`g_meta_cache` carries `struct kmem_cache` itself so
`kmem_cache_create` can allocate descriptors; the kmalloc caches are
static BSS.

**`holder` (MM-1).** The slab backref is `page->holder.slab_cache`, in a named union with a memory account sponsor, and only read after PG_SLAB. A slab comes from `alloc_pages` and is never sponsored, so a slab page never holds the other member: [[sub-kernel-accounts]].

**`kmem_cache_of(obj)`** reads that backref for a caller that has two caches for one kind of object
and an object from either ([[sub-kernel-vma]]). The object must be live. An address that is in no slab
stops the machine.

## Data structures

`struct kmem_cache`: sizes, `slab_order` (0 at v1.0 — single-page
slabs only), `objects_per_slab`, partial + full sentinel lists with
counts, cumulative alloc/free/slab counters, `c->lock`, `next_cache`.
`objects_per_slab` is compared against the slab page's `u32` in-use
`refcount`; `init_cache` narrows `(PAGE_SIZE << slab_order) / actual` into it
explicitly, under a `_Static_assert` that a slab of any buddy order
(`MAX_ORDER`) holds fewer than 2^32 objects ([[chg-2026-10-07-narrowing-error]]).
The slab page's `struct page` carries `PG_SLAB` + `slab_cache`
backref + `slab_freelist` + `refcount`-as-inuse. Free objects thread
the freelist through their own first 8 bytes (`SLUB_MIN_OBJECT_SIZE`
= 8 exists for exactly that pointer).

## Concurrency

Per-cache `c->lock` (irqsave; [[lock-kmem-cache]]) serializes
alloc/free including the nested `alloc_pages`/`free_pages` — so the
order kmem-cache → zone is a standing edge. The global cache list is
under `g_cache_list_lock` (RW-1 A-F2, [[fnd-rw1-af2]],
[[lock-cache-list]]): boot creates are serial, but runtime
create/destroy and any diagnostic walker race the splice without it.
It is a strict LEAF — never held across a cache-lock acquire or an
allocation; destroy unlinks under it, then frees the descriptor
after release.

## Invariants enforced

None numbered (same posture as [[sub-kernel-mm-phys]]). The audit
row's obligations: freelist integrity, partial/full membership
(`0 < inuse < capacity` ⇔ partial), no-live-object destroy.

## Error paths

NULL: OOM, oversize, impossible geometry. Extinction: wrong-cache
free, interior pointer (both paths), `PG_SLAB` with no backref,
live-object destroy.

## Performance

Cache-hit alloc/free is a lock pair + a pointer pop/push. The one
diagnostic, `kmem_cache_live_count` (compiled only with the tests), is a
tolerated-stale lock-free read pair.

## Prosecution

- The destroy guard must stay `alloc_count - free_count` — reverting
  to any per-list count re-opens F-S1's silent-free arm.
- The create-time geometry pre-check must mirror `init_cache`'s
  sizing exactly (min-align floor, min-object floor, round-up) or
  the rejection drifts from the reality it guards.
- An object is empty once it is freed: nobody may leave something in one for
  the next owner, or read a magic behind the free (it is zero, never the old one).
- No double-free detection exists — a double `kmem_cache_free`
  corrupts the freelist undetected ([[seam-slub-debug-mode]]). The
  audit discipline "one kfree per kmalloc" is the only guard.
- The list lock's leaf-ness: any future walker that needs per-cache
  state must drop the list lock before taking `c->lock`.
- The `KERNEL_TESTS` large-free watch (`kfree_large_watch_*_for_test`,
  2026-10-08) is one slot on `kfree`'s LARGE branch only, after the
  page-aligned validation and before `free_pages`, and it compares the
  pointer alone. It records ENTRY to that call site for one armed
  pointer, not the buddy outcome, and never sees a slab free. Arming
  and disarming both clear `fired`. The notifier is ALSO keyed to the
  arming thread (astra, yip 0161 t81). With the pointer alone, a free
  of a REUSED address on another CPU could load the old watch, stall,
  and then store `fired` into a LATER arming, because the slot and the
  flag are separate atomics, and no acquire/release ordering between
  them closes that. A notifier's own thread cannot change mid-call, so
  one on another thread never stores, however late it runs, and the
  arming thread's store completes inside its own `kfree`. Arm it only
  on a pointer you own
  while it is live. An unobserved free is UNKNOWN, never evidence that
  the object is still allocated: reclaiming on a missing notification
  double-frees as soon as the observer is the thing that broke. It is
  compiled out of the production shape, which the inner layout leg's
  runner checks with relocations ([[sub-kernel-loom]]).

## Seams

[[seam-slub-debug-mode]] (poison/redzone/double-free cookie — named
at P1-E, still unbuilt) · multi-page slabs (`slab_order > 0`) for
>2 KiB typed caches — rejected today, mechanical when needed.

## Caveats

- `docs/reference/07-slub.md` (absorbed) taught "we don't track full
  slabs separately" twice in mechanism prose while its own
  struct-page field comment says "free list / partial list / full
  list" — the F33 author updated the comment and left the prose: the
  partial-update mechanism caught mid-act. It also described destroy
  as silently-leaking (F-S1 made it loud), kfree as "no validation"
  (F32 added two), the cache list as lock-free (A-F2), and all its
  KVA/PA conversions pre-date the direct map.

## Provenance

[[chg-2026-05-04-p1e-slub]] →
[[chg-2026-05-05-p1id-closing-audit]] (F32/F33 among them) → P3-Bb
KVA conversions → Phase-4 renames →
[[chg-2026-06-10-rw1-allocator]] (A-F1/A-F2/F-S1/F-S2/F-S3).

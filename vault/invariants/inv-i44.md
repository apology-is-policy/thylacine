---
id: inv-i44
type: inv
title: "I-44 — a fork's address spaces diverge on the first write"
number: I-44
guards: [sub-kernel-addrspace]
validated-by: [spec-cow, gate-smp]
strength: spec
created: 2026-08-06
updated: 2026-09-23
---
## Statement

Two address spaces that share a page after a fork are **independent from
the first write onwards**. Neither can observe the other's stores, and
neither can free the page the other is still reading.

Three properties, each separately violable and each with its own
counterexample:

- **No aliased writable.** At most one address space holds a shared page
  writable. A copy-on-write break either takes the page in place — which
  is legitimate only when the breaker is the *sole* remaining holder — or
  installs a private copy no one else can reach.
- **No use after free.** The pristine page is not returned to the
  allocator while any address space still maps it or any breaker is still
  copying out of it.
- **No strand.** A vfork parent suspended on its child is always resumed;
  a release cannot be lost between the parent's check and its park.

The first is the invariant's core and the reason it is stated at all. The
other two are what the *implementation* of the first can break: a
protocol that gets the aliasing right and the lifetime wrong corrupts
just as thoroughly, and one that gets both right and hangs is unusable.

## Enforcement

Held by [[sub-kernel-addrspace]], across three mechanisms that must
compose:

- **The parent's PTEs are uninstalled before anything is shared.**
  `addrspace_clone`'s first phase drops every writable PTE covering a COW
  range *before* the child gets a share. Holding the address-space lock is
  not a substitute for the ordering: the lock only reaches a peer that
  **faults**, and a peer holding an already-installed writable PTE stores
  in hardware with no fault, no kernel entry and no lock. Uninstalling
  first makes the next store *have* to fault, and faulting takes the lock.
- **The break's decide is one step under [[lock-cow]].** Sole holder →
  take in place, leaving the count at 1 so nothing frees underneath.
  Otherwise → copy. Splitting the drop from the decide lets two breakers
  both read zero and both take the same page writable.
- **The breaker's own share is the pin.** It is retained *across* the copy
  and dropped only when the copy is done, so a concurrent exit cannot
  drive the count to zero and free a page still being read.

The count lives **on the page**, not on the Burrow slot, and that
placement is itself enforcement: after a break the slot and the page a
slot-indexed count describes diverge, so the *free decision* computed from
it would free a page another address space still maps.

The **fork refuses** anything it cannot give correct sharing semantics —
eager-anon with WRITE in its ceiling (no per-page ownership to break), MMIO
and DMA at any prot (a device window is an authority transfer, not a copy),
and cross-Proc shared-in mappings. Refusing is what keeps the invariant from
being defended by a mechanism that does not exist for those kinds.

Three more mechanisms since B-1a (2026-09-23), each with its own
counterexample cfg:

- **The eager-anon share keys on the CEILING, never the current prot.** An
  eager mapping is shared across a fork only when `vma_prot_max` excludes
  WRITE. Since `SYS_BURROW_PROTECT` exists, "read-only now" is not "read-only
  forever": a mapping minted RW and protected to R can be raised back by
  either side, and a share of it would be one address space's writes landing
  in another's. The vDSO's ceiling is R, so it still shares; an eager attach
  protected down to R is refused
  (`cow.clone_refuses_eager_anon_with_writable_ceiling`).
- **The ceiling speaks of mappings only** (2026-12-24). A share's guest and an I/O ring write a
  block past the mapping of the space that attached it: the guest through its own, the ring by the
  kernel's address, to its own block and its registered buffers. `Burrow.written_past` says so,
  once and for good, and the fork refuses such a block, sealed or not
  (`weft.share_gives_what_it_has`, `loom.a_block_it_writes_is_not_forked`). Whoever adds another
  writer of that kind sets it, in the `as->lock` hold that lets the writer in. The share family
  counts `ANON_SHARED` blocks only, so a child that shared one of these would also have read as an
  image of its own ([[inv-i39]]).
- **One COW clone per source Burrow.** A protect (or a MAP_FIXED window)
  splits a lazy mapping into pieces naming one Burrow; a clone per piece would
  give the child k shares of every page while being one holder, so `share`
  would exceed the holder count from the fork onwards (`ShareIsHolderCount`,
  `cow_buggy_clone_per_piece` — violated in the initial state).
  `addrspace_clone` dedupes through `Burrow.clone_cursor`, cleared before the
  source lock drops on every outcome.
- **A writable PTE never outlives the permission that justified it.**
  `burrow_protect_in` uninstalls the range's leaf PTEs before any `prot`
  changes — the same phase-1 argument as the clone: hardware resolves a PTE
  without the lock (`NoWritablePteBeyondProt`, `cow_buggy_protect_keeps_pte`);
  and the break fires only on a mapping that is RW (`BreakOnlyWhenWritable`,
  `cow_buggy_fault_ignores_prot`), which is the fault dispatcher's step 2.
  The R-analog is the FILE page-in, whose admission and install span an
  unlock: it re-runs the admission after the sleep, so a protect landing
  mid-page-in never yields a readable PTE on a none page (the B-1a audit's
  F1, [[sub-kernel-fault]]).

## Validation

[[spec-cow]], model-first, with a clean cfg and three counterexamples —
one per property, so each failure names its own mechanism — and, since B-1a,
a second clean cfg (`cow_protect`, 10636 states under `SpecProtect`) with
three more counterexamples behind `ALLOW_PROTECT`, additive by measurement:
the first four cfgs reproduce their exact state counts with the switch off.
Since B-1a' (the round-4 audit's F21; 2026-09-23) a third clean cfg
(`cow_leaf`, 2996 states behind `MODEL_LEAF`) models the space's read-only
leaf and the break's tail as the two steps the kernel takes -- the leaf
write, then the put -- with `cow_buggy_put_before_replace` as the round-3
audit's F12 (the put first: the page freed under a live read-only leaf,
`NoReadableFreed`); the eight older cfgs reproduce their counts with that
switch off too. `NoAliasedWritable`,
`NoUseAfterFree` and `NoDoubleFree` are invariants; the vfork property is
**liveness**, and that asymmetry is load-bearing: the lost-wake bug leaves
safety entirely intact and produces a hang, so a spec that checked only
invariants would have certified the broken protocol.

Runtime: the fork and COW test suites, plus the SMP multi-boot gate, which
is the only witness that exercises a genuine concurrent break.

**blind-to:** everything outside one page's protocol.

- **Ordering across pages.** The model is a single page, so
  `addrspace_clone`'s *walk* — the order in which it uninstalls, clones
  and flags across a whole VMA list — is prose-argued only. The two-passes-
  must-agree property (pass 1 uninstalls, pass 3 flags, on the same
  predicate) is exactly the kind of thing the model cannot see.
- **The page tables themselves.** "Installed writable" is a program
  counter in the model, not a PTE. Whether the uninstall covers the right
  range with the right invalidation is [[inv-i12]]'s and
  [[sub-kernel-mmu]]'s question.
- **Allocation failure mid-break.** The copy path always gets its page in
  the model. OOM during a break is a real path defended by structure
  rather than by the spec.
- **The intra-address-space race.** Two threads of *one* address space
  faulting one page is the REVENANT lazy-arm shape, deliberately below the
  abstraction, which treats a sharer as one agent per address space.

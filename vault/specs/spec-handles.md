---
id: spec-handles
type: spec
title: "handles.tla"
models: [sub-kernel-handle, sub-kernel-caps, sub-kernel-hwcap]
pins: [inv-i5]
cfgs:
  - "handles.cfg -- clean, transferable and hardware kobjs; 1,214,055 distinct states and 20,391,547 generated, both pinned (2026-12-22)"
  - "handles_srv.cfg -- clean, the service partition and its walk; 6,696 distinct states and 37,117 generated, both pinned (2026-12-22)"
  - "handles_account.cfg -- clean, the memory-account partition; 5,400 distinct states and 30,349 generated, both pinned (2026-12-22)"
  - "handles_offer.cfg -- clean, offer, claim and drop of a kobj whose device opted in; 679,182 distinct states and 17,392,485 generated, both pinned (2026-12-22)"
  - "handles_descriptor_tx.cfg -- clean, a transferable kobj alone; 241,650 distinct states and 4,092,577 generated, both pinned (2026-12-22)"
  - "handles_descriptor_srv.cfg -- clean, a service kobj alone; 540 distinct states and 2,413 generated, both pinned (2026-12-22)"
  - "handles_descriptor_hw.cfg -- clean, a hardware kobj alone; 351 distinct states and 1,357 generated, both pinned (2026-12-22)"
  - "handles_buggy_elevate.cfg -- dup fabricates rights: RightsCeiling"
  - "handles_buggy_hw.cfg -- a hardware handle reaches a non-origin Proc: HwHandlesAtOrigin"
  - "handles_buggy_direct.cfg -- a call places a handle in another Proc's table: CrossesOnlyByRule"
  - "handles_buggy_caps.cfg -- a Proc gains a capability it never started with: CapsCeiling"
  - "handles_buggy_hw_dup.cfg -- a hardware handle is duplicated: NoHwDup"
  - "handles_buggy_hw_overlap.cfg -- two live handles on one hardware resource: HwResourceExclusive"
  - "handles_buggy_hw_nocap.cfg -- a hardware object created without the capability: HwHandleImpliesCap"
  - "handles_buggy_rfork_elevate.cfg -- a fork grants more than the parent holds: CapsCeiling"
  - "handles_buggy_rfork_hostowner.cfg -- a fork fails to strip the elevation-only capability: CapsCeiling"
  - "handles_buggy_spawn_fds_elevate.cfg -- an inherited fd carries rights above the parent's: SpawnFdsRightsMonotonic"
  - "handles_buggy_srv_walk_tx.cfg -- a walk mints the child in the transferable partition: WalkChildIsSrv"
  - "handles_buggy_account.cfg -- an account's control handle reaches a second Proc: AccountHandlesAtOrigin"
  - "handles_buggy_offer_any_device.cfg -- an offer does not ask whether the device opted in: OffersOptIn"
  - "handles_buggy_spawn_srv.cfg -- a child is born with its parent's service connection: SrvHandlesAtOrigin"
gate: "any change to handle allocation, dup, what a child is born with, offer and claim, the kobj partition masks, or the fork capability arithmetic; specs/check-handles.sh runs every cfg, pins the clean counts and judges each red one by the NAME of the invariant TLC reports"
created: 2026-08-02
updated: 2026-12-22
---
## Abstraction

The largest model in the tree by state count, and the one with the most
counterexamples. It earns both by modeling **two orthogonal authority axes at
once**: the per-handle rights that bound what you may do with an object, and the
per-Proc capabilities that bound what you may create.

Handles are a *set* per Proc rather than a table, because the slot index is an
implementation detail and every invariant reasons over "what does this Proc
hold", never over indices. Each record carries the object, its rights, the Proc
it originated in, and a **provenance tag** — kernel grant, intra-Proc duplicate,
claim of an offer, spawn inheritance, walk derivation, or the buggy placement by
a call. Several invariants are stated purely over that tag, which is
what lets a structural property ("no handle ever got here by a route that does
not exist") be checked as a state predicate.

Objects are partitioned into four constant sets: transferable, hardware,
service and memory account. A subset of the transferable ones is **opted in**:
only those may be offered (I-4). The rest still cross at birth. Per-object **origin rights** are fixed at allocation and never change,
giving every later rights check a ceiling to be a subset of. Per-Proc
**capability ceilings** are dynamic — set at fork from the parent's *current*
capabilities — which is what turns "capabilities only reduce" into a checkable
state invariant rather than a claim about a sequence of operations.

**Deliberately beneath the model:**

- **the handle table's internals.** The per-Proc lock, the by-value snapshot
  with the object's refcount held, the paired put that drops it outside the
  lock — none of it is here. The model's handles are a set, so the lifetime pass
  that made concurrent access safe is invisible to it;
- **object lifetime.** Refcounts, the free decision, mapping counts — all of it
  belongs to [[spec-burrow]]. This model is about handle *policy*;
- **the rights semantics.** What a right permits is never modeled; only that
  rights sets shrink;
- **the connection an offer waits on**, who may claim it there, when it ends and
  who pays for it: [[spec-mycelium]]. Here an offer names only who it is for;
- **the Loom partition.** See below.

## Action-site map

| Action | Site |
|---|---|
| `Init` | `handle_init` plus the kernel Proc's initial capability mask; every other Proc starts with an empty table, empty capabilities, and an empty ceiling |
| `HandleAlloc(p, k, granted)` | `handle_alloc`, and the capability-gated hardware-object creation paths that call it. Origin rights are fixed here, permanently |
| `HandleClose(p, h)` | `handle_close` — releases the slot and drops the object reference |
| `HandleDup(p, h, r)` | `handle_dup` — a subset check on rights, and an outright rejection of any non-transferable kind |
| `RforkWithCaps(parent, child, granted)` | `rfork_internal` — the child's capabilities are the parent's *current* set intersected with the requested mask, and the elevation-only bits are stripped. The intersection is what makes elevation impossible regardless of what the caller asks for |
| `HostownerGrant(p)` | the capability device's redemption path — the **sole** action that admits the elevation-only capability into any Proc, and it raises the ceiling alongside the capability so the ceiling invariant still holds |
| `WalkDerive(p, h, k)` | the service Dev's walk — the child object is structurally in the service partition because the Dev is its own |
| `Offer(src, dst, h, r)`, `Claim(dst, o, r)`, `Drop(o)` | **owed**: `SYS_OFFER` and `SYS_CLAIM` (`docs/BROWSER-IPC-DESIGN.md` section 6). Until then a handle crosses only at birth |
| `RforkWithFds(parent, child, h, r)` | `handle_endow_spoor` — birth, the one crossing that exists today |
| every `Buggy*` action | no sites; each is prevented structurally, and the note against each says what future change would re-open it |

| Invariant | Obligation |
|---|---|
| `RightsCeiling` | every handle's rights are a subset of its object's origin rights |
| `HwHandlesAtOrigin` | [[inv-i5]] — a hardware handle is held only by the Proc it was granted to |
| `SrvHandlesAtOrigin` | the same statement for service connections |
| `NoHwDup` | a hardware handle is never duplicated |
| `HwResourceExclusive` | at most one live handle per hardware resource, across all Procs |
| `HwHandleImpliesCap` | holding a hardware handle implies holding the capability to create one |
| `CrossesOnlyByRule` | I-4 — no handle was placed in a table by another Proc's call |
| `OffersOptIn` | I-4 — only a kobj whose device opted in is offered |
| `AccountHandlesAtOrigin` | an account's control stays with the Proc that made it |
| `CapsCeiling` | every Proc's capabilities are a subset of its ceiling |
| `SpawnFdsRightsMonotonic` | an inherited fd's rights are a subset of the parent's on the same object, snapshotted at spawn |
| `WalkChildIsSrv` | a walk-derived handle points at a service object — a connection's kernel-stamped identity cannot be forged across a walk |

## Where the model and the tree differ

**Offer and claim are not built.** The actions are written first, for B-4. The
crossing they replaced, a copy over a 9P session, was modeled from the start of
the project and never built either.

**The tree has a bug the model forbids.** `BuggySpawnSrv` is what spawn does
today: `handle_endow_spoor` checks that a handle is an open file and does not ask
`handle_slot_may_alias`, the predicate with which `dup` and fork refuse a `/srv`
connection. Found by reading on 2026-12-22, not seen happening; it is in the bug
list and is fixed with B-4's spawn change.

**The Loom partition is in the code and not in the model.** Its
non-transferability is held by the compiler's static assertions alone, with no
counterexample configuration behind it.

## What the counterexamples are for

They are not variations on one theme. Four are about **rights** (fabricating on
dup, escaping the origin ceiling, inheriting more than the parent held at spawn,
minting a walk child in the wrong partition). Four are about **hardware
exclusivity** (transfer, duplication, overlapping claims, creation without the
capability). Three are about **who may cross** (an account's control, a device
that did not opt in, a service connection at birth). Three are about
**capabilities** (raising them outright, raising them through a fork, failing to
strip the elevation-only bit at a fork).

The last of these is worth naming: an elevated parent that forks without
stripping leaks its elevation to a child that never passed the console gate. It
is caught not by a bespoke invariant but by `CapsCeiling`, because the child's
ceiling *is* correctly stripped while its capabilities are not — the two
diverge, and the general invariant notices. That is the argument for modeling
the ceiling as state rather than checking the strip at its call site.

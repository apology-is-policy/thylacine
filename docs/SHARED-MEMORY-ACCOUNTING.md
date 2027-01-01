# Capacity-backed shared memory and retention accounts

Status: APPROVED by the operator, October 4, 2026. Implementation pending.
Approval includes both contracts and async-first implementation order.
Baseline: Astra 8b2212c0e. Companion: ASYNC-SERVICE-LIFECYCLE.md.
This replaces a fixed shared-mapping floor with explicit accounting and policy.
It does not replace the growable heap or promise unlimited/pinned/swap-backed RAM.

## 1. Observed limit and verified architectural gap

Halcyon uses ThylaAlloc and the reservation-backed growable heap. Its observed
failure was a separate address-space shared-mapping limit: 30387 existing pages
plus 2613 new pages exceeded 32768 (128 MiB). It returned generic Map failure;
existing tabs and the compositor survived. Hidden-buffer suspension now allows
the original workload within that limit and remains useful under this design.

PROC_SHARED_MAP_MAX_PAGES originated in 6599519d80 as an orphaned-weave defence:
a client could retain buffers after the allocating compositor crashed. Its
comment budgets two large weave generations and calls the bound a DoS floor,
not an accountant. addrspace_charge_shared_map enforces it atomically;
burrow_share_into charges every incoming VMA and teardown refunds that VMA.
The underlying physical pages are not newly allocated for each mapping. Section 20 says what took its place.

The newer B-1a capacity policy already gives ordinary unconfined address spaces
a budget derived from RAM. mm/phys.c capacity_init sets the user pool to what is
free before the first Proc, minus max(256 MiB,RAM/8), clamped so a small machine
retains half of that.
alloc_user_pages charges backing once and free_pages returns a PG_USER block's
charge on actual freeing. Sparse private heaps grow against that mechanism.

However, kernel/dma_handle.c dma_create_body still uses alloc_pages, including
weaves/GPU BOs. Their backing bypasses that user pool. Per-buffer hardware
allowances and the64 MiB weave/BO envelope are different protections; a cumulative
per-driver budget is still noted as a refinement in syscall.c. HOSTMEM maps are
PCI BAR extents, not allocator-owned RAM. A production replacement must address
these distinctions, not equate every mapping with private heap pages.

## 2. Prior art and recommendation

Genode accounts RAM through capability-controlled budgets and lets clients fund
server-side session allocations. The useful property is durable, explicit
responsibility for a server's client-driven memory, not a globally privileged
"trusted server" exemption. [Resource trading](https://genode.org/documentation/genode-foundations/26.05/architecture/Resource_trading.html),
[RAM allocation](https://genode.org/documentation/genode-foundations/26.05/api/Physical_memory_allocation.html).

seL4 explicitly delegates physical-memory authority via untyped capabilities.
Adopt bounded authority and lifetime discipline, not seL4's whole allocation
model: Thylacine already has demand paging and Burrows.
[Untyped memory](https://docs.sel4.systems/Tutorials/untyped.html).

Fuchsia separates memory objects from mappings, negotiates shared buffer
collections among participants and tracks their lifetime. Its pressure signals
let clients discard nonessential memory. Adopt object identity, backend-specific
constraints and pressure notification; do not copy its termination/reboot policy.
[Sysmem](https://fuchsia.dev/fuchsia-src/development/graphics/sysmem/concepts/sysmem),
[VMO lifetime](https://fuchsia.dev/fuchsia-src/development/graphics/sysmem/concepts/vmos),
[Pressure](https://fuchsia.dev/fuchsia-src/concepts/memory/memory_reclamation).

Plan 9 draw's refresh
model separates semantic content from disposable pixels. That is not precedent
for a universal 128 MiB budget or a complete hierarchical memory accountant.
[draw](https://9p.io/magic/man2html/3/draw).

Recommendation: extend the existing capacity mechanism with durable allocation
accounts and separate retention limits; add asynchronous pressure reporting and
measured graphics admission. Keep explicit failure, no automatic victim killing,
no unsafe reclamation of a live mapping and no swap/compression side project.
A larger constant postpones the same failure. Combining all charges into RSS
would double-charge shared physical memory and hide who can keep it alive.

## 3. Four quantities, with separate units and invariants

| Quantity | Meaning | Enforcement / lifetime |
| --- | --- | --- |
| Physical backing P | Actual allocated RAM pages, including buddy rounding; counted once machine-wide. | Existing capacity pool extended to application-induced DMA/BO backing; refunded only when physical pages actually return. |
| Allocation charge A | Which durable account sponsored backing and related kernel storage. | Owned by a refcounted account independent of Proc lifetime; counters for resident bytes and admitted reservations are distinct. |
| Retention charge R | Maximum backing a consumer can keep alive through references, even after sponsor death. | One claim per retention unit per account, plus address-space limits; every independent holder must be represented. |
| Mapping/metadata M | VMA/PTE/handle/reference/table overhead and aperture address space. | Existing bounds plus charged membership records and class-specific aperture quotas; never silently counted as free. |

P is not sum(R). A server and two clients can share one 20 MiB buffer: physical
usage is 20 MiB, allocation sponsor carries 20 MiB, and each independent consumer
retention account carries 20 MiB. Parent aggregate R is the union of retained
objects in its subtree, not another physical allocation. Aliases in one account
add map metadata but not another R charge for the same retention unit.

A retention unit is the smallest independently freeable backing object, given a
stable kernel incarnation. If mapping one page holds an entire 64 MiB DMA object,
R is 64 MiB, not 4 KiB. Charge actual rounded backing for eager DMA; for lazy shared
anonymous objects reserve their maximum retainable backing, not today's touched
pages. If existing object semantics cannot independently release subranges,
do not invent subrange accounting. More precise split objects can follow later.

Object growth or backend import that increases the unit's retainable cost must
reserve the delta in every affected account before publication. Refuse growth
atomically if any cannot pay. Initial v1 shared objects are size-immutable;
resize uses a new object/generation. This avoids an unbounded account fan-out in
the first implementation. Existing lazy object bounds are stable at share mint.

Existing AddrSpace.page_count/page_budget remain the address-space holder
constraint; do not replace them with allocation sponsorship. New anonymous/COW
pages and page-table/ring metadata receive the requesting account as sponsor.
Shared executable/image-cache backing uses the bounded system cache account,
not whichever user happened to fault it first. Its existing clean-page reclaim
policy stays separate. The new R ledger covers independently retained foreign
anonymous/DMA/HOSTMEM backing and its escaped references; it is not another RSS
limit over shared executable text. Inventory remaining PG_USER paths explicitly;
legacy boot allocations receive a real boot account, never a null sponsor.

## 4. Durable account hierarchy and authority

Introduce a refcounted MemoryAccount identified by a non-repeating incarnation,
not a Proc pointer/PID/UID string. It has a parent, limit vector, current charges,
pending reservations, pressure generation and lifecycle state. Boot owns the
root. Login/session creation receives a child; application descendants remain
under it. Resident services have separate operating accounts; buffers produced
for a session use that session's explicitly supplied allocation authority.
There is no universal administrator/root-user shortcut in the allocation path.

Limits are ceilings, not promises or preallocated partitions. Default unconfined
session/application ceilings are the capacity pool's size, matching B-1a's
current elastic policy. Aggregate admission at shared ancestors and actual
physical allocation decide availability. An operator may confine a session or
application more tightly. This does not guarantee fair memory shares: one
unconfined session can consume most available capacity. Reserved per-user shares
would be a separate policy, not an unmentioned property of this design.

An account-control capability permits querying, creating attenuated descendants,
and adjusting their limits within its parent envelope. Applications receive
charge/use authority for their own account, not control of siblings or ancestors.
Only the boot/session policy owner receives adjustment authority. Raising a
ceiling needs that authority and cannot exceed ancestors; arbitrary CAP_HW_CREATE,
principal SYSTEM, possession of a share ID or successful imperium key entry does
not mint more memory. No new broad "change any user's memory" cap is introduced.
This composes with the pending authority work without importing its drafts.

A child inherits the same aggregate account unless explicitly assigned a child
account. Forking cannot clone an independent budget; RFPROC/RFMEM cannot reset
usage. RFMEM uses the same AddrSpace claim set, while distinct spaces retain
separate address-space constraints. Ordinary COW fork pre-admits the child's
claims and metadata transactionally and fails cleanly if it cannot; COW backing
remains one physical charge until copying actually allocates another page.

Closing or deleting an account freezes new admissions; it does not refund live
backing or pins. An orphan account remains charged to its ancestors until its
last backing/claim/reference retires. Existing parent identity and ancestry
cannot be rewritten to launder outstanding charges. Lowering below usage yields
an over-limit state: existing memory remains valid, net-new claims are refused,
pressure is signalled and charges can only fall until compliant. No forced unmap.

### Proposed interface surface

Use typed account/voucher handles and versioned, size-checked records. Proposed
operations are ACCOUNT_QUERY, ACCOUNT_CHILD, ACCOUNT_SET_LIMITS,
ACCOUNT_WATCH, VOUCHER_CREATE and ALLOCATE_FUNDED/MAP_ACCOUNTED. These names do
not allocate syscall numbers. The ABI may multiplex account control on a new
object operation, but must not reuse a retired number or overload hardware
rights. Reserve the concrete layout and C/Rust mirrors at MM-0. The operator chose
the shape on November 3: section 13.

Query/watch exposes separate used, reserved, limit and pressure-generation fields
per class in bytes, with checked page rounding internally. Every mutating request
has a version, size, flags-zero field and expected account/object incarnation.
Limit changes are vector-atomic: either every class changes or none does. Query
is informational; admission rechecks live state atomically and never trusts an
old available-bytes snapshot. Watch is level-triggered with a bounded current
snapshot, not an allocation history feed. Account/voucher handle transfer is
explicit and rights-attenuating; ambient numeric IDs never select a sponsor.

## 5. Allocation sponsorship across a server boundary

Provide a kernel-mediated, restricted allocation voucher, not a user-supplied
account ID. The account owner grants a bounded amount for one peer connection
incarnation and one permitted allocation class (e.g. CPU pixels). Only the
intended server can consume it; it does not expose general account control or
DMA/device rights. Both existing hardware authority and voucher funding must
pass. The kernel stamps the resulting object's stable sponsor account.

Reserve before server allocation; consume once; atomically convert reserved
capacity into actual allocation charges. Return unused capacity on failure or
voucher expiry/closure. Used capacity stays charged until actual object release.
Bound voucher count/metadata; closure/cancellation must use preallocated records.
Connection death revokes unconsumed authority but does not invalidate live memory.
A voucher may fund a bounded group of buffers up to its total, with all-or-nothing
reservation for that group. Replays and service replacement cannot spend twice.

Tapestry obtains per-session funding from its session owner; ordinary client
retention is still charged to that client's account. Halcyon spending within a
session is not allowed to debit another login session. Persistent display output,
trusted SAK scene and service bookkeeping use an explicitly configured operating
budget. They must not become an excuse to fund unlimited client-selected surfaces
from an exempt server account. Legacy calls may use their caller's own account;
no API can silently charge a named victim.

This adds resource delegation, not memory access authority. Mapping permissions,
Weft share grants, PCI ownership, W^X, non-transferable hardware handles and
trusted-display isolation remain independently enforced.

## 6. Complete holder accounting

Replace shared_map_pages' fixed-cap decision only after every retaining path is
covered: incoming VMA, Burrow/Weft handle or outstanding grant, registered Loom
buffer, queued backend command, CPU composition borrow and display/GPU pin.
A claim follows the reference that can prolong allocation lifetime. A borrower
inside a creator's operation may be covered by that already-live claim; when
ownership escapes it must acquire its own claim before the old one drops.
Two aliases of the same object in one account use one membership with refcount.
Two wrapper objects pointing to the same underlying DMA allocation use that
allocation's identity, not wrapper pointer identity.

For each insertion reserve all required ancestor/account/AddrSpace membership
and metadata before making the reference reachable. On failure restore every
counter and table, including PTE allocation and share-grant consumption state.
For removal perform the actual unmap/unpin/reference drop before releasing the
corresponding claim. A last-client-unmap does not release a backend fence pin.
Owner exit never moves cost to a magical uncharged orphan list.

Use a documented account-tree transaction lock for reserve/release in v1, with
no allocation, transport call, page-table work or sleeping inside it. Preallocate
candidate membership records, lock, validate current limits/incarnations, reserve,
unlock, perform resource work and either commit or roll back. Account destruction
waits on explicit refs/reservations. Account ancestry is immutable. Quota-unit arithmetic and actual-page arithmetic remain separate,
with checked 64-bit counters and no saturating refund that hides an underflow.
Never acquire account locks while holding Burrow/VMA/driver locks; take charge tokens first,
then mutate those structures, then settle outside their locks. One exception (operator, 2026-12-25):
the charge of a program's own allocation (section 16, step (f)) may take the tree lock under the
address space's lock, `as->lock`, and under no other. Charge tokens
carry their own references, so races cannot free their ledgers beneath rollback.
A fixed maximum hierarchy depth 16 bounds one transaction; configuration rejects
a deeper tree rather than silently flattening it. This is a proposed metadata
bound, not a per-app memory ceiling. Measure contention before finer locking.

## 7. Physical and backend integration

Route user-induced weave/GPU BO allocations through capacity-aware allocation,
charging every actual buddy block including rounded tails. Partial multi-block
failure unwinds both backing and reservations. Do not count logical length alone
when a buddy block consumes more. Preserve scatter support and existing per-object
size limits until a separate backend-envelope change is qualified.

Physical capacity needs a race-safe reserve guard shared by raw and user
allocation paths: ordinary allocations cannot consume the recovery reserve just
because unrelated raw kernel allocations are absent from PG_USER totals. Track
ordinary and critical consumers separately, reconcile against free buddy pages,
and serialize admission with allocation/reserve accounting. The existing pool
formula is a policy starting point, not evidence that today's raw allocator
already enforces such an inviolable partition. Critical kernel/device allocations
may draw on their explicit reserve; client-induced work in a SYSTEM server may
not select that class. Audit plain DMA call sites before classifying them; neither
"all DMA exempt" nor "all DMA user" is a safe migration rule.

HOSTMEM/device-local/aperture storage has a separate class and limit: it is not
RAM returned by free_pages. Account committed device resource bytes, aperture
occupation and retention independently, using driver-issued immutable resource
identity and an audited create/destroy receipt. Aliases cannot count as different
allocations. Pi scanout contiguous/CMA-like requirements, alignment and supported
formats are backend constraints supplied by the driver; no QEMU resource ID or
virtio completion stands in for a release fence on another platform.

A driver/backend must expose completion or safe reset/quiescence before a pin
can be released. On an unresponsive device keep it charged/quarantined and refuse
new allocations if needed; never free memory the device could still access.
Warden's recovery path may later reset a device, but accounting alone is not
permission to reset it or kill an application. Hardware qualification is required
before claiming Pi 400/500 support.

## 8. Pressure and recovery

Expose pollable, coalesced pressure state through a read-only account handle:
NORMAL, WARNING, CRITICAL plus generation, limiting resource/class, available
headroom, current usage/reservations and a suggested reclaim target. Own/subtree
visibility only; global reports omit other users' identities/content. Consumer
slowness cannot create an event queue proportional to allocation activity.
Reading the current snapshot after registering interest closes the lost-wakeup
race. Level changes, not a busy 100Hz loop, drive reclamation.

Proposed initial tunable thresholds: WARNING when applicable headroom falls
below 1/8 of its limit; CRITICAL below 1/32. Leave each level only after an extra
1/64 of the limit becomes free. Evaluate physical ordinary headroom, account
allocation capacity and retention capacity separately; report the tightest.
Allocation failure triggers a pressure generation immediately, including buddy
fragmentation/device-class failure even if aggregate byte headroom is healthy.
These fractions are deployment heuristics, not security invariants or research
constants. Configuration and observed transitions must be visible in diagnostics.

Halcyon/Tapestry response order: suspend disposable hidden buffers; trim caches;
stop speculative/preallocated graphics work; attempt the requested visible buffer
once after actual reclaim progress. Never reclaim semantic terminal transcripts
as if they were pixel caches. No automatic retry storm or eager cache refill when
NORMAL returns. A cancelled async operation may still retain storage until local
retirement: only its actual accounting release counts as reclaimed progress.

The allocation path does not wait indefinitely for applications to cooperate.
Kernel reclaim of its own safe caches may be bounded; userspace reclaim is
notified asynchronously. If admission still fails, return a precise error and
preserve the existing workspace. Existing lazy private-page fault OOM policy is
unchanged in this arc; we do not claim fallible malloc handles every later page
fault. No swap, global OOM victim selection or implicit privilege elevation.

### What the compositor holds

Read from the code on 2026-12-25, for the response order above. Besides the surfaces of its clients, each
of which its client's voucher pays for, tapestryd keeps:

- the screen, one buffer of the display's size, for as long as the display has that mode;
- the save scratch, into which an upload copies the pixels a card and its effects are laid over
  (`fx_save`), from the first card on;
- a displaced generation of a surface, until the next frame of that surface is complete;
- its heap, which gives back what is free by itself.

It has no glyph cache: menus and chrome are drawn by their clients.

**The scratch is small and whole from the start** (S29-513). It was a region of the display's size whose
pages came by faults and stayed: one dialog, whose backdrop covers the display, committed 3.9 MiB at
1280x800 and 31.6 MiB at 3840x2160 for good, charged to the compositor and not to the session whose card
it was, and a fault that finds no memory ends the program. An upload lays the card over the pixels it
carries and takes it off again, and `overlay_plan` is exact for any rectangle, so a tall upload goes in
bands of 128 rows with one flush at the end. The scratch holds one band and the blur's margin above and
below it, 1 MiB at 1280 and 4 MiB at 3840 as the allocator rounds it, all of it taken when it is made. A
card there is no memory for is refused before anything changes.

**Hidden windows of programs that do not take part keep their buffers** (S29-514). Only the terminals
of Halcyon ask for suspension (TAPESTRY-STORAGE). The picture viewer, Aurora and every SDL program hold three
buffers while hidden, 11.7 MiB each at 1280x800, on the account of the session.

## 9. Graphics admission and error reporting

Before creating a new generation, calculate checked stride x height x buffers,
rounded backend backing, mapping metadata and temporary old+new overlap. Reserve
that actual peak; do not assume "two 64 MiB generations" describes every desktop.
A backend can negotiate a supported layout/buffering count, but silently lowering
image quality or changing presentation guarantees is not an allocator decision.
Keep the old displayed generation if a replacement cannot be funded. A confirmed
hidden generation can be retired before replacement, using TAPESTRY-STORAGE.

For scale: three tightly packed 1280x800 RGBA buffers are 11.72 MiB; three 3840x2160
buffers are 94.92 MiB, before stride/allocator overhead. These are calculations,
not runtime qualification. Today's 64 MiB-per-weave limit means a single such4K
triple-buffer weave is still inadmissible even after replacing 128 MiB aggregate
policy. Split/per-buffer objects or a larger backend envelope is a subsequent
explicit graphics contract, not a hidden consequence of this proposal.

New versioned fallible allocation/map APIs return a structured outcome with
request ID, resource class, rounded requested amount, available amount, limiting
account (scoped identifier) and one of: AccountLimit, RetentionLimit,
PhysicalPressure, ContiguousUnavailable, DeviceBudget, MetadataLimit,
UnsupportedLayout, PermissionDenied or StaleGrant. Legacy APIs retain their
return shape. Do not implement a race-prone per-Proc "last error" shared by threads.
Halcyon turns these into a concise notice and an explicit retry; no content or
cross-user usage leaks into diagnostics. Query includes retained-after-exit and
awaiting-device-release bytes so invisible retention is explainable.

## 10. Migration and verification

MM-0: ratify account/voucher/pressure contracts and ABI mirrors. Document the
whole holder inventory and allocation classes; record source tests for today's
aliases, partial map, orphan pins and DMA bypass before changing enforcement.
MM-1: durable accounts and exact physical allocation ledger in shadow/diagnostic
mode, retaining128 MiB enforcement. Reconcile actual rounded blocks against buddy
and PG_USER; validate account exit and rollback. No silent policy relaxation.
MM-2: retention claims, vouchers, spawn/RFMEM/exec inheritance and class-aware
allocation; validate shadow counters against an independent reference model.
Activate new accounting only as a coherent set for all affected share paths.
MM-3: pressure snapshots and Halcyon/Tapestry allocation receipts; actual reclaim,
failed reveal/retry, backend generation and physical F10 preservation.
MM-4: remove the 128 MiB constant from the general admission path only after the
new defence passes. Default ceiling derives from capacity; explicit constrained
profiles remain possible. Legacy operations enter the same accountant, never a
bypass. Before activation the old limit stays in force; rollback across a running
machine is not allowed to free existing mappings.

Required tests include aliases/subrange pins/wrapper aliases; mapper and sponsor
exit in both orders; last backend fence after both exit; stale vouchers and
cross-session attempts; duplicate consume; failed multi-block allocation; physical
rounding; concurrent sibling reservations and quota lowering; fork/RFMEM/exec;
full metadata/notification queues ; 1000 reallocate/cancel/reconnect rounds; physical
pool exhaustion versus fragmentation; and permission failure with no information
leak. Check every counter returns to baseline only when the real final holder
releases, and quota is never returned twice. Include model/source mutants for
refund-before-fence, uncharged orphan, alias-double-count and fork-budget reset.

Production gate: multiple users, adversarial retained old generations, resize/
hide/reveal storms, multiple resolutions and actual backend limits, SAK under
memory pressure, service crash/restart and long-run idle/peak footprint. Qualify
QEMU and later Pi separately. ASan/UBSan/SMP follow current repository policy;
host tests alone cannot establish hardware fence correctness or UI usability.

## 11. Ratified choices (October 4)

The operator approved the durable hierarchical accounts, restricted allocation vouchers,
whole-retention-unit charging, capacity-derived unconfined ceilings, explicit
reserve classification, pressure notifications and failure-preserving recovery.
The initial depth 16 and pressure fractions are tunable proposed policy, exposed
rather than disguised as hardware facts. No guaranteed per-user partition,
automatic process termination or broad new imperium capability is proposed.
This is a substantial resource-lifetime implementation, staged alongside the
async work; neither design is claimed implemented by the clipboard prerequisite.

## 12. MM-0 inventory: what holds and allocates today

Read from the code at f44b1d198 (November 3), every call site, by function so
the anchors survive edits. Nothing here is a decision until the operator ratifies
it, except where section 7 already rules. The last column of each table is a
proposal. `kernel/test/test_mm0_holders.c` pins today's four behaviours section 10
names; those tests must turn red when MM-2 changes them, and be changed with it.

Census method and its controls: `burrow_ref(`, `kobj_dma_ref(`, the mapping-count
increment, every struct field typed `struct Burrow *` or `struct KObj_DMA *`, and
every cast to those types. The casts found two holders the field search cannot see,
because their field is `const void *backing` (`struct loom_pool_extent`) or a
handle slot's `obj`. Local arrays such as `pins[]`, `old[]`, `orphans[]` and `drop[]`
carry an existing reference to its release outside a lock and hold nothing new.

### Holders of backing

| Holder | Site | Retains | Charged today | Proposed claim |
| --- | --- | --- | --- | --- |
| Shared-in VMA | `burrow_share_into` | whole object; a cut is refused | `shared_map_pages`, per VMA, so aliases count twice | one retention membership per account, refcounted by alias |
| Other VMA | `vma_alloc` to `burrow_acquire_mapping`; every `burrow_map`, a fork's clone, a cut's tail piece | whole Burrow by mapping count | payer's `page_count` through the charge record, for eager anonymous; lazy per resident page | the space's existing constraint; R claim when the backing is foreign |
| Burrow handle | `handle_acquire_obj` | whole Burrow | nothing | R claim on the holder's account |
| DMA handle | `handle_acquire_obj`; `sys_seat_import_for_proc` for an imported one | whole KObj_DMA | nothing | R claim, by object identity |
| DMA wrapper Burrow | `burrow_create_dma`, one per SYS_DMA_MAP | KObj_DMA | nothing; an owner's map is not shared-in | same membership as the object, never per wrapper |
| Weft share slot | `weft_share_register`, 64 slots machine-wide, owner death reclaims | whole Burrow | nothing | outstanding-grant claim on the sharer |
| Weft binding | `struct weft_binding`, the slot's pin moved at claim | whole Burrow until `dev9p_close` | the mapper's shared-in VMA only | follows the claimant; must exist before the slot's claim drops |
| Loom ring | `struct Loom.ring` | ring Burrow | charge record | ring metadata, requesting account |
| Legacy registered buffer | `struct loom_reg_buffer`, `loom_resolve_buf` | whole Burrow until re-register or `loom_unref` | nothing new | registered-buffer claim |
| Private fixed buffer | `struct loom_private_fixed` extent | whole Burrow until settled | nothing new | registered-buffer claim |
| Private pool member | `struct loom_pool_extent` | whole Burrow until settled | nothing new | registered-buffer claim |
| I-30 per-operation pin | `pinned_buf` at submit | whole Burrow for the operation | nothing | covered by its buffer's claim, section 6's borrower |
| Exec image cache | `image.c`, one handle ref per entry | FILE Burrow | clean-page policy, section 3 | bounded system cache account |
| vDSO | `g_vdso_burrow` | one Burrow for the boot | boot | boot account |
| Syscall and fault temporaries | JIT sync, `weft_share` registration gap, `freq->burrow` | across a lock gap in one call | nothing | none; inside a live claim, never escaping |

The kernel has no type for section 6's queued backend command, CPU composition
borrow or display/GPU pin. Each reaches it as a row above, held by a service. The
production driver is `usr/lictor`; `usr/virtio-gpu` is a probe.

- Display/GPU pin: lictor's `Pin` (`backend/import.rs`) is a DMA handle from
  SYS_SEAT_IMPORT, so it survives its owner's exit, and `allowance_handle_alloc`
  charges nobody for it. It goes on a successful detach, a proven unref that `reap`
  sees retired, an attach proven to have left nothing, or at `Device` drop after a
  GPU reset. Two cases have no way out short of that drop: an UNREF `drain_condemned`
  finds refused on a live engine, which it forgets on the reading that a second
  UNREF of a freed id is harmless, and an unref past the condemned list's overflow,
  which answers Ok and records nothing. This is section 6's "a last-client-unmap does
  not release a backend fence pin", today, with no account behind it.
- Retirement against a busy engine: `gpu_api::admit` parks it first, in the
  connection's one `pending` slot, until every chain has retired, quiescence becomes
  unreachable, or `PARK_BOUND_MS` (30 s, per request). `Device::execute` then refuses
  it on a non-quiescent engine and keeps the pins.
- Queued backend command: a BO's retirement waits on `fences_in_flight`, deferring to
  `warp_pump_retires`. Abandoned work poisons the context, and the backing parks in
  `warp_park_leaked` until vindicated. A surface's own retirement in `release_gen`,
  `retire` and `free_screen` issues its detach and unref, discards both results and
  closes its handle, relying on lictor's pin; nothing retries a refusal there.
  `gl_evict_res` unbinds a display binding and frees nothing itself. `wring_destroy`
  takes the slot and unshares, then a host3d ring goes through `retire_host3d_ring`,
  a guest ring through `resource_unref`, unmap and close. Lictor's pin outlives both
  until `reap`.
- Client gone: `retire_conn` calls `retire`. `reconcile` has no client-gone test and
  releases backing only by retiring a surface with a wedged event queue. Its
  `storage_sync` offers a suspend, and only to a hidden, unbound surface.
- CPU composition borrow: the source is tapestryd's own mapping of the weave it
  created or of a GL BO's backing, read synchronously on its main thread, in a present
  and also in repaint, the menu card and readback. Its own `retire` runs from the same
  loop, so it cannot land in a read, and it unmaps and closes last. A client's exit
  or unmap can land mid-read on another CPU, and tapestryd's mapping keeps the pages
  (I-7's rule, not separately traced here). So it is section 6's borrower inside a
  live claim, and that claim is tapestryd's.
- Displaced generation: parked by tapestryd while it is still scanned out.

The RPC to lictor blocks with no deadline: `Client::call` reads its reply on a plain
fd, and the kernel clears the connection's deadline after the handshake. A caller
keeps what it holds across the call: `attach_backing` holds one of Weft's 64 share
slots, and `release_gen` its mapping and DMA handle. A retirement in lictor's park
therefore stops tapestryd's main thread, which is GPU-DESIGN 4.5.15's stated price
during a stall. The seat worker has its own client and seat requests are always
admitted, so SAK is not behind it. An abandoned fence raises that price with no bound
on its count: OPEN-BUGS 2026-11-03T11:53Z.

Not yet traced here: the kernel half of the mapping-count rule for the CPU borrow, and
`wbo_retire`'s RPCs.

### Allocation classes

Pages charged to the capacity pool (`alloc_user_pages`, PG_USER): `burrow_create_anon`,
lazy commit and pagemap nodes, the COW and demand paths in `arch/arm64/fault.c`,
user page tables (`user_table_alloc`), JIT commit. They stay ordinary, with the
requesting account as sponsor; an exempt caller keeps its exemption until section 7's
reserve guard replaces it.

Raw `alloc_pages`, outside the pool:

| Site | Induced by | Proposed class |
| --- | --- | --- |
| `dma_create_body`, weave | Tapestry: each surface's create, reweave and resume, each screen, and the pages the compositor probes the device with; a mode preflight, closed at once | ordinary, voucher-funded; a screen and a probe from the operating budget, section 5 |
| `dma_create_body`, GPU BO | Tapestry: client BOs and guest-blob rings; the probe pages of a client's context | ordinary, voucher-funded; without a voucher the pool is asked as for a program (section 17) |
| `dma_create_body`, plain: rings, event and packet pools | lictor, netd, nocturned, stratumd's virtio-blk (`bdev_thylacine.c`), at start-up; sizes fixed | critical device, each driver's operating account; no client can grow them |
| `dma_create_body`, plain: lictor framebuffer | one per screen, w x h x 4 | display operating budget, section 5 |
| `dma_create_body`, plain: lictor cursor | first cursor request, once, fixed size | display operating budget |
| `kstack_alloc` | every thread; bounded per Proc | metadata, requesting account; a thread that cannot pay is refused at create |
| `proc_pgtable_create` | every address space, one L0 page | metadata, requesting account |
| `mm/slub.c` slabs and large allocations | everything | metadata; existing bounds, then charged membership records, section 3 |
| `file_demand_page_cluster` stage | a file fault; freed before return, falls back to one page on failure | transient ordinary; must never draw on the reserve |
| `virtio_virtqueue_create`, `random.c` pull page | kernel virtio-rng at boot | boot account, critical |
| `gic_its.c` tables, `kpage_alloc` | ITS bring-up | boot account, critical |
| `mmu.c` L2 and L3 demotions | boot's `mmu_pagemap_directmap`. A thread's kstack guards reach the same walker from a user spawn, but the boot pass has already made every zone entry a table, so the walker returns early and allocates nothing. No other caller found. | boot account, critical |

HOSTMEM (`burrow_create_hostmem`) is a PCI BAR extent and allocates no RAM: its own
class, section 7.

### What the four pins showed against this document

Section 10's "partial map" is narrower than a client's pin. A shared-in cut is
refused, so a client holds and pays for the whole object. Only an owner's own DMA
map, placed inside the burrow window, can be cut down to one page while retaining
every page; outside the window a hardware map detaches whole. The charge today is
none in either case, which is the defect the retention unit closes.

## 13. The voted interface

Operator votes 47 and 48, November 3. Section 4's proposal stands except where this
says otherwise.

**One operation on a typed handle.** `SYS_ACCOUNT(handle, op, rec_va, rec_size)` is
one syscall number, taken when the layout below is reserved in code. It works on a
`KOBJ_ACCOUNT` handle or a self selector for the caller's own account, so an
application needs no handle to query or to be charged. A file tree was the other
candidate, and Plan 9's idiom. It lost because a path can name an account, which
section 4 forbids, and because all-or-nothing limit changes and structured outcomes
would become parsing, with the allocation path still needing a binary call.

A read-only `/proc/<pid>/account` gives the shell and diagnostics a text view, under
the /proc gates. It confers no authority, and nothing may parse it to decide policy.

**Pressure through poll.** `poll` on the handle replaces section 4's ACCOUNT_WATCH.
Section 8's rule, read the snapshot after registering interest, is then poll's own.

**A program may watch its own account.** Operator vote 5 of December 26. Only the maker of an
account holds its control, so a desktop session could not wait on what it is charged to.
`ACCOUNT_WATCH`, through the self selector only, answers with a handle that a program can query
and poll, and nothing else: no limit, no child, no voucher, and nobody is born under it. Its
record is the header alone, which comes back with the account's incarnation, for a query through
a handle has to name it. The same vote puts the room of each class in the query's record, since
the tightest class says nothing of the others. Section 18 has both.

**A voucher is bound to one connection.** There is no voucher handle. The client
calls `VOUCHER_CREATE` naming its end of a /srv connection and receives a
non-repeating 64-bit id, which it sends in band on the service's protocol. The server
calls `ALLOCATE_FUNDED` naming its own end, and the kernel checks that the two ends
pair and the id has funds left. The id alone grants nothing, the server cannot pass it
on, and connection death returns what is unspent, as section 5 requires. Handles
cannot move between Procs today (`handle_transfer_via_9p` is named in comments and not
built), and this needs no such path. Genode's session funding has the same shape:
quota travels with the session.

The layout, to be pinned with `_Static_assert` and mirrored in libthyla-rs:

```c
struct account_rec_hdr { u32 version; u32 size; u32 flags; u32 pad; u64 incarnation; };
enum { ACCOUNT_QUERY=1, ACCOUNT_CHILD=2, ACCOUNT_SET_LIMITS=3,
       VOUCHER_CREATE=4, VOUCHER_CLOSE=5, ALLOCATE_FUNDED=6, ACCOUNT_WATCH=7 };
enum { CLASS_ALLOC=0, CLASS_RETAIN=1, CLASS_META=2, CLASS_DEVICE=3, ACCOUNT_CLASSES=4 };
struct account_class { u64 used, reserved, limit; };
struct account_query {
    struct account_rec_hdr h;
    u64 generation; u32 level; u32 limiting;
    u64 headroom, reclaim_target, retained_after_exit, awaiting_device;
    struct account_class c[ACCOUNT_CLASSES];
};
struct account_outcome { u64 request_id; u32 cls; u32 reason; u64 requested, available, limiting_account; };
```

`flags` is zero and `incarnation` is the expected account or object, with 0 for self.
Amounts cross the boundary in bytes, with checked page rounding inside, per section 4.
`ACCOUNT_SET_LIMITS` carries the whole class vector, so all-or-nothing is the record's
shape. `reason` takes section 9's nine values, 1 to 9 in that section's order, so a
record never filled in names none. `level` is 0 NORMAL, 1 WARNING and 2 CRITICAL, and
`limiting` is the class that is tightest. The self selector is -1, since no handle is
negative.

`SYS_ACCOUNT` is 140, reserved at MM-0 and given its dispatch arm at MM-1. Linux's 140 is
setpriority, which has no row, so a Linux Proc takes ENOSYS before the native switch,
reaches no account operation and is charged without one. The kernel's `thylacine/account.h`, libt's
`thyla/account.h` and libthyla-rs's `account` are held to one byte record by
`tools/test-account-abi.py`. Records for the operations other than the query come with
those operations, and the version and size fields are what lets them.

**A child account's control stays with the Proc that made it.** Operator vote 58,
November 4. Any Proc may `ACCOUNT_CHILD` its own account through the self selector and
receives a `KOBJ_ACCOUNT` in its own handle table. The kind is non-transferable, like
Loom, and fork does not copy it. The Proc names that handle in a new `SPAWN_EXT_ACCOUNT`
tail on spawn's record, and the new Proc is born under that account. A Proc's account is
set only at birth and never changes. `ACCOUNT_SET_LIMITS` needs the handle, so nobody
adjusts their own account. Login makes the session's child and holds its control, and
joey makes the resident services'. Each level subdivides what it has, so authority only
narrows, and no handle crosses a Proc boundary. Genode's quota trading has this shape:
budget flows down the parent chain, with no ambient id. Each account pays META, and a
Proc's breadth is bounded by its handle limit while its handles hold them; depth is
section 6's sixteen.

If the creator exits, the limits it set stay and nobody can change them. Halcyon settings
that adjust a session go through login, or wait for a transfer path. Two other routes
lost. Adding the kind to spawn's descriptor array moves it to the transferable side of
I-4 and I-5, widens fork's copy unless it is special-cased, and changes what
`specs/handles.tla`'s partition means. Waiting for `handle_transfer_via_9p` would hold
MM-2 behind a large path nobody has built.

**A sandbox reads its own chain.** Operator vote 59, November 4. The query reports the
caller's account and what bounds it from above, up to the nearest limit. Until sessions have child accounts that
chain is the root, so a Proc with no `/ctl` reads machine totals, and other sessions'
allocations and thread creations show as steps. It reaches no address, lock or per-key
data. Giving sessions children narrows this to the session's. No capability gates the
query and its figures are not coarsened, because a program should be able to ask its
budget rather than find it by allocating until refused. A sandbox that should see less
is given its own child with a limit in every RAM class, and then sees only itself.

**The query stops at the nearest limit, per class.** Operator vote 65, November 4. It reads
no further up than a class's nearest limit, and reads the pool only for a RAM class that met
none on the way to the root. Device storage has no pool, so leaving it open reads nothing of
the machine's RAM. A child with no limit still reads the chain, and a limit in one class
stops that class only. So `headroom` can overstate the room on a nearly full machine, and
the refusal at allocation is what tells the truth. A refusal reads every ancestor and the
pool, whatever the query showed. This is cgroup v2's model, where `memory.max` and
`memory.current` report no machine figure. The counter behind account incarnations stays a
small machine-wide channel either way.

**What a funded allocation returns, and where a map is charged.** Operator vote 77,
November 6. `ALLOCATE_FUNDED` returns a `KOBJ_DMA` only, since every allocation a session
induces in a service is one; the record's version and size leave room for a Burrow class
later. Retention is charged inside `burrow_share_into`'s callers. Section 4's
MAP_ACCOUNTED is not built: a legacy map would pass around an optional operation, and
section 10 allows no bypass.

## 14. MM-1 as built

Section 10's first step: durable accounts and an exact physical ledger, watching only.
The 128 MiB limit and the capacity pool decide everything they decided before.

**MM-1a and MM-1b, booted:** the account tree, every Proc's account, a sponsor on every
pool block and DMA block, thread pool pages as `CLASS_META`, and a test that the ledger
equals the pool to the page across every allocation since boot.

**The ledger takes no lock.** Section 6's transaction lock is for reservations, and its
rule is that no account lock is taken under Burrow, VMA or driver locks. An allocation
lands under `as->lock` in a fault, so a physical charge is a walk of relaxed atomics up
an immutable parent chain. MM-2 keeps that for the settled charge and adds the lock for
the reservation before it. A shadow counter can be read a moment out of step with the
pool; nothing decides on it yet, and MM-2 must not decide on a raw read of it.

**A sponsor rides the block's head page,** in a union with `slab_cache`, so `struct page`
stays 48 bytes. `free_pages` is the one way off, as it is for the pool. Each block holds
a reference to its account, which is what makes section 4's orphan rule true without
any list of orphans.

**The requesting account pays,** which is the current thread's Proc's. File pages and the
map nodes that index them take a static system cache account on both fault paths, section
3's rule. A thread's pool pages
are charged to its payer and remembered on the thread, because its reaper runs in another
context.

**A broken pairing does not stop the kernel,** because at this stage nothing depends on
the ledger. It is counted, and the test runner reddens the test it happened under. Section 16's
step (e) is the first decision to read the ledger, and it stays so: a figure that is too low lets an
account keep more than it should, which harms no memory, and a machine that stopped for it would give a
program that found such a path a way to stop it.

**`ACCOUNT_QUERY` takes the self selector or a `KOBJ_ACCOUNT` handle.** Any other handle is
`-EBADF`. The voucher operations are section 17's. An incarnation that is another
account's is `-ESTALE` (operator vote 76), so a caller can tell a number closed and reused
under it from a malformed record. 0 on a handle is `-EINVAL`: 0 is the self selector's word.

`used` is the account's and its descendants', in bytes. `CLASS_RETAIN` is charged by the claims of
section 16, and nothing charges `CLASS_DEVICE` yet. `limit` is a class's nearest limit, the account's own or an
ancestor's, which is what bounds it. A class that meets none reads section 4's default: the
pool for a RAM class, and all ones for device storage, which has no budget yet. `headroom` is the
least of each class's room at its nearest limit, or at the root when it meets none, and the
pool's own room when a RAM class met none, floored at zero. The pool's room is its size less what is
taken of it, and a page that a kernel cache would give back is not taken (section 18). For `CLASS_ALLOC` that
room is all there is to ask at the root. Each page of it on the ledger is in the pool too, or no pool paid for it:
drivers' DMA, which comes out of the kernel's reserve. `limiting` names the class of the
tightest of those rooms, and `CLASS_ALLOC` when that is the pool. `generation`, `level` and
`reclaim_target` are section 18's; `retained_after_exit` and `awaiting_device` are still zero.
The header is read once and the whole record then written, so a peer thread
cannot steer a check, and a fault on the way out may leave a part-written record, which
`-EFAULT` tells the caller not to trust.

**`/proc/<pid>/account` takes `sched`'s posture:** 0400, owner or `CAP_HOSTOWNER`, and it
reads through a dump seal. Section 13 says only "the /proc gates". What a session holds
is another user's business once sessions have accounts, so the stricter of the two
postures was chosen, and it can be relaxed without breaking anything. It renders the same
fill the call returns. `/ctl/memory` gains `ledger:` and `unpaired:`. Pages of the pool that are set
aside because a device may still write there (BOARD-MEMORY-DESIGN.md) are on no account; `ledger:` counts them
all the same, since the pool does and nobody gets them again.

**A wrong order is visible.** The ledger refunds the block's own order and the pool the
caller's, on purpose: if both took the caller's, a block freed at the wrong order would
leave them equal. It is also counted in `unpaired`, with a refund past zero and an account
dying charged. Section 10's reconciliation walks the frames in a test, so the ledger is
held to the blocks that exist and not only to the other counter.

**`headroom` can read low, and high.** `CLASS_ALLOC` counts DMA blocks outside the pool, and
its limit is the pool, so a class's room can reach zero while the pool has room and allocations
succeed. And an account with limits of its own does not read what is above them, so its room
can exceed what its ancestors or the pool have left. That is honest for a figure that decides
nothing. MM-2 must not admit on it, and critical device DMA stays outside the pool even after
section 7's routing.

**MM-1c gives sessions and resident services accounts of their own (votes 58 and 59);
booted.** `ACCOUNT_CHILD`, on the self selector or a handle, subdivides
that account and returns a `KOBJ_ACCOUNT` handle. No handle crosses a Proc boundary: the
kind is its own non-transferable partition, so it has no dup, fork does not copy it and
spawn's descriptor array refuses it, and an exec closes it whatever its flag says. A
`SPAWN_EXT_ACCOUNT` tail names the handle and the account's incarnation, as an operation's
record does, so the child is born under the account the caller meant, and gives the child no
control of it. `ACCOUNT_SET_LIMITS` needs the handle and refuses the self selector with
`-EACCES`, so nobody adjusts the account they are charged to through any handle. A debugger was
the one other way to reach a holder, since the owner axis compares capabilities and cannot see
a handle; since limits refuse, `ACCOUNT_CHILD` seals its caller against one (section 16, step
(e)). If the creator exits, the limits stay as they are and nobody can change
them; a Halcyon setting that adjusts a session goes through login or waits for a transfer
path.

**Login makes the session's account before it binds the home,** and a failure refuses the
login. The home proxy, `aurora-push`, the shell and `halcyond` are born under it. Joey makes
the resident services' account before its probes, and a failure is fatal. Corvus, `stratumd`,
ptyfs, diorama, the console renderer and the warden are born under that one, and so is
everything the warden binds: Lictor, tapestryd, netd and the other drivers.

**An account costs its parent one page of `CLASS_META` and the pool one page,** as a thread's
slot costs a whole page, so a table of handles to empty accounts is a bound on the pool and
not a hole in it. An exempt payer is counted and never refused. Both come back when the last
reference goes, and a last reference can be a block's, so `account_unref` now frees the slab
object and uncharges the pool from inside `free_pages`. Past depth 16 is `-ENOSPC`, no pool
or memory `-ENOMEM`, a full table `-EMFILE`, and a fault writing the child's record closes
the handle and returns `-EFAULT`. The call returns the handle, and `created` in the record is
the child's incarnation.

**Limits change whole or not at all.** Each is rounded down to a page.
A limit above any ancestor's ceiling is `-EACCES`, every class against every ancestor under
one hold of the tree lock, before any is written. Lowering one below current use is allowed,
and a child above a lowered parent keeps its figure, so a refusal has to read every
ancestor. `ACCOUNT_LIMIT_NONE`, all ones, clears one. A limit shows in the query's `limit`,
`headroom` and `limiting`. What it refuses is in sections 16 and 17.

**What a query shows now.** `used` is the session's or the services' and their descendants'.
Neither has a limit today, so `headroom` reads the chain and the pool, and a session's steps
show in it from anything else on the machine. A sandbox inside a session sees its session's
figures, and with a limit of its own in every RAM class it sees only itself (vote 65). Nothing
gives one such a child yet. What a diorama Proc reaches, measured on this branch's merged tip
(418dbcf6c, viv-run, 2026-11-09): its query answers 0 at level 0 with nothing limiting, its
headroom is the session's chain and the pool (1.74 GB of a 2 GiB machine), and the total it
reads is the machine's (2097152 kB, which viv-run checks against `/ctl/memory`'s pages). A
container sees its session's figures, as vote 59 left it, until one gets limits of its own.
Polling the kind is section 18's.

## 15. A count class: 9P fid slots (FT-3; votes M77 and M88)

ARCH 21.12 charges each 9P fid slot to the binding Proc's share and to that Proc's account. The
account keeps the count beside its four classes as a figure in other units: slots, not bytes,
no part of the pool or the physical ledger. It is charged when a walk reserves a slot and
uncharged at the Tclunk's build, a walk the server refused, a take-back, or a hand-over of the
fid to the kernel. The slot's record holds a reference on the account, so a fid that outlives
its binder -- a fork chain's -- stays counted against it, and an orphan account stays charged
until its last slot goes (section 4's rule). A parent's figure is its subtree's sum, as `used`
is. An exempt Proc's slots are counted too, though no share counts them (vote M96, 2026-12-15):
the account watches every payer, and an exempt one is counted and never refused, as in section
14.

Like every class before MM-2 it decides nothing (vote M88, 2026-12-14). `ACCOUNT_QUERY` shows it
in version 2 of its record (vote M97, 2026-12-15), which the header's version and size fields
allow (section 13): version 1's 168 bytes followed by one `struct account_class` for the slots,
192 bytes in all. Its `used` is the slots of the account and its descendants, `reserved` is 0,
and `limit` is `ACCOUNT_LIMIT_NONE` until FT-3b. A caller of version 1 gets the 168-byte record
it knew. The kernel's header, libt's and libthyla-rs's carry both versions, and
`tools/test-account-abi.py` freezes both. Its ceiling refuses from FT-3b, which needs the
holders of an account handle sealed, as they are since section 16's step (e); its default and its errno are decided then. Until then the figure shows which session
holds a shared table's slots, and I-32 records the two residues the ceiling will close.

### A mount that opens its service again needs room for two sessions

The session of a server that has died is held by its mount until the new one is there: the mount
goes on naming something at every moment, and the dead client may still have callers on their way
out. So its price (`p9_session_charge`, about 24 pages of `CLASS_META`) and the new one's stand
beside each other for that time. An account whose limit has room for one of them only gets ENOMEM
on every path through the mount until it has more, or until the mount is taken away. The refusal
costs the server nothing: the price is asked before the connection is published
(`srv_again.no_room_is_no_connection`).

## 16. MM-2a: the retention claim

Section 10's MM-2 in five steps, each a chunk of its own: (a) the claim itself, with no
holder calling it; (b) a claim at every row of section 12's holder table; (c) vouchers; (d)
inheritance and a COW fork's pre-admission; (e) the refusal. (a) to (d) watch, as MM-1 does.
(e) turns the refusal on for all share paths at once. It does not retire `shared_map_pages` or the
per-Proc count of held objects: section 10 removes the 128 MiB constant in MM-4, after the
activation gates, and until then both stand beside the accounts. No step before (e) changes what a
program can observe, but for `CLASS_RETAIN` in a query.

### Holders since section 12

Counted again on December 24 at 0d9ba435c, with section 12's census. B-4 added three, and B-3k a fourth, counted when the two were merged:

| Holder | Site | Retains | Charged today | Proposed claim |
| --- | --- | --- | --- | --- |
| Waterhole | `struct waterhole.memory`, from its size to its last descriptor | whole Burrow | the per-Proc held count, once per object and Proc | R claim for each Proc's account that has a descriptor, as a DMA handle's |
| Unclaimed offer | `struct offer_box`, until claimed, withdrawn or shut | the offered file, so its object | the maker's held count | the maker's claim, kept until the receiver's exists |
| Hypha queue | the end that reads it | its pages, from the user pool | the held count of a Proc with that end | R claim, as a waterhole's |
| Members of a union | `struct union_snap`, from the open of a union's directory to its last descriptor | the list and two Spoors a member, as pages (`union_list_pages`) | the held count, once for each file and table | R claim, as a waterhole's |

`waterhole_memory` and `hole_io` take a reference across one call, section 12's last row.

The queue was first put down as `CLASS_META`, because nobody maps it. But its maker's account
already pays for its pages as the blocks they are, and whoever holds the end keeps them after
the maker has gone, which is what R measures. The held count can later go only if everything it
counts has a claim.

### One record per object, one membership per account

A **unit** is the kernel's record of one retainable object: its size in pages, fixed at the
first claim (section 3: a shared object does not grow), and its memberships. An object points
at its unit; a DMA wrapper Burrow uses the unit of the DMA object below it, so two wrappers
are one object, as section 6 asks.

A **membership** joins one unit to one account and counts the claims under that account. A
claim adds one to the membership of the holder's account and of every ancestor. An account is
charged when its count leaves zero and refunded when it returns there. So a second handle, or
a mapping beside a handle, costs nothing more, and a parent's figure is the union of what its
subtree retains without anything having to compute a union.

A holder that can be asked for its object when it lets go stores no claim: its container
names the account, a handle table its Proc's, a share slot its owner's. A Proc's account is
set at birth and never again, and `RFMEM` children inherit it, so an address space has one
account from its first Proc to its last.

A **hold** is a claim that is stored, named from birth and counted. Several references that
end apart, in no order, and in places that may take no account lock, share one: the pieces of
one mapping, a registered buffer and the operations still using it. The last to go settles it.

### The unit outlives the object

Section 6 wants the reference dropped before its claim is released, and the last reference
frees the object. A claim that lived in the object would then be refunded through freed
memory; one refunded first would leave an instant in which the pages are held and nobody is
charged. So the unit is an allocation of its own with a count: one for the object, one for
each membership, one for each claim being settled. Dropping is three steps, and the order is
the point:

1. name the claim: take a reference on the unit, which the object's own keeps meanwhile, so
   this needs no lock;
2. drop the object's reference, wherever that must happen and under whatever lock;
3. settle: under the tree lock, take one from every membership on the chain, refund those
   that reach zero, and let the unit go.

A unit is made at an object's first claim and not with the object, so private memory, which
nobody else can hold, costs nothing. The object's own reference goes with it, under whatever
lock it dies.

A holder's own claim keeps the unit by its membership, so for a settle the reference a name
takes looks spare. Two others stand on it. An offer's claimer makes its claim from the name of
the maker's (step (b) below), and by then the maker may have settled and the file have gone. And
a path that forgot to claim is then counted as unpaired, where without the reference its settle
could read a freed unit. `specs/retain.tla` shows both.

Shared objects do not grow (section 3), and nothing that can grow is claimed: a Loom buffer and a
Weft ring are memory of a fixed block, and a reservation is neither. A claim on an object whose size
has changed since its first is therefore a kernel fault and stops the machine.

### Taking a claim

Before the first lock, `retain_prepare` sets aside one unit and one membership for each level
of the caller's chain, at most ACCOUNT_MAX_DEPTH. That is the only step that can fail for want
of memory. `retain_take` then runs under the tree lock, allocates nothing, uses the spares it
needs and leaves the rest to be freed outside. The claim stands before the reference is
reachable; if the operation fails later, it is dropped by the three steps.

The tree lock is a leaf and nothing takes it under a Burrow, handle-table or driver lock, nor under
an address space's but for the charge of step (f) (section 6). Step 3 runs outside those locks too.
An unmap drops its references under `as->lock` and learns only there which mappings go, so it cannot
name their claims first. So a mapping carries its hold in its own descriptor, and a cut's tail piece
shares it, which is why a mapping's claim is a hold at all. Only a mapping that can have a claim has
room for one: `vma_alloc` asks whether the Burrow has been claimed, and the claim is taken before
the mapping is made. What a removal leaves to be done after the unlock is one record of the
remover's own, `struct vma_dead`: the Burrows that lost their last mapping, and the holds that did.
`vma_dead_finish` frees the first and only then settles the second, giving the CPU away as it goes.
A thread that helps a long unmap has a record of its own for the piece it takes. A claim and the
Burrow that died with its mapping are in one record, so nobody settles the last claim while another
is still freeing the pages, which would be step 3 before step 2. The unmap waits for its helpers, so
its program finds both done. (The first form of this was a list in the address space, searched by object at each removal.
It cost half a second under `as->lock` for 32768 mappings, and it had to say whose each owed hold
was.)

The memberships of a chain are found in one walk of the unit's list, which holds one entry for each
account on the chains of its holders. That is as long as the number of Procs sharing the object in the
worst case, under one lock. Section 6 asks for a measurement before finer locking. It is owed.

### What must hold

- **No uncharged holder.** While a reference that can prolong the object's life exists outside
  one kernel call, the holder's account and its ancestors have a membership.
- **Once per account.** An account's `CLASS_RETAIN` is the sum of the sizes of the units it has
  a membership of, whatever the number of claims.
- **Refund last.** An account is refunded only after the reference has been dropped.
- **Paired.** Counts never go below zero, and a unit whose object and claims are gone is freed.

Section 10's mutants, for the model and for the source: the refund before the drop, a claim
left behind by a dead holder, an alias charged twice, a fork whose child starts from zero; and
two of this section's own: a claim kept in the object, and a chain charged only at its foot.

### Step (b), row by row

| Holder | Claim | State on December 24 |
| --- | --- | --- |
| Shared-in VMA, waterhole mapping | hold in the mapping (`struct StakeVma`, which `struct KeyedVma` begins with), its Proc's account | written |
| Own DMA map | the same, by the DMA object's identity | written |
| DMA handle, imported or created | `handle_alloc`, or `handle_claim` before a narrowed driver's commit, to `handle_release_owner`; one for each slot | written |
| Weft share slot | the sharer's, from `weft_share_register` until the claimant has its own | written |
| Weft binding | hold in the binding, the mapper's account | written |
| Loom registered buffer, private fixed buffer, pool member, per-operation pin | one hold for each table entry, which the operations share | written |
| Waterhole and hypha descriptors, a union's directory, unclaimed offers | one for each file and table, on the events of the held count: the file's first slot in the table, and the last slot or offer to let it go | written |
| A fork's copy of a table, an endowed child | one for each file, on the child's account, before the child can run | written |
| Shared anonymous memory in more than one space, an eager read-only block that a fork shares | none: both spaces are on the account that pays for the pages (step (d)) | none |
| Burrow handle | no call makes one; its first maker owes it | none |
| Exec image cache, vDSO, file pages | none: the system cache account pays (section 3) | none |
| Device window (`HOSTMEM`, `MMIO`) | none: no RAM (section 7) | none |

A file's Dev says through one hook, `Dev.held`, how many pages it keeps and where the claims on
them are, so the held count of I-32 and the claims cannot disagree about either. A waterhole's
claims are on its Burrow: a process that has a descriptor and a mapping pays once. What the open of a
union keeps has nothing to do with the Dev of the directory it was opened on, so `slot_retainee` adds
it, for a file whose Dev keeps nothing of its own.

A process that claims an offer pays before the offer's maker stops, and it may hold nothing yet
when it is asked to. It therefore looks at the offer twice. The first look, under the locks,
names the maker's claim on each file, which keeps the unit though not the file. Claims of its
own are made from those names under no lock (`retain_from`). The second look finds the same
offer at the same end again, by its number, which no box uses twice, and installs; if the offer
or the end has gone meanwhile the new claims are settled and the call says so. The release of
an offer can outlast its maker's process: the maker's claims keep its account until then.

A reaper's zero Burrow, which a binding pins in place of a dead server's buffer, has no claim:
it is the client's private memory, and unmapping it frees its pages whoever pins it.

### Step (d): what a fork needs

Nothing new to pay, which took reading to see. A Proc's account is set at birth: the parent's, or for
a spawn the one its record names. So a fork never leaves its account, and `RFMEM` never leaves
its space.

What a fork can share is memory that its own account already pays for. A page's sponsor is the
account of whoever faulted it, and it stays that until the page is freed, whichever of the spaces goes
first. A claim on the same account would say again what `CLASS_ALLOC` says, at the largest
size the memory could have and not at the size it has. A program with a large sparse
`MAP_SHARED` region could then not fork. Memory of another account reaches a space through
`burrow_share_into`, a DMA map or a waterhole's map only, and a fork refuses to copy a space with one.

What the child holds of others' it holds by its handles, and those claims are made before it can run
(step (b)), for a fork's copy of a table and for a spawn's endowed descriptors on the account the child
was born under. A refusal there fails the fork whole. A copy-on-write page costs the account nothing until
a write copies it, as section 4 says; the space's own page budget counts it at the fork.

**What this stands on.** `burrow_share_into` admits eager anonymous memory, two DMA kinds and device
windows, all of a fixed size. If it ever admits lazy memory, that needs a claim at the memory's largest
size, and `burrow_lazy_extend` must then refuse to grow what has one: `retain_take` stops the
machine on a size that changed.

### Step (e): the refusal

A claim is refused before anything changes, under the one hold of the tree lock that would make it.
Every account of the holder's chain that does not pay for the object yet is asked for room under its
limit, and one that has none refuses the claim for all. An account that pays already is not asked:
another handle or mapping costs it nothing, also when its limit has been lowered below what it keeps
(section 4: existing memory remains valid, net-new claims are refused).

An account on which nobody set a limit is not asked, the root as little as a session. Each account
counts an object once, so the root keeps what exists and has nothing to refuse. The pool's size, which a
query shows there, is no measure of it: device memory outside the pool is in the figure too, and a
driver's new buffer would be refused while the reserve that it comes from is free. The pool's free room
is not asked either. A claim takes no page: it says who may keep pages that exist, and a client must be
able to map a buffer it was given on a machine that is nearly full.

A caller sees what it sees for want of memory, `-ENOMEM` where it has an errno, and undoes what it had
begun by the same path (section 9: legacy calls keep their shape). A limit that was set binds the
system's programs as well, since there is no root shortcut in the allocation path (section 4).

A server holds every buffer it makes for its clients, so its own account keeps all of them. What
bounds that is what the clients can allocate, by their vouchers or by the budget the server gives a
client that sends none, and not the server's limit, which is there for the case that both fail. That budget counts
what the server still holds: a buffer it let go of and a client maps is the client's, and out of the pool (section 17). A service
that is confined to less than its clients may allocate would refuse one client for what another
holds. Nobody confines one today.

**Whoever holds the control of an account cannot be debugged.** A limit binds only while the program it
is set on cannot have it lifted, and a program born under a child account has its maker's principal and
may have its capabilities, which is all the debug gate compares (I-39). `ACCOUNT_CHILD` therefore sets
`NOTRACE` on the caller and its image before the handle stands. It is one way, as that seal is, and it
outlives the handle. `NODUMP` is not set: a handle is no secret, and reading the holder gives nobody its
use. Section 14 owed this, and section 15's ceiling waits for the same seal.

The seal protects the limit and not the account next to it. A confined program could still debug another
program of its principal that holds no control and is born outside its account, when it had that one's
capabilities, and have it allocate there. So the owner axis of the debug gate asks one thing more: that
the target is charged to the debugger's own account or to one below it (I-39, `docs/DEBUG-FS-DESIGN.md`
section 3.5; operator, 2026-12-25). `CAP_DEBUG` and `CAP_HOSTOWNER` are not bound by it, and the seal is
still what stands between them and the holder.

### Step (f): a limit on what a program allocates for itself

After (e) a `CLASS_ALLOC` limit refused what a server allocates for a program by voucher, and nothing
refused what the program takes itself: its page budget and the pool were asked, its account was not. A
session or a sandbox was therefore confined by address space and not as one.

`account_admit` is the one step: it asks the limits of the whole chain and charges the pages, or
charges nothing. Four places call it, which are all the charges that are not a voucher's or a claim's:

| what is allocated | class | where |
|---|---|---|
| every page of the pool: heap, stack, page tables, map nodes, rings, pipes, large kernel buffers of a program | `CLASS_ALLOC` | `alloc_user_pages_for` |
| a program's own device memory, without a voucher | `CLASS_ALLOC` | `dma_create_body` |
| a thread's stack and slot | `CLASS_META` | `thread_new` |
| the page of a child account | `CLASS_META` | `account_child_as` |

- **Only a limit that somebody set is asked**, at every level, as in (e). A chain without one is charged
  as before, by atomics and with no lock. A limit binds the system's programs as well; what they are
  exempt from is the pool.
- **A class's first limit is announced before it is set.** From the announcement on every charge goes by
  the lock. The charges that looked before are made with preemption off and counted per CPU, and the limit
  is set when each of them has landed. So a limit counts all that was there when it came. Taking a late
  charge back instead would refuse, for that moment, another program's page for which there is room.
- **Used and reserved are held against the limit together, in one hold of the tree lock** with the charge.
  A voucher's reservation and a program's own page cannot both see the last room. Refused at one level,
  nothing is charged at any.
- **The pool is asked last**, since a charge that finds it full reclaims first, which a request past
  somebody's limit should not set off. If the pool refuses, the charge is taken back. While it reclaims,
  another request under the same limit can be refused for room that the first does not take in the end.
- **A refusal is the pool's refusal to the caller**: `-ENOMEM`, or for a page fault what section 8
  leaves as it is, the end of the program.
- **Device memory is asked for whole**, before its first block is allocated and zeroed.

**The tree lock is taken under `as->lock` here, and only here** (section 6's exception). A page fault,
a fork's copy of the page map, the page tables and an attach allocate under the address space's lock. A
fault does not know beforehand whether it takes one page or six (a map node, up to three tables). Set the
most aside, and two threads near the limit refuse each other for pages that neither will use, and a
refused fault ends the program. The tree lock is a leaf: a few loads and adds for at most 16 levels,
interrupts off, nothing allocated and no lock taken inside, so no order can turn round.

**A limit that is set while a charge is on its way.** A class's first limit is announced before it is set,
as said above, so no charge that found none is on its way when it comes. Lowering a limit below what is in use is allowed as before, and net-new
pages are refused from then on.

**What a limit does not bind.** A file's pages and the nodes that index them are the system cache
account's, whoever faulted them in (section 3), and nobody can limit that one: a program under a limit can
still fill the cache, and the pool reclaims it. The same holds for what a user's 9P session caches: the pages
are the system cache account's, and the pool takes them back before it refuses anybody. The session itself is
the attacher's, and a limit binds it. The tables it keeps of its requests and files, at most about 4 MiB, are
on whoever makes them grow, or, where a thread of the kernel's does, on the attacher, and a limit binds them
too. They grow under the client's lock, and the accounts' lock is not taken there (section 6). So where a limit
is set the table does not grow by itself: whoever wants the room lets the client's lock go, has the next piece
made with the limit asked, and gives it to the table. One that is refused waits for a tag, or hears that there
is no memory for a file, as in a full pool. A page that a fork shares stays on the account that
allocated it until the last sharer lets go, so a child under another account pays for its own copy and
not for what it only reads. An exec that replaces a large image pays for both until the old one is
gone, as it does in the pool.

## 17. MM-2c: vouchers

Section 16's step (c), of section 5's contract and section 13's interface (votes 47, 48 and 77).

### The two ends

A client's end is the byte connection it opened, or any file of a 9P session that runs over a /srv
connection. The second is what a program usually has: it reaches a service through its session's
mount and never sees the connection. A session's programs therefore share one, which decides two
things. The number is 64 random bits and not a counter, or one program could name another's voucher
to the server and have its memory spent. And a connection takes 64, which bounds what it costs the
kernel, of which one program may have eight, so that one that forgets to close leaves room for the
others. That does not hold against a program that forks, whose children count for themselves: they can
fill the connection, and the next client gets `-ENOSPC` and goes by whatever the service gives a client
that sends no voucher.

What a program has set aside, over all its connections, is also bounded by its page budget, the
number that confines it everywhere else. A reservation takes no page, and the account it is made on
usually has no limit: a program that may hold four megabytes could otherwise set the whole pool aside
and have every other program's voucher refused. An unconfined program's budget is the pool, as
section 4 has it. Pages drawn and not yet spent count with it; what was spent does not, since the
account pays for a block that exists. So this bounds what is set aside at one time, and not what a
program has had bought for it: that is its account's limit, where one was set. The count is an object of
its own (`struct voucher_maker`), because a server's draw may outlive the program.

The server's end is an accepted connection, and the caller must be the Proc that posted the
service, `SYS_SRV_PEER`'s test. The server allocates for itself only: `ALLOCATE_FUNDED` takes the
self selector, and who pays is the voucher's affair.

### The records

Version 1, the header first, the incarnation the paying account's.

```c
struct account_voucher_rec { struct account_rec_hdr h; s32 conn; u32 cls; u64 bytes; u64 id; };  /* 48 */
enum { FUND_WEAVE = 1, FUND_GPU_BO = 2 };
struct account_fund_rec { struct account_rec_hdr h; s32 conn; u32 kind; u32 rights; u32 pad;
                          u64 id; u64 size; struct account_outcome out; };                       /* 96 */
```

`bytes` is what one object of that size takes: the kernel sets the object's blocks aside, the last
one's rounding included. A client that wants several objects from one voucher asks for the sum of
theirs. `cls` is `CLASS_ALLOC`, the one class a server can allocate from. The outcome is written when
the call is refused, with the pages the object would have taken and the pages that were left.
`limiting_account` stays 0: the server is told why it was refused, and not whose account it was. The
reason `REASON_RETENTION_LIMIT` is always about the server's own account, which would have to keep the
buffer.

### Reserved, drawn, used

`MemoryAccount.reserved[]` is under the tree lock. A reservation looks at every limit on the chain
and is refused past one, from the start, although (a) to (d) only watch: reserved pages show in
every query of the chain, so a reservation nobody could refuse would let any program make the
others read that no room is left.

Then the pages leave the capacity pool, which has its own say (vote 65: a refusal reads every ancestor
and the pool): it reclaims first, and at its size it refuses everybody but the system. They are the
pool's until they are given back, or until the block that took them is freed. A server runs as the
system and its device memory comes out of the reserve, so without this a client could have the reserve
spent for it, which section 7 forbids. What a server allocates without a voucher is
its own cost, and outside the pool, but for a GPU buffer, which is made for a client ("What a program
keeps", below).
While the pool reclaims, the reservation already stands on the chain. Another one under the same limit
can be refused in that time for room that the first does not take in the end.

An account on which nobody set a limit is not asked. The query shows the pool's size there, and that
cannot decide: `used` has the device memory in it that never came out of the pool (section 14), so held
against that size a reservation would be refused while the pool has room for it.

A server's call draws the pages first. They have then left the voucher and are the call's, still
reserved on the chain, so a close cannot take them and nobody else can. A block that was allocated
goes from reserved to used in one hold of the tree lock: between two holds another reservation could
take the room, and the payer would stand past its limit for memory it had set aside. The pages are
spent once the handle stands. What a refused or smaller allocation leaves goes back to the voucher,
or to the account when the voucher has ended meanwhile.

### Who ends one

The maker, by its number and its account; the maker's exit, and its exec, since the number died with
the image; the end of the connection. The object that was paid for stands, charged until it is
freed. Section 5's expiry is these three: there is no clock.

### What must hold

- **Conserved.** What an account has reserved is what its vouchers and the draws from them hold.
- **Within the limit.** Reserved and used together, as far as vouchers move them. What a program
  allocates for itself asks no account, also after (e), which refuses claims and not allocations: its
  page budget and the pool are what refuse that.
- **Out of the pool.** What is set aside, drawn or bought is in the pool's count, once.
- **None after the end.** A connection that has ended has no voucher and takes none.
- **Bounded per program.** What one program has set aside stays within its page budget.

`specs/voucher.tla` has these with nine faults, each red.

### The use: a surface's pixels

A program that has tapestryd allocate a surface's pixels pays for them, by a word on the three ctl
lines that allocate (TAPESTRY.md 18.3a). libtapestry sets aside what the weave takes on the
program's own account, names the voucher in the line, and closes it with the answer. The SDL port's client,
`thyla_tap`, does the same in C, and `tools/test-sdl-tap.py` holds the two to one word and one size. A refused
reservation ends there, and tapestryd does not pay in place of a voucher that does not. A surface that
was to grow keeps the size it has then, and its program goes on (TAPESTRY.md 18.3). The retention claim of the server's own handle and mapping stays on
the server's account for every client's surface; step (e) says what bounds that.

A line that names no voucher gets no pixels (operator, 2026-12-25): it is refused as malformed. So
section 5's rule, that the operating budget is no excuse for unlimited client-selected surfaces, holds
against a program that writes the lines itself too. `alloc_weave` takes the voucher and not an option of
one, so there is no other way to a surface's pixels. The price is that a connection's 64 vouchers
bound more than memory: a session whose programs hold them all opens no window until some are closed.

This half runs in a guest (2026-12-25, aa8229ab9). `tapestry-storage` reads the account of the program
that asks: its window is on it while it has one, a voucher that does not pay gets nothing, and a refused
reservation sends no line. The scenario is red under each of seven planted faults, for the reason written down
beforehand. `ls-gfx-session` is a whole session whose windows are paid for so, with no voucher refused.

### The use: a GPU buffer

The guest memory of a GPU buffer, and of a ring that has any, is allocated by tapestryd too
(`FUND_GPU_BO`), and the line that asks for it takes the same word: `create3d ... <size>` on a buffer's
ctl and `<bytes> <ridx>` on `ring/new` (GPU-DESIGN 4.1). Buffers are many and small, so a client keeps one voucher for its context, draws on it
buffer by buffer, and makes the next when what is left is less than the next buffer takes.

Mesa's client does that (`bo_pay` in `usr/ports/mesa/patches/0026`), with a voucher of one kernel
block, 2 MiB, or of just the buffer when the account has no room for a block. It counts a buffer off
before the answer: a create that the device refused has spent the voucher, one that tapestryd
refused has not, and the answer does not say which. So tapestryd never finds the voucher short, and
the close gives back what was not spent. `tools/test-warp-client.py` runs that client against the
kernel's own `kobj_dma_plan_pages`.

The server's half runs on the Pi's GPU (2026-12-25, e2a8ebddb). `warp-prove fund` reads its own account round every
step: one voucher pays for two buffers and has nothing for a third or for a ring, a wrong word takes nothing, and
the price comes back when the buffer goes and not when the voucher does. It is red when the compositor ignores the
voucher. Mesa pays only once its archives are built again: until then its lines come without the word.

### What a program keeps comes out of the pool

A service is exempt from the pool's size, and the device memory it allocates for itself is not in the
pool at all. So what it makes for a client can come out of the reserve, and a client that maps it keeps
it after the service has let go: a program could have a ring or a buffer made, map it, have the service give up its
side, and ask again, until the reserve was gone. Where nobody set a limit on its account, the 128 MiB
bound on a space's shared memory was all that stopped it, and only one process at a time (S29-701). Two rules since then:

- **A GPU buffer is made for a client.** Without a voucher `SYS_DMA_CREATE_GPU_BO` asks the pool
  as a program would, and its blocks are in the pool while they live. A program that maps none of its buffers
  is held by that too. What the compositor makes for itself without a voucher is a weave, and stays outside:
  its screens, and the pages it probes the device with. Those must be had whatever the programs hold, since a
  compositor without its probes draws by CPU for the rest of its life (S29-706).
- **A program's claim asks the pool.** `SYS_WEFT_MAP`, for a caller that is not exempt, needs the pool to
  be within its size with the ring in it (`capacity_within_size`), after the reclaim that any allocation
  has. A buffer from outside enters the pool then (`kobj_dma_enter_pool`), once. The refusal
  is `-ENOMEM`, with nothing mapped and nothing charged, and a flow without a ring goes by copies. What a voucher paid for
  is in the pool already and is not asked about again: a full pool does not take from a program what it set aside.

So what programs hold, allocated by them or lent to them by `SYS_WEFT_MAP`, never passes the pool's size,
however many of them there are. Two other ways hand memory on, and ask nothing: a waterhole or a hypha that
an exempt service makes and a program then gets by `SYS_CLAIM` or at its birth. No service does that. The first
that does needs the same question there. What a service itself still holds for clients is bounded by its own
tables: netd has 256 flows of 256 KiB, nocturned 16 voices of 32 KiB (a ring of 20 in a block of 32). A host window has no pages of ours; section 20 says what bounds it.

### Owed

The same for a GPU buffer and a ring, whose lines without a voucher are still on tapestryd's account. It
waits for the images: Mesa's archives are built (2026-12-25), and until a program's are the new ones its
lines come without the word, so a refusal would take its rendering away. The test programs send some too.

## 18. MM-3a: a level that can be polled

Section 8's kernel half. A program can wait until the memory it may still have runs short, and
until it no longer does.

**A level belongs to a limit.** Each class of each account has one, and so has the pool. An
account reads the levels of the limits that bound it, each class up to its nearest limit and the
pool where a RAM class meets none, which is what vote 65 lets it read. The answer names one of
them: the highest level first, and among equals the least room. The pool answers as
`CLASS_ALLOC`. The fractions are section 8's: WARNING with less than an eighth of the limit free,
CRITICAL with less than a thirty-second, and each is left when a sixty-fourth more than that is
free. A limit of zero is NORMAL until something counts against it. `reclaim_target` is what would
have to go for that limit to be NORMAL again.

**What a cache gives back is not taken.** The pool counts every page that is charged to it, and of those the
ones that the kernel only keeps in case somebody wants them again: the file pages that the 9P sessions of users
have cached, and the pages of images that no program maps, with the nodes that index them. Before the pool refuses a program it takes these
back, so they are in nobody's way. The pool's level, its thresholds and its room therefore go by the charged
pages less the spare ones, and `/ctl/memory` shows both, `charged:` and `spare:`. Until 2026-12-28 they went
by the charged pages alone. A session that had read much, 85 MiB after one boot and a login, was told of a
shortage that the next request would have ended, and Halcyon answered it by giving up what it could.

- *What is refused has not changed.* The pool still admits by what is charged, and reclaims first.
- *An account's own limit knows nothing of it.* The system cache account pays for these pages, so none of them
  counts against a program's limit.
- *Neither does the root's ledger lessen the room by it.* These pages are on it, and for `CLASS_ALLOC` an account with
  no limit on its way up is bounded by the pool alone.
- *A cache's tables are not spare.* They stay as long as their session.
- *What leaves a cache is spare until it is freed,* and the reclaim finds it until then. An image that has left the
  table and a session that ends give their pages back in steps, and a program that is refused waits for a step
  that is under way.
- *A request is refused when it would not fit though all that is spare were given.* Then no cache gives up a page
  for it.
- *Not every caller can have them.* One that may not make the pool reclaim, such as a cache filling itself under
  a spinlock, is refused while the pool is full of spare pages. It is the caller that can do without.

The other way was to have the caches emptied before anybody is told. It was not taken, because then no
cache could use the last eighth of the machine's memory, which is where a cache does no harm.

**A level is judged when somebody looks,** under the tree lock: by a query, by a poll, and when a
limit or a reservation under it changes. Charges and refunds judge nothing. A judgement leaves two
thresholds beside the count, the use at which the level would rise and the one below which it
would fall. A charge or refund takes no lock: it compares the new count with one of them, and the
one that crosses it takes the threshold down and has the teller called. So a refund, which can
come from any caller of `free_pages`, needs no exception from section 6's rule, and an account
that nobody looks at costs one load a level and is told of once at most.

**The teller is a kernel thread,** asleep until it is called. It wakes everybody who polls an
account, and each looks again. One list serves all accounts, so no list dies with an account. It
walks at most once in 10 ms, whatever flaps, so a program that flaps its own level costs the
others a bounded number of looks. It is called with a wakeup, which is lawful under every lock
except a run queue's. The tree lock stays a leaf: what is told under it is delivered by its unlock.

**A watcher sleeps between two reads.** What is new is told once the last read is 10 ms old, and a
poll that comes sooner ends by itself then. Without that, a program that asks for too much again and
again would keep the one that watches it from ever sleeping, since a poll looks before it waits. A
watcher can still be woken a hundred times a second, by each account that it watches.

**Nobody misses a change.** The count and the thresholds are sequentially consistent, and a
judgement reads the count again after it has put the thresholds up. So a charge that lands beside
a judgement has met the new thresholds or is seen by that second look. A judgement that finds the
level changed tells too, since it may have been made by a program that only asked, while another
sleeps on the change. A refusal is counted before it is told.

The pool has two counts, and they are the halves of one word: what is charged, and what of it is spare. A page that a
cache takes or frees moves both in one step, so at no moment does anybody find it in one count and not in the other: the
pool's level and its room are never a page off, and no request is refused for a page that is on its way back.
A program with no limit on its way up is told that room for `CLASS_ALLOC`. Until 2026-12-30 it was the smaller of that and
of what the ledger left, and the ledger is moved a step apart from the pool: on a host, beside three CPUs whose cached pages
came and went, 287,248 of 33 million answers were too small, by up to 85 pages, and of 68 million since then none. (With nothing
else of the pool's in use. What `CLASS_META` has makes the ledger's figure the larger one, and hides most of it.)
Whoever moves the word compares with the thresholds what it is behind his own step. The steps have one order, so of two
that cross a threshold together the later one meets it. `specs/pressure.tla` has all of this, with a configuration for
each of nine ways to get it wrong, and `specs/pool_counts.tla` what two words in place of the one get wrong.

**`generation` says that there is something unread.** It is the account's own count of the looks that
found something changed: a level that it reads, a refusal that it hears of, or a limit that came or
went and with it how far up it reads. It is never 0, and it rises by one, so no earlier value comes
back. A look adds up the counters of the levels it reads and of the account's own refusals, and
compares the sum, and whose counters they were, with what the last look left. So it tells nothing of
a limit beyond the nearest, and two accounts under one limit each have their own. Compare it for
equality: how far it rose says only how often somebody looked.

**A refusal is heard where it was made, and by the account that asked.** One by a limit raises that
limit's counter, so everybody who reads the limit hears of it. An account with a nearer limit
of its own does not read that one, and when it is the one refused it hears of that all the same: the
room that it reads was more than it had. One by the pool or the page allocator, with room under
every limit, is counted on the account that asked and on no other, above it, beside it or below. The
rest read the pool's level, and a program that asks for too much again and again tells them nothing.

**`poll` on a `KOBJ_ACCOUNT` handle** answers `POLLIN` while the generation is not the one last
read through that handle and that read is 10 ms old, so always before the first read. `ACCOUNT_QUERY`
through the handle is
that read; one through the self selector is not. There is one control handle to an account, as it
has no dup and no fork copies it, so what has been read through it is the account's own field.

### A program's watch on its own account

`ACCOUNT_WATCH` makes a `KOBJ_ACCOUNT_WATCH`. It is a kind of its own, so that no check of rights
stands between it and the control: each operation that wants control asks for `KOBJ_ACCOUNT`, and
finds another kind. Through a watch `ACCOUNT_QUERY` answers, every other operation is `-T_E_ACCES`,
and a spawn that names it for its child's account is refused as for any other handle.

**Each watch remembers what was read through it.** A session's programs are all charged to one
account, so many may watch it, and one that reads must not take the news from another, or from
login, which holds the control. A new watch has something to read, so a program that makes one,
queries and then waits has missed nothing. Everything else is as for the control handle: the level,
the refusals that are heard, the 10 ms between two reads, the one list that the teller walks.

**It tells nothing new.** The query through the self selector gives the same figures to any Proc,
a confined one too; what a watch saves is asking again and again. So no capability gates it, and it
does not seal its holder as the control does, for it lifts no limit.

**It is paid for and it is bounded.** A watch costs its account one page of `CLASS_META`, as a child
account does, and is refused with `-T_E_NOMEM` past a limit. It keeps the account it reads. The kind is
not transferable, has no dup, and no fork copies it. It closes on exec unless its holder says
otherwise, which harms nothing: a Proc keeps its account across an exec.

### The room of each class

Version 3 of the query is version 2 with four numbers behind it: for each class the room left under
its nearest limit, and for a RAM class that meets none under what the pool has left, in bytes.
Device memory is not the pool's, so with no limit its number is only very large.
`headroom` stays what it was, the room of the one class that `limiting` names. As with that figure,
an ancestor beyond the nearest limit can be tighter (vote 65), and only a refusal tells the truth.

Halcyon's half, which acts on a warning through a watch and on a refusal, is section 19.

## 19. MM-3b: Halcyon answers a refusal

Section 8's response order, as far as it needs no account handle: what the session does when it
asked for the pixels of a tile and there was no memory for them. The terminal of a new tile is asked
for the same way.

**What there is to give back.** Read from the code, in section 8's order:

- Hidden buffers are given back when a tile is hidden (TAPESTRY-STORAGE), not under pressure. The
  menus, the dialogs and the help card have a surface only while they are open.
- The caches that can be made again are the glyph atlas, which holds up to about 4 MiB between two
  frames at 1280x800 and 16 MiB at 3840x2160, the kerning pairs beside it, and what the heap has free and
  still holds.
- There is no speculative graphics work to stop. A rebuild makes its surfaces at one pixel, and
  every other surface is made at the size it is shown at.
- The transcripts stay, and so do the pictures in them, which nobody can send again.

**The caches go once for each tile that begins to wait,** and fill again with what is painted. They
are not dropped again while the same tile waits, also when a newer size of it is refused: a cache
dropped at each look, or at each step of a drag, would be drawn anew for each frame.

**The session keeps room for itself when it asks for a terminal's pixels.** Its heap is charged to the same
account, page by page as each is first touched, and the kernel ends a program that touches one past
the limit: here with every terminal. What it touches next is above all the glyphs of what it shows, which
cover no more than the display, and the runs that name them. So it keeps what a frame takes (section 21,
`fund::frame_bytes`): three bytes for two pixels of the display, and 2 MiB at the least. Without that a tile could take the very bytes that the caches had just given back, and the
first glyph painted in it would end the session.

**What a surface has to leave goes with what it is** (`libhalcyon::fund::Leaves`). The room is there to
be used: once a tile was granted, the heap and the other programs grow into it, so room below 2 MiB is
the ordinary state after a shortage. To keep it from everything would keep it from the bars, which are
made anew when the scale changes, and from the dialog that asks whether a running tile may be closed.
That dialog grows with the display's scale, and it is what ends the tile that holds the memory. So its
pixels are kept too (`Keep`): 480 by 256 logical pixels, which is the dialog with the longest command it shows.

| surface | leaves | at 1280x800, 100 % | 150 % | 200 % |
|---|---|---|---|---|
| a terminal, and a placard, which is as large as one | the larger of what is kept for the heap and the dialog's pixels, a quarter of the first, and the tables that map its own pixels | 2.5 MiB and the tables | 4.5 | 6.5 |
| a menu, a dialog, the help card | a quarter of what is kept for the heap | 0.5 MiB | 0.5 | 0.5 |
| the bar, the rail, a header, and a surface of one pixel that holds a place | nothing | 0 | 0 | 0 |

The dialog that asks about a tile so fits after every grant to one, on every display and at every scale.
A long menu and the help card may take more and can be refused. libtapestry keeps the figure (`EventRing::keep_free`)
and refuses what would leave less as the account would, with nothing sent, the first time and later.
The room itself is read as the account says it; what is to be left is part of what a waiting tile needs. The
heap gives back what it has free only while the account has the room left that the surface it is done for
leaves; else it is what the session lives on.

A chrome surface outlives what it shows: a pane that is filled turns its placard into a header, and one
that is emptied turns the header into a placard. So the size it is offered is taken by the reconcile, which has read the layout and
knows which of the two it is now, and not where the event is read.

**The compositor does not close a tile unasked because a rail is being made anew.** Super+Q goes to the
rail's owner, who asks when a program runs. In a declared session under Instrument the chord is refused and said
for 5 seconds after its rail went (HALCYON-INSTRUMENT 14.5). After that it closes the tile: what the tile holds
may be the memory that the rail has none of. The session says on the bottom rail that there is none for the top one.

**A tile is asked for again once memory has come back,** as the account counts it. The session
keeps the offer that was refused, which still stands, and asks again when it reads room enough:
for what the kernel sets aside, whole blocks of 2 MiB and a last one rounded up, which for half a
display is 6 MiB where the pictures are 5.1. After that it asks only when less is taken than at the last try or there is more
room, which another account may have made. A resize that was granted and only not mapped needs a page
table, and gives the old pixels back: that one waits for any room at all. So each try has a release behind it, and a session that cannot
have the memory for a reason the room does not show does not go on asking: every refusal is heard by
all who read the limit (section 18).

**What a tile waits for outlives the offers that come meanwhile.** A pane that changes its size keeps
the offer to show its tile, and the tile is asked for at the new size as if for the first time. A size
that another has overtaken changes nothing: the pixels are still on offer, and nobody offers them
again. Only a look, which asks with the offer itself, finds out that it is over. A resize that was
granted and could not be mapped is mapped before any other size is taken, since the compositor
grants no other until that one has been shown. And when a resume was paid for at a size that the pane
has no more, the compositor offers it again once the client has acknowledged the new size, or once the
pane is back at the one the client has, which a client does not acknowledge.

**It looks for that eight times in 1.3 seconds,** at once, after 10 ms, and then after twice as long
each time, since a buffer that was given back is counted as free only when its last holder lets go.
The looks begin again whenever the session itself holds fewer pixels than before: a tile was hidden,
closed or made smaller, a menu or a card closed, an empty pane's placard went. A look reads the
account and asks for nothing.

**After those it looks once in two seconds, for as long as a tile waits.** Another program can give memory
back, and a level does not tell of all of it: it has three steps, and on a machine with 1.5 GiB for programs it is CRITICAL
from 48 MiB down until 72 are free again, while a tile needs 12. An account can also be NORMAL with less room than one
tile takes. So what waits asks. That costs one query in two seconds while there is a dark tile on
the screen, and nothing when there is none. A new terminal does not wait so long: it is given up with the quick looks.

**A warning comes before a refusal.** The session holds a watch on its account (section 18). When the level
rises, the caches go once, with nobody refused yet; when it falls, the quick looks begin again. Caches that went for a
rise less than 10 seconds ago stay: what filled again so soon is in use, and dropping it gives nothing back. A refusal drops
them all the same. A session whose account has no page left for a watch goes without one, and has the refusal and its own looks.

**This also settles the order of a change of workspace.** The tile that comes may be asked for
before the one that goes has been given back, and under a limit with room for one of them that was
a refusal that stood until the user switched away and back.

**The user is told once,** when a tile has waited 70 ms, so a picture that comes a moment late says
nothing. The words say that it returns by itself. When its offer is over they name the way out that is left, to hide
the tile and show it again, which makes the compositor offer anew. Of a tile that was hidden meanwhile nothing is said.

**A new terminal waits in the same looks.** Nothing is started before it has its pixels: its pane
stands empty, and when no look is left the user is told and the pane is closed, as before. The
session does not stop for it, since what it waits for may be the session's own to give: a tile that a
split made smaller gives its old pixels back once it has drawn the new ones. While it waits the pane
shows no placard. A placard fills an empty pane, so it can take as much as the terminal does.

**A header and a placard wait too,** with looks of their own beside the tiles', since a pane's header and
its tile can both be short. When a look finds room, the next pass over the layout asks for all that is
missing. Until 2026-12-26 they were asked for again only when something else changed the layout, and an
empty pane stood black, without its way to open a terminal, although there was room.

It is looked for behind the reading of the layout, which drops a pane that went, was filled or is
hidden, so nothing opens where nobody sees it. The room is read before the pane is claimed: a claim
reserves its pane, and a workspace with one in it does not vanish when it is left. A pane is closed for want of memory only
while it still gives a claim, that is while it is empty and the session's own. A session whose last terminal ends while
another waits goes on with that one, whose memory the last may have held. The display is then not the
session's alone for a moment: the console's own surface comes forward beside the empty pane. So the
terminal opens on a surface of one pixel, as in a rebuild, and is given its size when the pane has the
display again, with nothing else held.

**Nobody waits for a pane that another fills.** Before a wait begins, `pane/<id>/owner` says whether another
principal made the pane. Among a user's own programs only a claim tells, as when a restore tool holds
the panes it builds. A pane that gave none when the wait was over is remembered, and has to give one before it is waited for again.

**It is asked for at the size of its pane.** The compositor carves no body for a pane that shows its
placard, so `geometry` is zero there, and the size is the placard's less the header. The session used
to ask for a surface of the display's size and to change it at once, with both held meanwhile.

**A menu, a dialog or a card** there is no memory for is asked for once more when the caches have
gone. It may be the dialog that closes what holds the memory. If it is refused again, what it was to
confirm is not done.

**A change of size needs the old pixels and the new ones at once,** also when the tile becomes
smaller. Under a limit with less room than that the tile keeps the size it has, cropped to its pane or
smaller than it, until memory comes back or the user hides it and shows it again: then the old ones
go first.

**Whose refusal it was decides whether the offer stands.** When the program's own account refuses,
nothing has been sent and the offer stands. When the compositor could not allocate what was paid
for, a resume's offer is over, and the next one follows the next time the tile is shown. libtapestry
says `NoRoom` for the first and `Map` for the second. A refused resize says `NoRoom` for both, since
its offer stands either way. A refused create says `NoRoom` when either end had no memory.

**Another program on the session's account** answers a refusal the same way if it has one window made by libtapestry's
`Window` (`gallery` is the first). It leaves the account what a session's tile leaves. Its window is made at one pixel and
comes to its pane's size with the first offer, so it needs no more than the pane does, at the start and when it
returns to a compositor that was restarted. It holds no other pixels whose going would make it look again, so it looks at
the account again also when the compositor speaks to it: a pane beside it that went gives memory back. It has the slow looks
and no watch, since it has no caches to drop. A program that keeps its pixels while it is hidden,
as every SDL program does, still takes the room of what is shown (S29-514).

### Owed

- What the session keeps for itself is reckoned, not measured. In a guest its test build says what the
  heap held before the caches went and after.
- It is kept when pixels are asked for, and only then. What the session's heap grows by later, and what
  other programs of the account take, can still use the room up, and then whoever touches the next page
  is ended. A heap that is refused instead needs a way to ask for its pages before it touches them (S29-518).
- The room is the query's own figure for the class pixels are charged to (`room`, version 3). A second limit further
  up than the nearest can be tighter, and only a refusal tells of it (section 18). Until login sets limits nothing has two of them.
- The run in a guest: `ls-halcyon-relief.exp`, where `capacity-probe under` starts a session in an
  account of its own and narrows it. Nothing else can limit a session from outside login yet. It needs an image
  with the Instrument profile. Eight legs passed on the Pi on 2026-12-26, on a whole boot, and that day two more, with joey without its
  probes: the caches go at a warning, and a tile has its pixels once another program has ended. The second now also asks that news of
  the level began the look, and a leg behind it that the slow look finds what changes no level; neither has run yet. Each time a tile has its pixels after a refusal the session says what is left,
  and the scenario holds it to the table.

## 20. MM-4: what each gate has

Section 10 names what must have been shown before the 128 MiB constant leaves the admission path. This
is what shows it, matched on 2026-12-25 by reading the tests. "Kernel" is the kernel's own suite, green that
evening on the Pi (KVM, 4 CPUs): 3079 of 3079 with the constant and 3079 of 3079 on the branch without it.

| section 10 asks for | what there is |
| --- | --- |
| aliases | kernel: `retain.an_alias_costs_nothing`, `retain.a_parent_pays_for_the_union`; `mm0.today_alias_charges_each_mapping` pins the old budget, which counts each |
| subrange pins | kernel: `vma.pieces_share_a_claim`, `mm0.today_partial_map_retains_the_whole` |
| wrapper aliases | kernel: `mm0.today_partial_map_retains_the_whole` (the object), `devsrv.a_buffer_is_paid_for_until_its_last_holder_goes` (a wrapper and two handles on it) |
| mapper and sponsor exit in both orders; the last backend user after both | kernel: `devsrv.a_buffer_is_paid_for_until_its_last_holder_goes`, all six orders of a server, a client and the display driver; `account.orphan_stays_charged_until_its_last_page` when the account goes first. What the hardware still reads is the backend's own proof (TAPESTRY-STORAGE), not shown here |
| stale vouchers, cross-session attempts, duplicate consume | kernel: `devsrv.vouchers_cross_a_connection`, `voucher.pays_for_a_block` |
| failed multi-block allocation | kernel: `account.own_device_memory_is_asked_whole`, the first block refused and the second |
| physical rounding | kernel: `account.rounded_block_charges_its_whole_order`, `dma_map.plan_is_what_an_object_takes` |
| concurrent sibling reservations | kernel: `account.one_page_has_one_owner`, one CPU charging and one setting aside; `account.siblings_share_one_limit`, two programs of two accounts under one parent, each on a CPU of its own, with pages of their own, vouchers and blocks bought with them; `retain.siblings_pay_once_above`, two that claim one object at once where the parent has room for it once |
| quota lowering | kernel: `account.limits_change_whole_or_not_at_all`, `account.a_late_limit_counts_what_was_on_its_way`, `retain.past_a_limit_is_refused_whole` |
| fork, RFMEM, exec | kernel: `account.fork_keeps_the_account`, `account.fork_does_not_copy_the_handle`, `shared_anon.one_account_pays_for_a_fork`; a guest: `capacity-probe vouchers` has an exec |
| full metadata and notification queues | kernel: `account.threads_and_children_stop_at_the_meta_limit`, `voucher.bounds`; pressure has no queue (section 18) |
| 1000 reallocate, cancel and reconnect rounds | kernel: `devsrv.a_thousand_rounds_leave_nothing` |
| pool exhaustion against fragmentation | kernel: `devsrv.vouchers_cross_a_connection` tells them apart (below), `voucher.comes_out_of_the_pool` is the first |
| a permission failure that tells nothing | kernel: `devsrv.vouchers_cross_a_connection`, `account.syscall_refuses_by_name`, `devproc.account_read_gated` |
| mutants: refund before the fence, uncharged orphan, alias counted twice, a budget that a fork resets | all four, and a leak of one page in 512 closes. Two more need siblings to be seen: room asked in one hold of the tree lock and taken in the next, by callers that a lock of their own account keeps apart, and a claim that decides before the lock whether the parent pays already. Each was booted alone on the Pi, and seven more against these tests: all 14 red, each by the test named for it |

**Enough memory and no block is said as such.** A buffer is made of 2 MiB blocks and a last one that is
smaller. When a block cannot be had, `ALLOCATE_FUNDED` compares what the buddy has free with what the buffer
takes: with enough of it the reason is ContiguousUnavailable, else PhysicalPressure. Until 2026-12-25 it
said PhysicalPressure for both. It is a reading of that moment and decides nothing.

The production gate, which needs guests, has less:

| section 10 asks for | what there is |
| --- | --- |
| multiple users | `ls-session-account` has one session's account. joey's boot check has four logins at once, three users and one of them twice (`sessions_beside_each_other`): each on an account of its own, what a session holds and sets aside on that one alone, and a logout with all of it still held gives it back (run on the Pi, 2026-12-25). One seat shows one session, so no two of them meet at the compositor; two accounts do, in `ls-halcyon-relief`, where the probe's window opens while the session has no room |
| retained old generations, resize, hide and reveal storms | `tapestry-storage`, `tile-follow`; a storm under a limit: `ls-halcyon-relief` changes the workspace forty times at once and reads the account before and after; `ls-halcyon-under-pressure` hides and shows a program that is not the session (both run on the Pi, 2026-12-26) |
| multiple resolutions and the backend's limits | `ls-halcyon-relief` at 1280x800 and `ls-halcyon-under-pressure` at 1920x1080 read the account (both run on the Pi, 2026-12-26); the backend's limits: nothing |
| the SAK under memory pressure | `ls-halcyon-under-pressure`: F10 while a tile waits at its session's limit, and with 24 MiB left in the machine, of which the key's check takes 16. The first ran on the Pi, 2026-12-26. The second passed there the same day on a kernel whose pool is what is free when the first program starts (S29-543, on main since `bc5f00586`). Without that the machine has less than its pool promises, and what `free 24` leaves is not there |
| a service that crashes and restarts | `ls-halcyon-session-rebuild` for the compositor, without a limit; `ls-halcyon-under-pressure` under one that no tile fits in, with the account read before and after (run on the Pi, 2026-12-26: 2 tiles have their pixels, 16 and 20 KiB more than before) |
| idle and peak footprint over a long run | `ls-halcyon-footprint`: 30 rounds of a terminal opened, filled, given a picture, hidden, shown and ended, after five that fill the caches, then 120 s of rest. What the session has at rest, what it took at most, looked at ten times a second, and what the machine has free may not have moved past a bound between the first five rounds and the last five. Passed on the Pi, 2026-12-26, on two whole boots: 18.3 MiB at rest, 0 and 16 KiB more after 30 rounds; 33 and 45 MiB at most, and no more; the machine 4 and 16 KiB less; the kernel's part (276 KiB) and what is retained (12,552 KiB) the same to the KiB; nothing after 120 s of rest. The bounds are 64 KiB at rest, 512 at most, 256 for the machine, set from those runs. Longer runs by its two settings. What is held at rest is what the session has without the free room in halcyond's heap (S29-842, 2026-12-31): a small block that lives on at the heap's end keeps the room below it from the trim, and in one run on the Mac that was 128 KiB and the two pages which map them, in some rounds and not in others. Every other program had the same pages to the page, and without that room the 35 readings lay within 23 KiB. The room has a bound of its own, 512 KiB: a round takes the heap 448 above its rest |

**What took the constant's place** is section 11's capacity-derived ceiling: a space maps of others'
memory what fits a second page budget, each mapping whole (`addrspace_charge_shared_map`), which was the
rule for a waterhole's mapping already. The default budget is the pool. So the accounts' limits ask
first where somebody set one, a program whose budget was narrowed is held to it for its windows too, which
it was not before, and nobody is stopped at 128 MiB, which the third full window of a 2560x1664 display passed (48.75 MiB each). Memory of a device that a program maps is on this axis
and on no account, as before. The constant had also kept one program from the whole of the
GPU's host-visible window, 256 MiB, of which it kept what it mapped after its context was gone. That
window is not the kernel's to share out, so lictor does it: three quarters of it at most for one program
(GPU-DESIGN 4.5.15, S29-702).

Kernel: `weft.shared_map_budget_cap` (at the budget a share is refused whole; past 128 MiB it is not),
`waterhole.map_limit`, `waterhole.map_within_the_budget`. On the Pi the old constant put back, no bound at all, and each mapping asked
for alone are each red in all three, and the system's own memory held to the budget in the last.

`tapestry-storage` needs a map that is refused, for an offer that its program has to abort and for a size
that has no room beside the old pixels, and had it from the constant. Its checks run in a program that was
started with a budget of 32768 pages now, which refuses at the same place (S29-718).

The scenarios that showed a session living within 128 MiB (`ls-halcyon-session-rebuild`,
`ls-halcyon-hidden-storage`) pass now without having been near a limit. What they showed is asked at a
real one, with room for one tile or for none: that a hidden tile's pixels go and come again, by
`ls-halcyon-relief` (`change`, forty times at once in `storm`, with the account read before and after),
and that every tile has its pixels after the compositor's restart, by `ls-halcyon-under-pressure` (`restart`).
Still as it was: the files one process holds keep their own 128 MiB (`PROC_HELD_MAX_PAGES`).

## 21. The commit call, and a heap that can be refused

Section 8 left one thing as it was: a page is charged at its first touch, and a touch that a limit refuses
ends the program. For a session that is every terminal in it. The operator chose on 2026-12-26 that a program
may ask beforehand (`dec-2026-12-26-heap-commit`; S29-518). The contract of the call, `SYS_BURROW_COMMIT` = 148,
is ARCHITECTURE 6.5, "Commit". This section says how it is built and who uses it. State on 2026-12-28: all of it is
built and has run on the Mac and on the Pi, Halcyon's part at an account's limit and on a machine that has nothing left.

### In the kernel

A commit has four steps:

1. **Look.** Under `as->lock`: all of the range is plain lazy memory that may be written, else `-EINVAL`. Then what it
   lacks is counted: `pages`, which it needs from the pool, and `charged`, the part of them that the address space pays for.
   The difference is the copies of pages that a fork shares: such a page is in the space's count already.
2. **Pay.** First a look: has the space's budget room for `charged`, have the account's limits room for `pages`, and has the
   pool, which reclaims until it has or until there is nothing left to reclaim? Nobody is charged meanwhile, and a no from any
   of them is `-ENOMEM`. The CPU is offered between two steps of the reclaim, and a thread that is to die looks no further. Then the account, the pool and, last, the space are charged, each in one step. If somebody took the
   room in between, what was charged goes back.
3. **Fetch.** The pages come from the buddy, zeroed, with no lock held, onto a list that the call has on its stack: the stock.
   Each page is the account's from here on, as any page of the pool is, so whatever becomes of the call,
   freeing the stock gives the charge back.
4. **Put in.** In pieces of 256 pages, under `as->lock`, each page through the demand-zero fault arm as if the program had
   written to it. The arm is handed the stock, and the three places that take a page for a space (a data page or its
   copy, a node of the map, a page table) take it from there.

**What a piece lacks is counted again before it is put in,** in the same hold. If the stock has less, because a sibling gave
something back meanwhile, the call goes back to the second step for the difference. So within a hold the stock never
runs out.

**The stock is a parameter all the way down, and not a field of the address space.** A field would be seen by whoever installs
for the same space at that moment, and not all of them hold `as->lock`: the fill of a sealed code region (`SYS_JIT_CREATE_SEALED`)
charges and installs without it. It would have taken pages out of another thread's stock.

**What is left over goes back at the end:** a page that a sibling touched meanwhile was paid by its own fault.

The count is exact. A node or a table is counted at the first page of the range that lies under it, and only if
it is not there. A page is counted as shared when the copy-on-write count says so, which only falls while the
space's lock is held.

### The heap

The native heap (`thyla-heap`) commits what it hands to its small-block allocator, and nothing else changes in its policy:

- dlmalloc grows by pieces of 64 KiB or more, each at the end of what it has. The heap commits the piece before dlmalloc
  gets it. A refused piece is no piece: the allocation gives null.
- A large block is a reservation of its own, committed whole. If it is refused, the reservation goes back.
- When the small-block allocator needs a new reservation, the ballast (below) moves there with it. If there is no room for both,
  the ballast stays where it is, and only a block that is larger than the ballast is worth giving it up for.
- What a trim gives back is decommitted, as before, and committed again when it is needed again.

So all that the heap holds is paid for, and `footprint()` is what it costs and no longer the most that it may. An
allocation that finds no memory returns null: `try_reserve` and its like report it, and an allocation that cannot fail
ends the program with a message that names the size, where before a store ended it without one.

The vote's sketch had the steps double up to 1 MiB, to save calls. They follow dlmalloc's own steps instead: what is committed
and unused is then what dlmalloc holds unused. To be measured before it is called settled: a heap's growth with
and without the call.

Programs with another heap are as they were. Pouch's malloc and Go's follow Linux, where memory is charged at the touch.

### The ballast

`Vec::push` cannot fail, only end the program. And what a program could give up, its caches, may be borrowed by
the very code that is allocating, so the heap cannot call back for them. So a program that has to live keeps a ballast:
memory behind the end of its heap that is committed and that nobody was given. When the kernel refuses the heap a commit, the
heap's end moves into the ballast instead. That is no call, so nobody else in the account can have had the memory in between. (It
went back to the account at first, and then the session's own surfaces and the programs in its terminals had it before its next
frame: S29-636.) What dlmalloc trims fills the ballast again before the kernel gets any. A block of 256 KiB or more that is refused a
mapping of its own comes from dlmalloc too, from what is free there, from the ballast, or from the ballast and what the account still has
together; one that is too large even for that is refused, and takes nothing of it. The program finds out at a place of its own choosing, where nothing is borrowed: it asks whether the
ballast is whole, and if not it gives up what it can and asks for what is missing.

    alloc::lay_ballast(bytes) -> bool     // at the start, for another size, and again when there is room
    alloc::ballast_used() -> bool         // some of it lacks
    alloc::ballast() -> usize             // the bytes of it that are there
    alloc::spare_vec(n) -> Option<Vec<T>> // for what the program can do without: never from the ballast
    alloc::at_hand_vec(n) -> Option<Vec<T>> // of what the heap has free already: nobody is asked for it
    alloc::ballast_lacks(bytes) -> usize  // what it lacks to be enough for a block of `bytes`
    alloc::fill_ballast(bytes) -> bool    // it gets what it lacks for that, or nothing
    alloc::more_ballast(bytes) -> bool    // so many more for it than are there, or none
    alloc::size_ballast(bytes) -> bool    // the size it is to have: what is beyond goes back, and nobody is asked for more

### Halcyon

The ballast helps only against a refusal that the heap hears of. Three touches of the session's own are not the heap's:
a deeper stack, a variable on a page that nobody wrote to yet, and a page of its program that has not run yet. That page
itself is the system cache's, which holds it for all who run the file, and is refused only when the machine has none left; but the page
table it needs here is the account's. A limit that others reach would end the session at its next help card. So once the first tile is up it commits
the next MiB of its stack and its variables, and reads each page of its code and constants once, if the account has room for
them. A page that a running program maps is not taken back. The stack of its service thread is committed whole
when the thread is made, as that of any `service_worker` is: 128 KiB, or no thread.

The session lays in a byte and a half for each pixel of the display at the start, at least 2 MiB, so that a frame of all its
tiles fits with a colour for every letter, however narrow the letters are, and as much again and 2 MiB for a reader (below). When there is no room for all of it, a frame's part is laid. What
it lacks is one commit, so the kernel looks for all of it before anybody pays (above) and a no costs nobody anything. Until 2026-12-30 it came in steps, to keep
the heap's lock short, and those before the one that was refused were, for that moment, what another program of the account was about to touch
(S29-823). The session reads what the account has left before it asks all the same: whoever watches the account, or the limit that refused, is told of each no and
wakes for it. (The machine's caches lose nothing by one. They are only asked for what would help.) When
that is not enough, what the heap has free goes into the ballast first, and it looks once more.

It looks at the ballast once in each turn of its loop. When some of it is used:

1. The caches go, as for a warning (section 19).
2. What it lacks is asked for, after 10 ms, 20 ms and so on up to every two seconds, and at once when the account's
   level falls, as soon as there is room for that: another program of the account may have it next. The shortage
   is over only when it is whole and the account then has a frame's part left: with less, the caches that fill again would have
   it used at once. That holds for one that a trim has filled again too.
3. Until then histories and images do not grow: each takes the size it has as its bound, at least 64 KiB for a history, and its
   oldest rows go as new ones come. Nothing that is on the screen is lost, and no history is cut to make room, not for a reader
   either: there was memory for what they hold, and it counts only against the share that a history has at all times (S29-821). What goes otherwise than for new rows, because the user has it
forgotten or another terminal takes of its share, does not come back while memory is short (S29-822). A
   program that sends an image hears `ENOMEM`, also in the middle of one. With a ballast the limit an image is held to leaves
   the account as much room as a frame's part takes, and an image that is refused memory all the same is refused, and no more.
   That limit is for the header of an image. Its own bytes lower the room while they come, so one that is finished is held only to
   what the panes keep.
4. The user is told, and not again of a ballast that had been back for less than ten seconds.

What a frame needs does not grow with the history, or the ballast would be a matter of luck: a terminal with a long command
once needed several MiB for each frame of its Normal mode (S29-623). A block is laid out line by line, each line that is not
in view is let go when its height has been counted, and of a picture the rows in view are copied, once, by a reservation that can
be refused; the place then stays empty for that frame. Normal mode keeps a count of rows for each block and the two ends of a selection, and
no list of rows. What a frame holds is thus what the view holds, and some tens of bytes for each block.

A row that does not wrap, a table's or a `pre` line's, may be much wider than the tile. It counts whole for widths and heights, and
of what begins right of the tile only which columns those are: a cursor or an object there is at the tile's edge.

Nor may it be large because the view is full of colours, which any program can do: a run of one colour can be a single cell. A
laid line is two blocks of exactly its size, its runs and their glyphs, and one that leaves the view gives both back at once. The
rows of the open block that a frame will show are worked out from what lies below it, so it is laid for them and not for some views more.
What a run wears, its ground or an object's frame, is worked out when it is painted. A letter without a width, a soft hyphen or a joiner,
is counted onto the letter before it and not kept, for a line can have any number of them. And a line has at most one run for every
three pixels of the tile: past that, what comes wears what the last run does. So a line's memory is bounded by its width, whatever a
program writes.
The list of what to paint goes onto the frame's pixels each time a thousand entries have come, for they are nobody's before the frame is
presented. The live screen is read where the grid has it. Measured with a colour in each cell of a terminal of 240x70: up to 12.8 MiB for one frame before, 1.1 MiB for the first one now, 0.2 for one after it and 1.0 with the view at the top of the history.

The pictures of the letters are kept in pages of 256 KiB, and a program that prints thousands of different ones fills many. The
session keeps the first page always. Each further one, and more places in the table of glyphs, are asked for with `spare_vec`. When
that is refused, the frame is painted as far as it has come and the pages are begun anew, as often as it takes: one page is
enough for any frame, and what changes is only how often a letter is drawn. A menu, a dialog and the help are measured without the
store, so a full one does not make them narrow.

What the heap keeps free is committed too, up to 2 MiB before it gives some back by itself. After a terminal has closed or a history was
forgotten the session has it give back all it can, as with the caches only while the account has room for more.

What can be done without is not worth the ballast. The rows of a picture, a picture on its way to a tile and a text on its way to
the clipboard are asked for with `spare_vec`, which is refused as if there were none, and the ballast stays for the next frame.

**Reading a history is not one of them** (S29-819, 2026-12-30). Normal mode opens over a still copy of the tile
(HALCYON-INTERACTION-TRANSCRIPT, "The frozen view"), and that was asked for like a picture. So at the limit nobody could read what a program had said last,
which is when one wants to. The second part of the ballast is for that copy (`aside::for_reader`): it may be made when the ballast holds what it asks for
beyond a frame's part. What it lacks for that the ballast is given for as long as the copy takes, from the account, and without that the answer is no.

The copy is many blocks that cannot fail. Its bytes used to be asked for as one block that was given back before the first of them, and then
they were anybody's in the account: had a program taken them in between, the copy would have lived on what the next frame needs, or ended the session.
Now they are in the ballast from the answer on until the copy is made, where nobody else has them. A row that lands in a block which a reader has too copies
that block's lists, and asks in the same way (`aside::for_row`), but beyond the whole ballast, and nothing is given up for it: it can go into the next block instead.

Without room for all of it the session looks whether the heap has the longest list of the copy free already, an entry for each row (`at_hand_vec`), and asks for the
rest. That is the place that the last reader's had, when rows have come behind it and keep it from going back into the ballast. Nobody is asked for that list,
so a reader who is refused all the same has taken nothing from anybody, not for a moment either.

What is asked for is at least twice what the copy takes. Measured, for a display with one tile of text and for one that `ls` has coloured:

| display | asked for | the reader's part |
|---|---|---|
| 1280x800 | 1.1 to 1.3 MiB | 4.0 MiB |
| 1920x1080 | 1.6 to 2.7 MiB | 5.0 MiB |
| 3840x2160 | 3.3 to 6.8 MiB | 13.9 MiB |

The reader has an entry of 12 bytes for each row, so a history at its cap asks for more the shorter its rows are: 3.5 MiB at 1280x800 for the 120,000 rows
of one letter that `yes` leaves.

A view with a colour for each letter asks for 5.5 to 30 MiB. At the limit it is refused as before, and so is a second reader for whom
the first has left too little: the tile stays as it is and its status bar says `NO MEMORY TO READ THE HISTORY`. While a reader is on the ballast some of
it lacks, so the caches stay away, the histories do not grow and no picture is taken, until the reader leaves. The price is the
second part itself, committed for as long as the session runs: 4 MiB at 1280x800, 5 at 1920x1080 and 14 at 3840x2160.

### A window's pixels

The heap is not all that a frame touches. The pixels of a window are the compositor's memory, which `SYS_WEFT_MAP` shares into the
session, and until 2026-12-27 their page tables were had at the first touch, from the session's account. At its limit the session was
ended there, by painting a window it had just been given (S29-650; `ls-halcyon-ballast` found it). Now that call, and every other that
hands out memory which is there, puts the leaves in before it answers, or answers `-ENOMEM` (ARCHITECTURE 6.5).

The session does not count on that answer. It asks for pixels only while the account has room for them and for what is to
stay beside them, which is far more than their page tables. So the map is refused when something else of the same account takes
that room in between, or by the limit that stands until its replacement does: what a process has mapped of others' memory is 128 MiB at
most (section 1), and the room that the session reads does not say how much of that is left. The compositor has given the window its pane by
then, and a pane goes with its window (a workspace's last one stays, empty): a new tile is closed and the user is
told why, and one that was to be shown again stays dark until it is shown the next time. It is not the wait of a tile that was refused its pixels.

### The host of a terminal

Each terminal has a process between its program and the session (`kaua-term`), and it was the first to be refused at a
limit: what it holds is bounded, but it was had when the program printed for the first time (S29-619). A
ballast is not for it: there is nothing it could give up later to have another. So
its memory is fixed, and it takes it before its program is started: the buffers that its size decides, each by a reservation that can be
refused, 64 KiB of stack, its variables, its own program read once, and the stack of the thread that listens. What a program prints is
encoded from the screen straight into the buffer that is written, so no output needs another page; a host test counts what the heap
asks of the system and expects nothing.

When a part is refused the terminal starts all the same, says so, and ends if it is refused more, as before.

A larger size needs larger buffers. They are taken before the terminal and its programs hear of the size. While they are refused the
terminal keeps the size it has, and tries again every half second. A smaller size needs nothing.

### What this does not cover

- The shell in a terminal and what it starts: a command that finds no memory fails or ends.
- Two refusals within one turn of the loop that together need more than the ballast. The allocation that cannot fail then ends
  the session, as before.
- The first page tables of a new program: what exec maps is filled by touch, so a program for which there is no room at all ends before its
  first instruction, and is not refused to its parent.
- Leaves that a program's own later call takes out: a protect or a fork may have a table go too.
- The page table for a part of a program's own file that has not run yet, and the page itself when the machine has none.
  Nobody can commit a read-only mapping of a file; Halcyon and the host of a terminal read their own once.
- A sibling's first touch of a page while a call for the same pages is under way at the limit. The call holds what
  that page will need, so the touch is refused as if the page were one too many. The heap gives nobody a page before
  its call is over.
- Memory a later fork shares. The session does not fork.

### What must hold

| | why |
|---|---|
| A refused commit leaves the page count, the pool, the account and the page tables as they were | whole or nothing |
| After a 0, a write to every page of the range succeeds at the limit | the promise |
| No page of the stock outlives the call, and none is charged twice | I-32 |
| A page that a sibling wrote to is never taken back or replaced | no undo |
| Nobody but the call takes a page from its stock | a fault or a fill of another thread pays for itself |
| When a call hands out memory that is there, every page of it has its leaf, or the call is refused and nothing of it is left; and nothing has changed, but for a file's copy at a fixed address, where what it replaced has gone | a touch must not be what asks for a page table |
| Nothing but plain lazy memory is put in by a commit | I-12: no device, file or code mapping gains a leaf here |

`specs/capacity.tla` has the paying and the putting in as steps of their own, with what a call holds in between.

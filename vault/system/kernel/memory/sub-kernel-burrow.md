---
id: sub-kernel-burrow
type: sub
parent: moc-kernel-memory
title: "The Burrow — a memory object with two refcounts and nine backings"
code: ["kernel/burrow.c", "kernel/include/thylacine/burrow.h", "kernel/test/test_burrow.c", "kernel/test/test_shared_anon.c", "kernel/test/test_long_loops.c", "kernel/test/test_commit.c"]
audit: hard
guarded-by: [inv-i7, inv-i32, inv-i44]
validated-by: [spec-burrow, spec-cow, spec-capacity, spec-payer, gate-smp]
locks: [lock-burrow]
created: 2026-08-02
updated: 2026-12-31
---
## Purpose

A Burrow is a region of memory **independent of any address space** — the thing
a handle names and a mapping points at, so that "who is still using these
pages" is a question with one answer rather than one per Proc.

Its defining property is the **dual refcount**. A Burrow is reachable two
different ways — through a handle in some Proc's table, and through a VMA in
some Proc's address space — and those are not the same reachability. A Proc can
map a Burrow and close its handle; a Proc can hold a handle to something it has
not mapped. So one counter cannot express liveness, and the pages must survive
until *both* reach zero.

## Contract

**Creation** is per-backing-type, each constructor returning a Burrow with
`handle_count = 1, mapping_count = 0` (the table is the general ones; HOSTMEM,
a PCI host-memory window, is minted by `burrow_create_hostmem` from a held
PCI object):

| constructor | backing | shape |
|---|---|---|
| `burrow_create_anon(size, exempt)` | one contiguous buddy chunk from the user pool, zeroed | eager |
| `burrow_create_mmio` | a device PA range, via a held hardware object | eager, foreign |
| `burrow_create_dma` | a kernel-chosen contiguous chunk, via a held hardware object | eager, foreign |
| `burrow_create_file` | a byte range of a file, via a pinned Spoor | **sparse** |
| `burrow_create_anon_lazy` | anonymous, demand-zeroed | **sparse** |
| `burrow_create_code` | anonymous, demand-zeroed — identical to lazy anon (B-2a, 2026-10-07; one contiguous chunk before) | **sparse** |
| `burrow_create_anon_shared(size, payer, exempt)` | anonymous, demand-zeroed — lazy anon's backing, with a payer record naming the creating space (operator votes 117 + 119, 2026-11-14) | **sparse**, shared by fork |

**Refcounting** is four calls: `burrow_ref`/`burrow_unref` on the handle side,
`burrow_acquire_mapping` and the release on the mapping side — the VMA layer
drops through `burrow_release_mapping_freed` and
`burrow_release_mapping_settled_deferred`. The mapping calls are not for
general use — the VMA layer owns them; the plain `burrow_release_mapping` is
compiled only with the tests, which exercise the lifecycle in isolation against
the model.

**Mapping** is `burrow_map(p, v, vaddr, length, prot)` / `burrow_unmap`, which
install and remove a VMA and take the mapping ref as a side effect.
`burrow_unmap_in(as, ..)` is the same removal
against an address space the caller names (2026-10-08): the Proc form resolves
`p->as` and calls it. The weft reaper uses the space form, because it locked
the space it found under the process table lock, and an exec may have moved the
Proc to another by the time it unmaps.
`burrow_unmap_dead_in(as, .., &dead)` leaves the Burrow's free and the end of the
mapping's claim to the caller, after the unlock ([[sub-kernel-vma]]). It is the only form for a
mapping that has a claim: the other two free inline, and stop the machine at one.
`burrow_map_fixed(p, v, vaddr, length, prot, burrow_offset, &gone)` places a mapping at
a caller-chosen address over whatever is there (the MAP_FIXED primitive; since B-1a'
[[sub-kernel-vma]]'s range detach followed by an insert, so the wrapper owns
only the address arithmetic and answers `-T_E_*`; the PTE teardown that used to
run here unconditionally is the detach's own, after its refusals). It is the middle one
of three steps: `burrow_unmap_ahead` before it, which returns with the lock held for it, and
`burrow_gone_end` after it (below).
`burrow_share_into(dst, v, vaddr, prot)` is the cross-Proc form.
`burrow_decommit(p, vaddr, length)` releases the resident pages of lazy mappings
without unmapping them -- since B-1a' across the pieces a protect cut, every
refusal decided before the first release, since 2026-12-25 in pieces with the
space's lock let go between them (the caller holds no lock), and since
B-1b speaking errno (`-T_E_NOMEM` for a hole, `-T_E_INVAL` for a mapping the
release cannot apply to) for the phenotype `madvise` row and the Pouch wrapper
-- the native `SYS_BURROW_DECOMMIT` still flattens to -1;
`burrow_commit(p, vaddr, length)` is its twin (2026-12-26): every page of the range that is not
there is charged, zeroed and mapped, all of them or none (below, "The commit");
`burrow_dontneed(p, vaddr, length)` (2026-11-14, the phenotype's
`MADV_DONTNEED`) is the same core, `advise_release`, with shared
ranges admitted: over an ANON_SHARED mapping it only uninstalls this space's
leaves (a sharer's refunded, [[sub-kernel-vma]]) and releases no page, so the
next touch maps the page that is there; the decommit (`MADV_FREE`, the native
call) still refuses a shared range;
`burrow_release_lazy_range_in(as, v, lo, hi)` is the per-mapping half the
decommit and the range detach both loop over, returning the slots it released.
`burrow_lazy_resident_count` (what a mapping can cost an unmap, and the tests' reader) is O(1) (the pagemap keeps the count) and
`burrow_lazy_footprint` adds the map's node pages to it.
`burrow_image_resident_count(v)` / `burrow_image_strip(v, want, leaving)` are the FILE-side
pair the Image cache's reclaim uses (the round-2 close, below): the resident
count, and every resident page taken out of the map and freed, the Burrow left
live, empty and cached.

**The permission change** is `burrow_protect(p, vaddr, length, prot, seal)` /
`burrow_protect_in(as, exempt, ...)` (B-1a, 2026-09-23): move
`[vaddr, vaddr+length)` to `prot` in {none, R, RW} under each mapping's
mint-time ceiling, `seal` lowering the ceiling to `prot` for good. The caller
of `burrow_protect` holds no lock (since 2026-12-25): it decides every refusal,
takes the leaves of all but the last 256 pages out in pieces with the lock free
in between, and then runs `burrow_protect_in`, the whole change in one hold. A
sibling therefore sees one permission or the other for all of the range, and a
leaf that its write put back meanwhile goes in that hold
(`long_loops.protect`, `.protect_in_one_step`). `burrow_protect_in`'s caller
holds `as->lock`, exactly as for `burrow_map`. Returns 0 or `-T_E_*` -- the
first Burrow entry to speak errno, because its callers are `SYS_BURROW_PROTECT`
and the phenotype `mprotect` row, both of which hand the value to userspace as
is.

**The deferred-free pair** — `burrow_release_mapping_settled_deferred` and
`burrow_free_deferred` — exists because a FILE-backed Burrow's free reaches
`spoor_clunk` (or `spoor_unkeep`), which may **sleep**, while every VMA mutator holds `as->lock`, a
spinlock. `burrow_release_mapping_settled_deferred` drops the mapping ref under
the lock but does **not** free, and takes the I-32 charge decision inside that
same hold (below; a NULL `payer` settles nothing). It hands the caller the
Burrow that still owes its physical free, collected on a `deferred_free_next`
stack and passed to `burrow_free_deferred` after the unlock. (The unsettled
`burrow_release_mapping_deferred` went with AS-R9: every deferred mapping drop
is this one.) The full mechanism —
the `struct vma_gone` that every teardown path must thread and must never drop
(a NULL would leak what is in it) — lives on [[sub-kernel-vma]].
`burrow_free_deferred(v)` frees `v` and every Burrow chained behind it on
`deferred_free_next` (B-1a': a range detach drops several last refs in one
locked pass), NULL-safe, unlinking as it goes. One count runs through the chain, so many
small Burrows offer the CPU as often as one large one (`long_loops.small_burrows`).

**An image nobody can open again is not kept (2026-12-25).** When a drop leaves the image cache's
own hold as the only one, on a file whose session nothing else holds (`Dev.unheld`, asked under
`v->lock` by `burrow_only_cached_locked`), the cache is asked to let it go ([[sub-kernel-image]]). A
handle's drop asks itself, once it holds no lock. A mapping's drop cannot: the cache's lock comes before
the Burrow's, and the file's close may sleep. So it takes a handle reference and comes back on the same
stack as a dead Burrow does, alive, and `burrow_free_deferred` drops that reference, which asks. What
reports a freed region (`burrow_release_mapping_freed`, `vma_free_deferred`'s `out_freed`) therefore looks
whether the Burrow handed back is dead, and not only whether there is one.
An unmap that gives back in pieces hands such an image back with the piece it is in
(`p9_closer.unheld_session_ends_at_a_long_unmap`).
The same goes for an image whose file lost a name (`burrow_lose_name`, 2026-12-28). The mark, `unnamed`, lies on the
Burrow under `v->lock` and is never cleared; `burrow_only_cached_locked` asks it before it asks the Dev. The drop takes
the device by value under the lock (`dc`, `devno`), since the Burrow may be gone when the cache is called, and goes to
`image_cache_reclaim_unnamed` with it. `burrow_hold_hook_for_test` runs a test's call on either side of the mark's
hold and after the drop's, which is where another CPU can come in.

**Charge attribution** is `burrow_charge_record` plus the settled drops —
`burrow_unref_settled` / `burrow_unref_settled_in` and
`burrow_release_mapping_settled_deferred`, which settle the record inside the
drop that decides it (AS-R9): no caller can compute beforehand whether its drop
will be the one that frees the pages, so the operation reports its own effect; see below.

`burrow_backing_pages(size)` reports what a region of that size actually
**occupies**, which is not what it requests. Every resource-accounting site must
use it.

## Mechanism

### The free decision, not the counts, is the mechanism

The counts are ordinary integers. What needed a lock was the **decision computed
from them**, which appears in two places — the handle drop and the mapping drop
— and is the same test in both:

```c
v->handle_count--;                       /* or mapping_count-- */
bool should_free = (v->handle_count == 0 && v->mapping_count == 0);
spin_unlock(&v->lock);
if (should_free) burrow_free_internal(v);
```

The `should_free` boolean crossing the unlock is the whole design. Exactly one
of two racing droppers observes the zero-zero edge, so the free happens exactly
once — and `burrow_free_internal` runs **outside** the lock, because it reaches
the buddy allocator, the hardware-object refcounts, and a 9P clunk. See
[[lock-burrow]].

A dead Burrow has as many pages as a program gave it (256 MiB are 27 ms on the Pi),
so its pages' `put` offers the CPU as it goes (`sched_loop_offer`,
[[sub-kernel-sched]]): the drop of a last reference may switch threads in a syscall
body that holds no spin lock, as a FILE Burrow's always could.
`burrow_free_internal` re-asserts both counts are zero on entry and extincts
otherwise. That is redundant with the caller's test by construction, and
deliberately so: it is the tripwire for a future caller that frees without it.

### Eager and sparse are two different lifetimes

Two types hold **one contiguous chunk** in `pages` with an `order`; the free
arm calls `free_pages_in_turns` once, which wipes it and offers the CPU as it goes
([[sub-kernel-mm-phys]]). Four types hold a **sparse per-page slot table** --
the pagemap `pm` ([[sub-kernel-pagemap]]; B-1a' replaced the flat `filepages`
array), each slot absent until faulted in, its nodes allocated as slots fill and
charged to the mapping address space for ANON_LAZY and CODE (uncharged for FILE, the
Image cache's posture, and for ANON_SHARED, whose map outlives any one sharer; a
FILE map's PAGES are charged to each space that maps
them, per leaf, by the fault -- [[sub-kernel-fault]]) -- and the free arm destroys it, putting every resident
page (a plain free for FILE and ANON_SHARED, a COW put for ANON_LAZY and CODE) and freeing the nodes.

**CODE moved from the first group to the second at B-2a (2026-10-07).** A JIT
region is a reservation -- JavaScriptCore reserves its whole pool at startup
and fills it as it compiles -- so the eager chunk charged and zeroed the whole
pool up front and needed a physically contiguous buddy block for it. CODE now
shares ANON_LAZY's backing and every ANON_LAZY arm (free, acquire liveness,
demand page, the footprint and resident counts) and stays a different
ADMISSIBILITY: the type is still what lets a region carry an RX alias. Two
things keep the sharing sound. A code page is released only with its region:
`lazy_release_admits` (decommit, the range detach) still names ANON_LAZY
alone, because a release through one alias would leave the other alias's
leaf naming the freed page. And `SYS_JIT_DESTROY` refunds the region's
footprint (resident pages plus nodes) before its unmaps free it, since
`burrow_free_internal` is Proc-agnostic and cannot refund
([[sub-kernel-syscall-dispatch]]).

That split is the reason the type-dispatched free arm exists at all, and it is
also why the per-type **liveness check** on every mapping acquire reads a
different field per type: `pages` for the contiguous types, the held hardware
object for the foreign ones, the pinned Spoor for file-backed, `pagemap_live`
for lazy anon, code and shared anon. For the sparse types an EMPTY map is the normal freshly-mapped
(or fully decommitted) state, not a use-after-free — so their check is on the
map's liveness, not its contents.

### Contiguity is bought with rounding, and the rounding is charged

`burrow_backing_pages` exists because the buddy allocator hands out
power-of-two runs: a 2049-page request occupies 4096. Charging the request
rather than the occupancy let a Proc hold up to twice its page budget — bounded
at 2x, since the next order is never more than double, which is why it was an
understated floor rather than an unbounded hole.

The waste itself stays. A Burrow's backing must be **one physically contiguous
run** — the exec direct-map alias, the async ring's kernel address, and the
dataplane ring view all index `pages` as a single chunk — and contiguity is what
the rounding buys. The helper shares `order_for_pages` with the two eager
constructors so charge and allocation cannot drift, and a test pins that
agreement against a real Burrow's recorded order.

### The magic sentinel is placed, not merely present

`magic` sits at **offset 0** so that the slab allocator's freelist write on free
clobbers it. A subsequent operation on a freed Burrow sees a wrong magic and
extincts with a use-after-free diagnostic rather than proceeding into
half-recycled memory. The free path also clears it explicitly before returning
the object.

### The type says SHAPE. Everything else must be carried, not inferred

This is the layer's organising lesson, and it arrived three separate times on
three different axes before anyone named it.

A Burrow's type tells you how its pages are *arranged*. It has been asked three
times to answer a question about something else, and it was wrong every time:

| the question | inferred from | why it broke |
|---|---|---|
| may userspace map this executable? | "it is anonymous" | a caller could assert it at map time |
| did *this* unmap free the pages? | the type + a sampled count | neither is the drop's own effect |
| who **paid** for these pages? | the region's shape | shape stops naming a payer the moment two Procs can reach the region |

Each was fixed the same way: **the property moved onto the object, minted by
the kernel, unforgeable by the caller.** `BURROW_TYPE_CODE` carries
executability. A settled drop reports its own effect. The charge
record names its payer. The three landed independently, in different arcs, for
different reasons — which is what makes the convergence worth writing down
rather than treating as one design.

### The charge record: a refund must be attributed

`struct Burrow` records who paid: `charge_as_id` (the paying ADDRESS
SPACE's `id` -- a u64 from a global counter, never reused, never a pointer:
the payer can die while the region lives on in a consumer; the B-1a' audit's
F4 replaced the pid, which survives an exec and let a non-CLOEXEC Loom's
close refund against the successor's space), `charge_pages` (the
buddy-rounded count actually billed), and `shared_out`.

- **`burrow_charge_record`** stamps the payer at each eager charge — the
  attach and the Loom ring. (The JIT create stamped one until B-2a; a code
  region now charges per touched page and is refunded by its footprint.)
- **The claim** (`burrow_charge_claim_locked`, static) is a **read-and-clear**
  taken with `v->lock` already held, returning what this Proc's ADDRESS SPACE
  paid or zero if it is not the recorded payer -- a record whose space has died
  is never claimed: that space's count died with it and the region's pages
  return to the pool when they are freed, so there is nothing left to settle
  and the record simply stays. The clear is what makes a refund exactly-once:
  two paths racing to settle the same region cannot both win, so the counter
  can never be refunded twice — the direction that would inflate a Proc's
  budget. It is reachable **only** from inside a settled drop: there is no
  stand-alone claim and no restore.
- **The drop that hands its record out** — `burrow_unref_charged`: the same drop for a caller that cannot
  hold the payer's space still (a Loom's poll thread beside its owner's exec). It returns whose pages and
  how many, and `proc_page_refund` looks for that space under the process table's lock. The two below are
  built on it.
- **The settled drops** — `burrow_unref_settled` / `burrow_unref_settled_in`
  (a handle drop) and `burrow_release_mapping_settled_deferred` (a mapping
  drop, deferred like its unsettled twin) — run the decrement, the `{0,0}` dual
  decision and the claim in **one** hold of `v->lock`, and return the refund as
  a scalar so the caller applies it **outside** the leaf lock. `payer` is the
  exact AddrSpace incarnation; `NULL` settles nothing, which is how a caller
  whose policy predicate fails opts out. The refund is nonzero only on the drop
  that qualified. Every handle drop and every mapping drop in the tree funnels
  into these two cores (`burrow_unref*` and `burrow_release_mapping*` are their
  no-payer forms).

#### AS-R9: the claim/drop/restore window was a use-after-free, not an over-charge

This dossier previously described a stand-alone claim and a
`burrow_charge_restore` that put a claim back when the caller decided not to
settle — callers claimed **before** the drop and restored after one that did
not free — and called the window's failure mode "stated and asymmetric: a
concurrent settler that sees the momentarily-cleared record simply skips, so
the charge outlives its region until the payer's next release point — an
over-charge on the payer, never a refund to a Proc that did not pay." **Both
halves of that were wrong.**

The Burrow's lock serialised each of the three operations and none of the gaps
between them. After a drop reported non-final, another holder could make the
**final** drop before the restore ran. Two independent failures follow:

1. **The restore writes through a dead pointer.** `burrow_free_internal`
   clobbers `magic` and returns the slot to SLUB, which does not zero it, so the
   write lands on a slot that is either still free (`magic == 0` →
   `extinction`, a whole-system kill reachable from an ordinary pair of
   concurrent closes — the dominant outcome), already reissued with no charge
   recorded (the payer's charge is **planted on an unrelated region**; it
   becomes a wrong refund only if that region is never
   `burrow_charge_record`'d, since that call overwrites unconditionally, and is
   later settled against the same AddrSpace id), or already reissued **with** a
   charge (the restore's `charge_pages != 0` arm fired
   `extinction("... re-charged mid-settle")`, whose own comment asserted that
   case cannot happen — a **fabricated** fault). It could also race a
   concurrent `burrow_create` initialising that slot.
2. **The settlement is lost.** The holder that actually frees the region reads
   the momentarily-cleared record, claims nothing, and refunds nothing — so the
   payer stays charged for pages that no longer exist.

The repair (corona `4c3289b1b`, 2026-10-05; backported to main 2026-10-19) is
the settled drops above. A drop that does not qualify leaves the record
**alone**, so the holder that does qualify still finds it; a drop that
qualifies takes it under the lock, so settlement is exactly-once. Neither form
touches `v` after the reference it dropped is gone, which is why no caller
needs a surviving reference. `burrow_release_mapping_settled_deferred` keeps
its twin's deferred contract — hand back the dead Burrow rather than free it
under the caller's `as->lock` — and qualifies on `freed`, or on the payer's **last** mapping of a
region that is shared out or that no handle holds, reading `shared_out` under that same lock:
being monotonic false → true, observing it at drop time rather than before the drop can only
**add** a reason to settle, never miss one that mattered.

**One implementation per decision (AS-R9 self-audit).** The first cut of this
repair left the `{0,0}` dual-counter decision written *twice* — once in
`burrow_unref_freed` / `burrow_release_mapping_{freed,deferred}` and again in the
settled forms — which is the same drift hazard the claim refactor above exists to
avoid, reintroduced one layer down. It also left
`burrow_release_mapping_deferred` with no callers at all, since
`vma_free_deferred` had moved to the settled path. The two unsettled forms that
have callers are now thin wrappers over the settled ones (the mapping-freed form
adding only the inline free its non-deferred contract promises), so each decision
has exactly one copy and a caller that holds no charge record still has a name to
call that does not make it pass NULLs; the callerless deferred one was deleted
(the AS-R9 backport's audit, P3-1). The settled forms carry the *historical* extinction
bodies, so the wrappers' messages are unchanged; none of those bodies is in the
`tools/test-fault.sh` matched set, so they are prose rather than tooling ABI.

Five callers were migrated: `loom_drop_pin_settling`, Loom's displaced
registered-buffer pins, Weft's share unregister and owner orphan sweep, and the
eager-ANON arm of `vma_detach_range_in` (through `vma_free_settled_deferred`,
of which `vma_free_deferred` is now the no-payer wrapper — [[sub-kernel-vma]]).
On main the stand-alone `burrow_charge_claim`, `burrow_charge_restore` and
`burrow_is_shared_out` were then **deleted** rather than kept (corona, which
had kept the pair for its older `SYS_JIT_DESTROY`, took the deletion when it
merged main on 2026-10-21): `SYS_JIT_DESTROY` settles by footprint since B-2a
and never used them, so after the migration
nothing called them, and a claim that can be taken outside a drop is the
primitive this defect was made of.

Witnesses: `burrow.settled_drop_retains_nonfinal_charge` (a non-final drop
leaves the record for the final one, which settles it exactly once),
`burrow.settled_drop_exact_payer` (a NULL payer and a non-payer's final drop
settle nothing, with the payer's own final drop as the positive control one
variable away), `burrow.settled_mapping_drop_defers_free` (the mixed-holder
order: the handle drop leaves the record, the last mapping drop settles it and
hands back the dead Burrow unfreed), and two pins on a premise
`SYS_JIT_DESTROY`'s keep-the-charge arm rests on — that a refused unmap is NO
teardown: `burrow.unmap_failure_leaves_mapping_attached` (seven refusals, the
mapping and the record intact after each, a correctly-shaped unmap as the
control) and `burrow.unmap_interior_start_refused` (the one refusal that is
load-bearing rather than defence in depth).

`charge_pages`, not `charge_as_id`, is the held sentinel — a charge of zero
pages is meaningless, so zero pages IS "nothing held" (ids start at 1, but the
rule does not lean on that).

**The release rule is user-voted and is not "follow the pages".** A detach
settles on `freed`, or on `last` with `shared_out` or without a handle, decided inside the drop
(above). `freed` is
sufficient — if nothing holds the
region, this Proc certainly does not — but not necessary: once a region is
shared out, or shared with a fork's child, and this Proc has unmapped **all** of it, the Proc
cannot reach those pages,
and charging it for memory it cannot touch caps it for nothing. From there the
consumer's shared-mapping axis accounts them, or the child, which pays for the block itself.

`last` is the range detach's finding ([[sub-kernel-vma]]): no other mapping of this space names the
block. Until 2026-12-24 any piece of a region shared out settled the whole charge, so a sharer
could cut off one page, detach it, and go on holding the rest for nothing (only a holder of
`CAP_HW_CREATE` can share out); and a parent got nothing back while a fork's child still mapped the
block. Two payers have no record on the Burrow, which names one space: the fork's child and an
executable's whole segment. Their mappings carry `VMA_FLAG_WHOLE`, and the same drop gives back
the block's pages with the last of them, whoever holds the block by a handle: such a mapping can
never be written, and a ring registers only what can, so the handle is never that space's own.

Three gaps are known. A region shared out settles though the sharer's own Loom still pins it, so a
holder of `CAP_HW_CREATE` can keep a block that nobody counts. A payer whose Loom pin outlasts its
last mapping, while a child maps the block, gets nothing back when the pin drops, for
`burrow_unref_charged` hands out the record only with the drop that frees the region. And a sharer
that detaches after `SYS_WEFT_SHARE` and before the claim leaves its record to the registry's pin,
which the claim passes to the consumer, who settles nothing (these two count too much, never too
little). The first two end when a ring's buffers are counted where the ring's handle is, which is not
decided yet.

**`written_past`**: something writes the block past the mapping of the space that attached it. Set
once, by `burrow_note_written_past`: by `SYS_WEFT_SHARE` in the hold of `as->lock` that admits the
share, before anybody can claim it; by `loom_resolve_buf` in the hold that finds a registered buffer;
and for a ring's own block when it is made. A block so marked is no longer one that nobody writes,
sealed or not, so `clone_one_vma` refuses to share it with a fork's child ([[inv-i44]]). A debugger's
write needs no mark: it stops at a page its target may not write.

`shared_out` rather than "does anything still hold it" is load-bearing: the
Proc's *own* other claim — a Loom pin on its own buffer — also keeps the region
alive, and there the charge must **stay** until that claim drops. The prior art
was surveyed and the three answers genuinely differ: Linux memcg keeps the
charge with the allocator and reparents on death, seL4 lets it follow the
capability holder, Zircon counts shared pages in every mapper. Thylacine's dual
axis takes seL4's answer for the sharer half.

A nonzero claim also replaced the older "is this an eager anon VMA" boolean
outright, and is **strictly narrower**: an eager region that was never charged
now refunds nothing instead of a recomputed occupancy. Attribution rather than
an enumeration of shapes.

### A private image's payer record (2026-11-13; operator vote 118)

The charge record above is keyed by an address-space id and settled by the
drop that frees the region. That serves an eager region with one holder. A
private FILE Burrow (vote 114) needs more. Its pages are charged as faults
mint them, possibly by a forked holder that cannot name the payer by id, and
its last mapping may be any holder's. So it carries its own record:
`payer_record`, `payer`, `payer_charge_pages`, `payer_exempt`, and
the `paid_next`/`paid_prev` links of the payer's list
`AddrSpace.paid_burrows`. Every field but `payer_record` lives under one global
leaf lock, `g_payer_lock`. It is global because a dying space must reach
every record that names it without taking the Burrows' locks in some order,
and it costs nothing visible because a mint is a 9P read away. Nothing is
acquired inside it; the charge and refund are the space counter's CAS loops.

The invariant: `payer_charge_pages` is the Burrow's resident page count (for
ANON_SHARED, plus its pagemap's node pages, operator vote 121) plus at
most one page per address space that a fill has charged and is installing
(charge and install in one hold of the faulting space's `as->lock`, no sleep
between -- one in flight per space; a shared anonymous Burrow, below, can have
several spaces mid-mint at once), and a non-NULL `payer` has paid exactly
`payer_charge_pages`. The law is [[spec-payer]]'s, model-checked since
2026-11-14 for both classes.

- `burrow_payer_set` marks the Burrow record-paid and links the payer, once,
  before the Burrow is published. It admits FILE and ANON_SHARED only and
  extincts on any other type.
- `burrow_mint_charge` charges up to `want` pages to the payer, cut to its
  headroom, and adds them to the record. A lapsed record is first handed to the
  faulter, which is charged the whole residency as well. The cap binds unless
  both the payer and the faulter are exempt (audit round 34 F6: the payer's
  recorded exemption alone used to waive it for any holder). Callers charge a
  page right before installing it, never across a read (round 34 F1).
- `burrow_mint_headroom` answers how many of `want` the same charge could
  take now, charging nothing; the cluster sizes its window with it.
- `burrow_record_install` (the ANON_SHARED fault, vote 121, and a private
  image's FILE fills, vote 124) installs a minted page with
  the nodes its slot's path lacks charged through the record as well, all of
  them or none (`pagemap_install_paid` with the record as the node payer), on
  a mint's terms: the same payer choice, so a node charge can hand a lapsed
  record over and the caller adopts after it too; a node a racer made
  unnecessary is refunded like a loser's mint. No path takes a slot out of a
  record-paid Burrow, so its nodes live until `pagemap_destroy`, and the free
  refunds them with the record. A private image is never cached, so the
  image-cache strip never takes its slots either.
- `burrow_mint_refund` takes back mints that did not end resident, from
  the record and from whoever pays now. A hand-over charged the new payer the
  whole record, so the refund always belongs to the current payer.
- `burrow_payer_release` refunds the record whole to the current payer and unlinks
  it. The drop of the last mapping does that in its own hold
  (`burrow_release_mapping_settled_deferred`, 2026-12-25), so the budget is right
  before the memory is freed, whoever frees it
  (`shared_anon.the_budget_is_back_in_the_hold`; audit round 29, F3). For any other
  last drop the FILE and ANON_SHARED free arms do.
- `burrow_payers_lapse` runs in `addrspace_destroy` after the drain
  ([[sub-kernel-addrspace]]). Every record still naming the dying space drops
  its payer and keeps its count, so the pointer never outlives the descriptor,
  and the next mint hands the record over. It lets go of `g_payer_lock` after each
  256 records, for every mint of the machine takes it (`long_loops.records_lapse`).
- `burrow_map_in` tells the stake of a fresh mapping into the payer's space that
  the space pays (`vma_payer_mark_fresh`, [[sub-kernel-vma]]).

What a lapsed record leaves -- resident pages no live space pays for until a
survivor mints -- is the residue ARCH section 28 I-32 states, bounded per
survivor by the private images and shared anonymous Burrows it maps.

### Shared anonymous memory (2026-11-14; operator votes 117 + 119)

`BURROW_TYPE_WATERHOLE` is the memory behind an open file ([[sub-kernel-waterhole]]): the
sparse pagemap with every page installed at creation, nodes charged to the pool alone, no
payer. `burrow_create_waterhole` asks `sched_loop_pause` after each page ([[sub-kernel-sched]]),
so its caller holds no lock, and answers NULL to a thread that is to die. `burrow_map_waterhole` is its only way into a space: it inserts the VMA, marks it
`VMA_FLAG_SHARED_IN` and charges the whole object (`addrspace_charge_shared_map`).
`burrow_fill` then puts every leaf in before the call returns, as for any memory that is there
(below).

### Memory that is there has its leaves

A call that hands out memory which is there when it returns owes its caller the page tables too
(ARCH 6.5; S29-650): had at the first touch, they are refused at the first touch, and that ends the
program. `burrow_fill(p, v, vaddr, length)` is called in the hold that made the mapping and lets the
lock go. Its callers are the attach, `map_shared_for_proc`, `weft_map_claimed`, both Loom setups, the DMA,
MMIO, BAR and host-memory maps, and the sealed code region. `burrow_pages_there` answers where a page is
and with which MAIR index it is mapped, for these types; the fault path asks the same function, so a leaf
that a protect or an unmap took out comes back as it was. Lazy memory, read-only files and a code region that
fills as it is written are not its business, nor is what exec maps.

A file's writable private copy is lazy memory whose pages are all there (`mmap_eager_copy`), and it owes its tables like the
others (S29-651: a loader at its limit was ended by its first store into a library's data). `burrow_fill_private` has them by
`burrow_commit` and not by `burrow_fill`: such memory may be forked between two holds, which shares its pages, and a leaf put in
after that has to copy the page and not to name it. It runs once what the copy replaced has gone, for it may wait for that. Refused, the
copy goes the way it would after an unmap, in pieces, and its pages and nodes are refunded by that though the caller still has its
reference; so the caller's own unwind is for a copy that was never mapped. The commit is told whose memory it is to put in (`commit(p, of, ..)`), and passes
over what a sibling has unmapped, protected or put there since: that came after the call, and the other pages have their tables all the same (S29-663).

It works 256 leaves a hold and 128 to a wait (`mmu_install_user_run`, [[sub-kernel-mmu]]). Each hold goes over what is left of `v` in its piece of the range and takes the pages and the rights from what it
finds: the lock was free, and a sibling that guesses the address may have unmapped it
(the rest is left out, and the call answers as if that had come after it), cut it with a protect (each piece gets the leaves that it may have) or put another
mapping there. A fork in between is refused, as for any memory that is mapped here. A thread that is to die is told so (`-T_E_IO`) and the mapping stands with the leaves so far:
the space may live on, and the next unmap finds it. Only `weft_map_claimed` has to take its own out ([[sub-kernel-weft]]). The caller keeps its reference to the Burrow meanwhile, so the address of `v` names it for certain, and the
attach's drop of it settles the charge, for it can be the last. That may be the payer's last hold and not the block's: if a sibling forks meanwhile the child maps the block too, and if another unmaps it here,
neither that unmap, for the handle is held, nor the handle's drop, for the child has a mapping, used to settle, and the space paid until its end (S29-673). `payer_unmapped`, set by the payer's last unmap that could not settle and taken back by a new mapping of the payer's (one that was lent to it is a guest's, and leaves it: S29-690), has the last handle do it, or, if the block is first shared out after that, the one who shares it (`burrow_shared_charged`, [[sub-kernel-weft]]). A
ring's pin is never beside a fork's mapping: a ring registers a block that may be written and marks it (`written_past`), and `clone_one_vma` shares neither. Witness: `burrow.settled_by_the_last_handle`, and `tools/test-burrow-ranges.py`, which found it. A page table that is refused in the first hold takes the mapping back out
in the same hold (`made_goes`), before a sibling has seen it; that is all there is for a sealed code region, one piece at most, which a range detach would not take. Later it goes piece by piece, whatever a sibling's protect has
cut it into (`made_rest_goes`; until S29-663 only the whole one was looked for, so a cut one stayed, paid for, behind a call that had said `-T_E_NOMEM`), and a thread that is to die goes on to the end of it (`long_loops.map_a_waterhole`).
The pieces may be as many as the pages, with a sibling's own memory between them. So a hold looks at `SCHED_LOOP_STRIDE` mappings side by side, all of `v` or none of it, takes a
piece of their leaves out or the mappings themselves (`range_goes`), and gives the CPU away behind that; one mapping a turn walked the list six times for each and paused nowhere (S29-668). A
private copy's pages may be a long unmap, so a hold that finds something to take first waits for those of others (`burrow_leaving_finish`) and looks again, for the lock was free; only there a thread that is to die ends early: `-T_E_IO`, and
only while something is left, which then stands as after any such end. With nothing left the answer is `-T_E_NOMEM`, at once (S29-676: a turn more, which waited first, could tell a dying caller that its mapping stood, and Weft then took a
sibling's of the same buffer). What is the call's is asked of each mapping (`made_piece`): one of `v`, and, of a kind that neither an unmap nor a protect cuts (`VMA_FLAG_SHARED_IN`: lent memory, a waterhole), exactly the call's extent. Until
S29-677 any mapping of `v` that touched the range went whole, also more of the same waterhole that a sibling had mapped there.
Witness: `long_loops.file_copy_has_its_leaves`, a copy of 600 pages in 600 pieces, refused: 256 of them a hold.

What the kernel unmaps without the program's asking goes the same way (S29-660): `burrow_unmap_made(p, v, vaddr, length)` takes out
the mapping of `v` that is exactly there, its leaves in pieces first (`burrow_made_leaves_ahead`), and neither looks whether the
thread is to die, for nobody would come back for the rest. It waits for no other unmap either: what it takes in its
last hold is one mapping. [[sub-kernel-weft]] is its only user.

`futex_id` names a waterhole and an ANON_SHARED Burrow to a
futex ([[sub-kernel-torpor]]): a counter's next value, set while the creator's reference is
the only one, never used again. It is not `shared_out`'s, which is set on a Burrow in use.

`BURROW_TYPE_ANON_SHARED` is the memory a fork shares: the phenotype's
`MAP_SHARED|MAP_ANONYMOUS` and a shared `/dev/zero` map through a descriptor
open for writing ([[sub-kernel-vivarium]]). Its backing is ANON_LAZY's -- a
pagemap, demand-zero -- and it is a TYPE, not a flag on a lazy Burrow,
because every private-lazy test in the tree is `type == BURROW_TYPE_ANON_LAZY`
(`vma_is_cow`, `burrow_clone_empty`, `lazy_release_admits`, `extend_admits`,
populate, swap), so each refuses shared memory by default; the census before
the build found every other admission (the share, Loom, weft) fails closed for
a new type as well. Admitted where it was named on purpose: the acquire's
liveness arm, the free, `reprotect_admits`, the DONTNEED arm of the release
core, `burrow_lazy_resident_count` and the tests' slot reader.

`burrow_create_anon_shared(size, payer, exempt)` is the lazy constructor with
the type, then `burrow_payer_set(v, payer, exempt)`: vote 119 is "the creator
pays", vote 118's record extended. The creating space pays every page any
sharer mints; its own leaves are free (`pays` in its stake, [[sub-kernel-vma]]);
every other sharer pays one page per leaf it installs, refunded at every
uninstall ([[sub-kernel-fault]], [[sub-kernel-vma]]). The payer's death lapses
the record; the next sharer to mint is charged the residency plus its page, and
gets back what it paid for its leaves. An unmap never releases a shared page, whoever's
mapping it is -- a sharer's unmap cannot know whether another space still maps
the page -- so the pages go at the free and not before ([[inv-i7]]). The free
arm refunds the record whole to whoever pays now (the last mapping may be any
sharer's), then destroys the map with a plain page free: the pages are this
Burrow's alone, because a fork shares the Burrow and never clones it
([[sub-kernel-addrspace]]), and the map's nodes were charged to no space
until operator vote 121 put them in the record.

The witnesses are `kernel/test/test_shared_anon.c`, each driving the real
paths (the phenotype's mint core, the fault arm, `addrspace_clone`, the munmap
and madvise cores) and taking a floor under every count it compares back to a
baseline: `shared_anon.fork_shares_the_page` (one physical page behind both
leaves; the private map beside it, one variable away, gets a copy; the fork
charges the child the private clone's footprint and nothing for the shared
page),
`creator_pays_every_mint`, `unmap_keeps_the_page`, `detach_keeps_the_page` (the
whole-mapping `burrow_unmap` reaches the release with no type check of its own,
where the munmap's range detach checks first, so the release's admission is
all that keeps a sharer's page; added 2026-11-14 after procs7's MS7 showed no
test reached that caller), `creator_death_hands_over`,
`install_loser_refunds` (a probe runs the rival's fault between the loser's
charge and its install), `protect_split_keeps_payer`,
`dontneed_keeps_contents`, `refused_mint_refunds` (a full pool before the
page, and before the map's first node, and a payer capped one page short of
that node: each refusal takes the mint back), `nodes_paid_by_record` (vote
121: across a two-level map the record and the payer's count hold every
node, the child pays only its leaf, and the free refunds it all) and
`node_charge_hand_over_adopts` (the creator pays when the child faults; the
payer lapses inside the mint, so the node charge makes the hand-over and the
fault adopts again), `node_charge_takes_all_or_none` (audit round 36 F2: a
payer with room for the page and one of a path's two nodes is refused whole,
and neither the record nor the payer keeps a part),
`node_leftovers_refunded` (round 36 F2: the pagemap probe lets the child build
the path in the first installer's window, and the first installer refunds the
two nodes it no longer needs) and `one_account_pays_for_a_fork` (a Proc on an
account of its own forks: the account pays for a shared page once, keeps paying
when the first space has gone, retains nothing, and is at zero after the last).

**No share record on the Burrow (operator vote 122, 2026-11-14; DEBUG-FS-DESIGN
3.4).** Vote 120's first build kept the image guards of every sharer on each
ANON_SHARED Burrow (`share_caps`, `share_guards`, `share_spaces`), found by a walk
of the target's mappings; audit round 36 F1 showed that walk unbounded, and the
record moved to the share family of the address spaces
([[sub-kernel-addrspace]], [[sub-kernel-proc]]). A Burrow carries nothing for the
image join; its type alone (`BURROW_TYPE_ANON_SHARED`) is what `vma_insert_in`
counts.

### The cross-Proc share

`burrow_share_into` makes one Burrow reachable from **two** Procs — the first
path in the tree that does. No handle crosses: the destination gets only a
mapping, and the capability is holding the namespace-gated fid that motivated
the share. It maps the **whole** Burrow — the signature carries no length,
because a share is always whole-region (`length = size`). The dual refcount is
what makes it safe, now spanning Procs: the mapping ref taken for the
destination keeps the pages alive independently of whatever the source does with
its own refs.

Its preconditions are the caller's to satisfy and are not checked: hold the
destination's address-space lock, and guarantee the Burrow stays live across the
call. Where the destination has no room (its budget for what others share in, its
cap of VMAs, no memory for the VMA) it answers `-T_E_NOMEM`, and -1 for a share
that cannot be (S29-699).

**It is no longer anon-only**, and the widening is the worked example of this
note's own prosecution rule being honoured rather than bypassed. Admissible
now: `BURROW_TYPE_ANON`, or a DMA Burrow whose hardware object carries one of
two **kernel-minted, create-immutable, mutually-exclusive** subtype bits —
`weave` (device-passive where it is shared: pinned Normal-WB RAM the device
only DMA-*reads*, pixels outbound) or `gpu_bo` (device-*written*: a render target or readback
destination). Plain DMA and MMIO remain structurally unshareable.

The two bits are not one relaxation with two names; **their safety arguments
differ and each lives on its own field.** The weave's is that the device only
reads one that is shared. The kernel does not see to that, its owner does: the
compositor has the device write into weaves of its own, the readback probes'
pages (S29-706), and shares none of those. The GPU BO's is that what the device may *write* is bounded by GPU-side
address translation that only the trusted device owner programs — a claim about
hardware the kernel does not itself enforce, which is why it is a distinct bit
carrying a distinct argument rather than a widened `weave`. Neither conveys
hardware authority: the client's PTEs are the same cacheable attributes an anon
share installs (never Device-nGnRnE), and the share prot is RW with the VMA
layer rejecting X, so W^X holds.

Note the pattern, again: both bits are set **only** by their own minting
syscall. Same discipline as `BURROW_TYPE_CODE` — the admissibility is a
property the kernel mints at creation, never one the caller asserts at map
time.

### The protect is one locked step, and the uninstall sits in the middle of it

`burrow_protect_in` is `vma_reprotect_precheck_in` -> `mmu_uninstall_user_range`
over the range -> `vma_reprotect_range_in`, under one `as->lock` hold
([[sub-kernel-vma]] owns the cut and the merge). Every refusal is decided
first, so a refused call costs the range's resident pages nothing -- not even
a re-fault. Then the leaf PTEs go, and only then does any `prot` change. The
order is the D-3b rule and `addrspace_clone`'s argument: hardware
resolves a PTE without taking `as->lock`, so a peer thread holding an installed
writable PTE stores with no fault, no kernel entry and no lock, and a writable
PTE must be gone before the permission that justified it is
(`cow.tla::BUGGY_PROTECT_KEEPS_PTE`; `NoWritablePteBeyondProt` is the witness).
The uninstall runs on a raise as well, because `mmu_install_user_pte` refuses a
mismatching install over a valid leaf: the next fault must find the slot empty
to install at the new prot. `mmu_uninstall_user_range` allocates nothing and
cannot fail, which is what lets it run ahead of the one thing after it that
still can -- no memory for a split piece -- and that failure leaves every prot
unchanged and merely costs the range a re-fault. A resident page keeps its slot
and its charge across a protect to none, as Linux keeps a `PROT_NONE`
mapping's contents; returning pages is `burrow_decommit`'s job.

The precheck admits ANON, ANON_LAZY, ANON_SHARED and FILE only
(`reprotect_admits`, in [[sub-kernel-vma]]). CODE is the I-42 pair -- one charge, two aliases, neither
a plain mapping -- and MMIO / DMA / HOSTMEM are [[inv-i34]] windows whose
permissions were conferred, not chosen. X is never a target; the mechanism
refuses it in the precheck and the boundary refuses it before any lookup.

### One clone per SOURCE Burrow: the fork's dedupe cursor

Until B-1a a lazy Burrow had exactly one VMA, so "clone per VMA" and "clone per
Burrow" were the same count. A protect (or a D-3b window) splits a lazy mapping
into pieces that all name ONE Burrow. A clone per piece, with a COW share of every
resident page of the source, would leave the child holding k shares of every page while being one holder,
charged k x the resident count, and the parent unable to take a page in place
until the child died (`cow.tla::BUGGY_CLONE_PER_PIECE`, violated by the
initial state: the fork itself is the bug). `struct Burrow.clone_cursor` is
the fix: the first piece `addrspace_clone` meets mints the clone and parks it
on the source's cursor; later pieces of the same Burrow map that clone, and each shares into
it the pages of its own addresses. The cursor means something ONLY to one `addrspace_clone`,
from its first piece to its last walk, and the space stands still between them: that walk clears
every cursor, on every outcome -- a
cursor that outlived the clone would name a Burrow a failed child's drain may
already have freed. Nothing else reads it ([[sub-kernel-addrspace]] owns the
clone; `cow.clone_dedupes_split_pieces` counts exactly two holders per page).
An ANON_SHARED Burrow never reaches the cursor: the fork maps the source
itself, every piece of it ([[sub-kernel-addrspace]]).

The clone is made empty (`burrow_clone_empty`: the source's size, no page, one handle) and
filled a piece at a time. `burrow_clone_some(as, v, clone, at, most, exempt, c, &stop)` finds the
first resident page of the mapping `v` from `at` on, takes at most one node of the index and
`most` slots, clears their leaves in `as` with the tables kept (`mmu_clear_user_range`; the caller
ends the clear before its hold does), and shares the pages (`pagemap_share_leaf`,
`clone_take_share`: one `cow_page_get` for each, in the hold that writes the slot). It returns the
pages and nodes the clone has more, which `addrspace_clone` charges to the child, and where the
next piece begins. When a node could not be had it returns -1 with no page shared, and the
fork fails: the child's end puts back exactly the shares taken.

`burrow_create_file` names the system cache as its map's node sponsor: [[sub-kernel-pagemap]].

`burrow_create_file` also takes the Burrow's **exec class** (`file_exec`, the
Image key's `exec`): the fault arm syncs every page filled into an exec-class
Burrow, and `vma_args_ok` refuses an executable mapping of a FILE Burrow
outside the class (audit round 32 F2; [[sub-kernel-fault]], [[sub-kernel-vma]]).

## Data structures

`struct Burrow`: magic, type, size, page count, the lock, the two counts, the
charge record (`charge_as_id` / `charge_pages` / `shared_out`), `retain` (the record of the accounts
that can keep this memory alive, NULL until the first claims it; `burrow_retainee` says how much that
is, the whole block for contiguous memory, and for a DMA wrapper answers with its object's own record, for a device window or file pages
with nothing; the free lets go of it, and the claims outlive the Burrow: [[sub-kernel-retention]]), B-1a's
`clone_cursor` (the fork's per-source dedupe slot, meaningful only under the
source's lock during one clone -- NULL at all other times), `offered` (above), and then a
union-by-convention of per-type fields — `pages`/`order` for contiguous
backings, a hardware-object pointer and PA for the foreign ones, a Spoor plus
file offset plus, for file-backed, the file's identity, which the maps listing
reads (`file_devno`, the whole 64-bit devno, and `file_qid_path`; the Image
cache's key is read from the Spoor, [[sub-kernel-image]]; round 6 F10 retired
`file_qid_vers` and `file_dc`, written at create and read by nothing) and `spoor_kept` (the Image
cache registered it, `burrow_keep_spoor`: its hold on the Spoor is a keep, which the free drops with
`spoor_unkeep` instead of `spoor_clunk`; [[sub-kernel-spoor]]) and `cached` (an entry of that cache
names it: a free then is an extinction, [[sub-kernel-image]]), the pagemap `pm` (32
bytes, embedded) shared between file-backed and lazy-anon
([[sub-kernel-pagemap]]).

The fields are not an actual union; each type leaves the others zero. That is
what lets the free arm's per-type double-free guards be simple null tests.

The charge triple is under the same `lock` as the counts. `shared_out` is
**monotonic** — a region is never un-shared in a way that returns the charge to
the sharer — which is why the settled mapping drop may read it at the drop
rather than before it: false→true only ever *adds* a reason to release, so the
later read errs in the harmless direction. (`burrow_is_shared_out` went with
AS-R9. It read under the lock too, but in an acquisition of its own BEFORE the
drop; the one read now sits inside the drop's hold.)

## Concurrency

See [[lock-burrow]]. Two guards beyond the counts, both use-after-free defenses:
the **both-counts-zero check on every acquire** (ref-ing a dead identity
resurrects it), and the per-type liveness switch — which was originally outside
the lock, safe only while the sole caller held a handle, and moved inside once a
sibling Thread could free the backing concurrently.

The lock was pulled forward as the precursor to the handle-table lifetime pass,
whose handle-put drops the Burrow ref *outside* the table lock — which is
exactly the situation that requires the Burrow's own refcount to be
independently safe.

A third reader arrived with the Warp host-visible ring ([[sub-tapestryd]],
V-3b-1c-2b): `burrow_total_refs` sums *both* counts under `lock` and returns them
as one value. It exists because a caller reclaiming an **out-of-band** backing — a
QEMU subregion tapestryd owns, whose host bytes live *outside* this dual count —
needs a reclaim-safe `handle + mapping == 1` predicate, and summing the two
individual ACQUIRE accessors (`burrow_handle_count` + `burrow_mapping_count`) is
**not** that. Those are two separately-acquired lock-free loads whose operand order
is unspecified, so a peer CPU mutating one count between them can make the sum read
reclaim-safe while a reference is genuinely in flight — the first draft did exactly
this and a Fable round-2 caught it. The lesson generalizes past the caller: *a sum
of two lock-free counters is not one read* — a predicate over both counts must read
them under the lock that guards **the counts**, not merely under *a* lock (the
buggy draft held `as->lock`, which guards the VMA→Burrow link, not the counts). The
image cache asks for its own `handle==1 && mapping==0` the same way (`burrow_idle`,
2026-12-28). It read the two lock-free before, and the external proof it leaned on
(`g_image_lock` + ref-before-map) held for the pages but not for which reference was the
last ([[sub-kernel-image]]). `burrow_total_refs`
takes a non-const `v` (it locks) and returns 0 for a NULL/dead Burrow — never a
reclaim-safe 1.

## Invariants enforced

[[inv-i7]] — the pages live iff at least one count is above zero. Both
directions are failures: freeing early is a use-after-free, freeing late is a
leak, and the model checks it as an iff for that reason. For ANON_SHARED that
iff is the whole of the page lifetime: no unmap, decommit or DONTNEED releases
a shared page, only the free does ([[spec-payer]]'s `NoFreedLeaf`; its
`BUGGY_UNMAP_RELEASES` keeps every book exact while freeing a page a peer
still maps, which is why the law is not an accounting one).

[[inv-i32]] participates through `burrow_backing_pages`: this layer is where a
Proc's page charge is computed, and the eager types charge occupancy at create
while the lazy type charges per page at fault, because a free reservation that
charged its whole extent would defeat its own purpose.

It now participates a second way, and this half is the one an audit should
prosecute: the **refund** is attributed rather than inferred. Two defects in
opposite directions made the case. In one, a Loom registered-buffer refund went
to the Loom's owner on the argument that registering requires a loom fd from
that Proc's own table — an argument that proves who owns the *Loom* and says
nothing about who paid for the *buffer*, so a consumer could be refunded for a
sharer's pages (an under-count, inflating a non-exempt Proc's budget, reachable
through the public API). In the other, nothing settled the sharer's charge at
all: the last drop was the *guest's* teardown, in another Proc, holding that
Proc's lock, structurally unable to name the payer — pages leaked per closed
flow. **Neither is visible from the region's shape**, which is exactly why the
payer had to become a recorded fact.

The second one had no live bound breach only because the leaking daemon happens
to run as the system principal, which is exempt — a coincidence of two
independent gates rather than an enforced property. That is worth keeping as a
reasoning pattern: *a bound that holds only because of who happens to be
running is not a bound*, and the first non-exempt driver on that path converts
it to a real monotonic leak.

**A release runs BEFORE its mapping goes, and the free refunds nothing**
(B-1a', the law of [[spec-capacity]]). Once one Burrow has several VMAs, the
detach path's refund could no longer be the whole Burrow's resident count per
piece (B-1a's under-count, fixed then by a per-piece `burrow_decommit` in the
exact-match detach); B-1a' made the refund the range core's own:
`vma_detach_range_in` calls `burrow_release_lazy_range_in` over every plain
ANON_LAZY mapping's overlap while the mapping still names the slots, and only
then trims, splits or removes it. `burrow_free_internal` is Proc-agnostic -- it
puts every resident page and frees every node UNCHARGED -- so a Burrow freed
through a detach must arrive empty of anything this address space paid for;
the D-3b window inside a touched lazy mapping (the B-1a audit's F5) is served
by the same core and so releases its window's slots by construction. The
operator's memory bar -- relinquished memory returns -- is
`sys_burrow.detach_piece_frees_only_its_pages` and the six `detach.*` tests.
`BURROW_RESERVE_MAX` is the burrow window since B-1a' (it was 1 GiB; the
detach's own 256 MiB `BURROW_ATTACH_MAX` bound is gone): a reservation costs its
struct and nothing per reserved page, so its size is not the resource -- the
pages touched (and the nodes that index them) and the mappings held are
(`detach.lazy_over_256mib_detaches`, `detach.four_gib_reservation_round_trips`).

[[inv-i44]] — two of its mechanisms sit in this file since B-1a: the
uninstall-before-prot order in `burrow_protect_in` (a writable PTE never
outlives the permission that justified it), and the one-clone-per-source
cursor (the per-page share count equals the number of address spaces holding
the page). Both have a named buggy cfg in [[spec-cow]].

## Error paths

Constructors return NULL on allocation failure, having released anything they
took. `burrow_map` returns -1 on misalignment, zero length, an address-space
overflow, an address above the user ceiling, a W+X protection, or a VMA overlap —
and `-T_E_NOMEM` when the slab has no Vma or the address space is at its VMA cap
(the resource refusal reported as one since B-1a' round 4, F18) — with no state
changed on any of them.

Everything else extincts, because everything else is structural: a null or
corrupted Burrow, a ref on a zero-zero object, an unref below zero, a free with
a count still held, a double-free of any per-type backing, an invalid type.

The address-space ceiling check carries a static assertion tying it to the
page-table layer's own bound. It was added because one map path accepted an
out-of-range address and deferred rejection to the page-table walk — too late,
because the VMA had already been inserted.

## Performance

Refcount operations are a spinlock acquire around a few integer operations. The
free path is the expensive one and it is off the lock. The eager constructors
zero their whole chunk at create; the sparse types zero one page per fault,
which is the point.

A chunk can be 256 MiB (`SYS_BURROW_ATTACH`), and a populate the whole budget.
`burrow_create_anon` takes its block with `KP_ZERO_LATER` and zeroes it 256 pages at a time
(`pages_zero`, which passes over a page that says it is clean, [[sub-kernel-mm-phys]]), and `burrow_lazy_populate` fills page by page; both ask
`sched_loop_pause` in between and answer a dying thread as they answer a full pool,
with everything given back (the block unwiped: it has had nothing but zeros written to it). So neither may be called under a spin lock.
`SYS_BURROW_ATTACH` zeroed under `as->lock` until 2026-12-25, and every page fault
of the process waited for it. It charges under the lock, makes the block without it,
and takes it again to find a place and map. With no place left the block and the
charge go back (`long_loops.attach_with_no_room`). The creator's handle is dropped
in that second hold: after it, a sibling's detach could drop the mapping first, and
the handle's drop, which settles no charge, would be the last.

## Prosecution

- **The free decision must stay under the lock and the free must stay outside
  it.** Moving the free inside nests the buddy lock under the Burrow lock on one
  path while the map path nests it outside — the cycle.
- **Every new backing type needs four arms**, not one: a constructor, a free
  arm, a liveness case in the mapping acquire, and a decision about whether it
  is eager or sparse. The switch statements extinct on an unknown type, so a
  missed arm fails loudly — but only when that type is exercised.
- **A new eager creator must charge through `burrow_backing_pages`**; a new
  order-0 per-page path must not.
- **The magic must stay at offset 0** and be cleared before the object is
  returned to the slab.
- **Cross-Proc sharing admits ANON plus the two kernel-minted DMA subtype
  bits, and nothing else.** ~~anon-only~~ — the widening happened, and it
  arrived carrying exactly the hardware-isolation analysis this rule demanded
  rather than a relaxed type check, which is the outcome the rule was written
  for. The rule now binds the new boundary: a third admissible kind needs its
  **own** argument on its **own** field. `weave` and `gpu_bo` are separate bits
  precisely because device-read and device-written are different claims, and
  collapsing them into one "shareable" flag would silently extend the weaker
  argument over the stronger case.
- **A share-admissibility bit is minted, never asserted.** Any path that lets a
  caller set `weave` or `gpu_bo` outside its own creating syscall breaks the
  same rule `BURROW_TYPE_CODE` exists to enforce for executability.
- **A charge is settled inside the drop, and a claim is read-and-clear.**
  Claiming after a freeing drop reads a dead Burrow; claiming before the drop
  and restoring after a non-final one writes through a dead Burrow when another
  holder's final drop lands in the gap (AS-R9) — so the claim exists only
  inside the settled drops, and a new settle site uses one of them, never a
  claim of its own. Making the claim non-clearing lets two racing settlers both
  refund, which under-counts — the direction that breaks the bound.
- **Never snapshot the VMA to reach the Burrow across an unmap.**
  `burrow_unmap` frees the `Vma`, so `vma->burrow` dangles the moment
  it returns. Snapshot the Burrow pointer first.
- **`charge_pages` is the sentinel, not `charge_as_id`.** Zero pages is
  "nothing held"; the id is the KEY -- the paying address space, never a pid,
  because a pid survives an exec and an address space does not.

## Seams

- **[[seam-kobj-handle-release]]** — the hardware-backed types hold a reference
  to a separately-refcounted object, so the user's handle to *that* object and
  the user's mapping of *this* Burrow can be dropped in either order.
- `burrow_unmap` and its two space forms still match a VMA's range exactly;
  the range form is [[sub-kernel-vma]]'s `vma_detach_range_in`, which both
  detach syscalls use. The exact-match removers remain for the paths that own a
  whole mapping (the weft share, the hardware maps).
- The fork clone's node pages are uncharged as built ([[sub-kernel-pagemap]]
  Seams).

## Caveats

**The header's own summary contradicts its own enum, in the same file**
(re-verified 2026-08-16, unchanged). The preamble says the backing type is
"`BURROW_TYPE_ANON` at v1.0; PHYS at Phase 3; FILE post-v1.0" and, twenty lines
later, "At v1.0: `BURROW_TYPE_ANON` only" — while sixty lines below that the
enum defines **six** types, including the two sparse ones and the
executable-memory one, each with a substantial comment of its own. The stale
text is the file's opening, which is what a reader reads first.

Two arcs have since landed through this file — the charge record and the share
widening — and both wrote extensive, careful comments *at their own sites*
while leaving the opening summary alone. That is the normal and locally-correct
behaviour, and it is why an opening summary decays faster than anything else in
a file: every author is drawn to the line they are changing, and nobody's change
is ever *about* the preamble.

The model is three types behind for the same reason, and that gap is
substantive rather than cosmetic: it predates the sparse backings entirely. See
[[spec-burrow]] for what that does and does not leave unproven.

## Exact payer retained after process exit (AS-2a)

The settled drops take the exact live AddrSpace instead of consulting a Proc
(`burrow_unref_settled` is the Proc wrapper). The asynchronous caller holds a
descriptor pin, and since AS-R9 it settles
through the drop itself: `burrow_unref_settled_in(b, as, &refund)` takes the
record inside the hold that decides finality, so only the drop that destroys the
storage refunds, exactly once, to the pinned address space. (This section first
prescribed claim before the release and restore on a nonfinal drop; AS-R9 showed
that shape writes through a freed Burrow when another holder's final drop lands
between the two.) The leaf lock and claim-once semantics are unchanged; no PID
lookup or successor image can receive the refund. A native test destroys the
Proc, rejects a fresh address space as payer, and settles the pinned original
account after the last buffer release; tests read a live record under its
leaf lock rather than claiming it. The stand-alone claim/restore pair, in both
its Proc form and the exact-AddrSpace `_in` form AS-2a added for this cleanup,
is deleted (above). The legacy shared-out
detach policy is unchanged, and the new MM hierarchy is not implemented here.
Evidence is in ASYNC-SERVICE-SELF-REVIEW.md, whose claim/restore paragraph
AS-R9 superseded (noted there).

## Provenance

The dual refcount was specified before it was built, and the specification's
three counterexample configurations are the three ways to get it wrong — free
when the handle count hits zero, free when the mapping count hits zero, never
free. The lock came much later, when the first heavily-threaded server made the
race reachable, and its arrival is what made the two-site free decision a
problem worth naming.

**The charge record's own test fixture nearly proved nothing.** Its two Procs
initially both sat at pid 0 — the value `proc_alloc` stamps before the fork path
assigns a real one — so the payer check matched by *coincidence* and the test
would have passed without exercising attribution at all. Giving the two Procs
distinct pids is what turned it into a test. It is the same class as any
fixture whose default state happens to satisfy the assertion: the fix was in the
fixture, and nothing about the assertion looked wrong.

The two regressions were then **revert-probed on distinct assertions** — undoing
the Loom-side claim fails only the foreign-charge leg, undoing the `shared_out`
arm fails only the payer-settles legs, and neither masks the other. Two fixes,
two independently-failing tests, which is the bar a single test covering both
would have quietly missed.

[[chg-2026-09-06-burrow-borrowed]] re-verified this after a same-day-tie stale
flag. The only burrow change since the 2026-08-24 update is `3de39ad0`
(V-3b-1c-2b round-3, 16:29 the same day) — a COMMENT-only refinement of
`burrow_total_refs`'s rationale from round-2's "IRQ-preemptible" to the true
"SMP cross-CPU" (masking cannot serialize two CPUs; only `v->lock` can), and this
dossier's prose already carries the SMP reasoning ("a peer CPU mutating one count
between them"). The code is unchanged. Borrowed — nothing owed.

## PCI mapping lifetime and routing protection (2026-09-17)

`burrow_create_mmio_range` retains a whole MMIO claim while mapping a page-aligned
subrange; its stored PA is the subrange base. `burrow_create_pci_mmio` additionally
retains the owning PCI object, after checking MSI-X page exclusions. MMIO Burrows
may therefore hold both `kobj_mmio` and `kobj_pci`; freeing drops both references.
This prevents reassignment of a function while its old register mappings live.
The hostmem constructor independently rejects protected table/PBA pages, so a
valid shared-memory descriptor does not circumvent routing isolation. The guest
PCI mapping lifetime and hostmem alias tests pass. [[abi-pci-windows]].

## B-1a': the pagemap arms, the range release, the window (2026-09-23)

Every `filepages` reader and writer in this file became a pagemap call, and
the discipline each kept is unchanged in substance. Every page this file
mints comes from `alloc_user_pages(.., exempt)` since the round-1 close -- the
eager `ANON` and `CODE` chunks (`burrow_create_anon(size, exempt)` /
`_code`), the populate's pages, the clone's node pool -- and returns its pool
charge at `free_pages` wherever it is freed ([[sub-kernel-mm-phys]]); the
creators' `exempt` is the calling Proc's (`proc_resource_exempt(p)` at the
syscalls, exec's own, `true` for the vDSO), because the machine-wide bound is
decided at the allocation now, not at a charge. `burrow_lazy_populate`
(exec's writable-segment fill) installs each page with `pagemap_install(&v->pm,
&v->lock, slot, pg, as, exempt, &winner)`, so the map's nodes are charged to
`as` on top of the run's own whole-run charge; a refused install (a cap hit or
a node OOM) breaks the run off and the all-or-nothing unwind takes every page
back through `pagemap_take` (the nodes it empties handed back and freed outside
`v->lock`, uncharged from `as` inside the take) and puts them through their
share count. `burrow_lazy_swap_slot` is `pagemap_swap`; `burrow_lazy_slot_kva`
is `pagemap_get`; the mapping-acquire liveness check for the two sparse types
is `pagemap_live` (an empty map is the normal state; a dead one is the UAF the
`{0,0}` guard already covers); the test helpers install through the same
install-once and read through `pagemap_get`.

`burrow_release_lazy_range_in` admits a plain ANON_LAZY mapping only
(`lazy_release_admits`: a Burrow with the right magic and type, not
`SHARED_IN` -- a shared-in mapping is the sharer's commit, never this space's
charge; a guard has no Burrow) and `[lo, hi)` inside it, maps the range to
slots through `burrow_offset + (lo - vaddr_start)`, and loops
`pagemap_take_next` from the first slot to the last, ending on the take's own
answer (`if (!pg) break;` -- NULL iff nothing was taken; the round-1 audit's
F3: the loop ran on its own unclamped bound, which a mapping past its
Burrow's end would have spun, and `vma_alloc` now refuses that shape at the
one constructor, [[sub-kernel-vma]]): each present node's page
is put (`cow_page_put`; the buddy gets it only from the last holder), the
nodes the take emptied are freed outside `v->lock`, and `freed` counts SLOTS,
not pages returned -- this address space stops mapping the page either way, so
its RSS drops whether or not a co-sharer keeps the page alive (LINEAGE L-4b).
The pages' uncharge settles once at the end for the whole overlap; the nodes'
settled inside each take. The walk is by resident slot, never by slot, because
a reservation costs nothing and may be the whole window: a release must cost
what was touched, the bound `mmu_uninstall_user_range` keeps for the PTEs (the
B-1a audit's F2 shape) and `pagemap_walk_steps` witnesses.

`advise_release` is the same release over a RANGE of mappings: an
admission pass (`advise_admits_in`: contiguous cover by plain ANON_LAZY mappings from
`vma_next_overlap_in` and successors; a hole at the head, between or at the
tail, or any other kind of mapping -- eager ANON, FILE, hardware, a shared-in,
a guard -- answers with nothing changed: since B-1b `-T_E_NOMEM` for a hole
and `-T_E_INVAL` for another kind of mapping, Linux's madvise errnos, which
`sys_burrow_decommit_core` extends with the window's `-T_E_NOSYS` and the
native 84 flattens to -1), then the release, piece by piece
(`release_in_pieces`, `piece_end_in`): in each mapping the leaf PTEs first (the burrow_unmap
discipline: TLBI before any page reaches the buddy), then its pages. It spans the
pieces a protect cut, as Linux's `madvise` spans VMAs.

A piece is 256 resident pages, a mapping with none counting for one, so its cost
is what it holds and not the addresses it covers. Between two pieces the lock is
free and `sched_loop_pause` offers the CPU. Until 2026-12-25 the whole range went
under one hold of `as->lock`: every page fault of the process waited for it, and the
CPU ran nothing else. What a sibling maps into the rest of the range meanwhile is
released if it is plain lazy memory, and passed over if it is not: each mapping is
asked again. That is no promise lost. The advice and the sibling's calls overlap in
time, and `Decommit` in `specs/capacity.tla` takes one slot at a time. A thread that
is to die ends the call between two pieces with `-T_E_IO`
(`long_loops.decommit`, `.decommit_pieces`, `.decommit_of_what_changed`).

`burrow_detach_range(p, vaddr, length)` is the unmap of `SYS_BURROW_DETACH` and the
phenotype's `munmap`, for a range of any length. It has three steps.

1. *It gets ready* (`burrow_unmap_ahead`, `ready_in`). First it finishes what other calls'
   unmaps have taken and not yet given back (`burrow_leaving_finish`), and waits for a fork that
   copies the space ([[sub-kernel-addrspace]]). Then the leaves go ahead
   (`leaves_ahead`): those of all but the last piece, a piece at a
   time with the lock free in between. Such a piece is 256 leaves that are installed
   (`mmu_leaves_end`, [[sub-kernel-mmu]]), not 256 resident pages, or as many steps as finding
   leaves may take (`PIECE_STEPS`): 65,536 entries of page tables read or passed over, a mapping
   counting for 256 and so does a leaf table with no leaf. A hold waits for the other CPUs once,
   for the leaves of all its mappings. Nobody sees that: a touch puts a leaf back, and the
   next step takes what it finds. Only leaves that a fault brings back go this way
   (`leaves_return`), which is any memory's but code's. Lent memory's go since 2026-12-26 and a device window's since
   2026-12-27, when a window began to have all of its leaves from the call on, up to 49,152 of them (S29-655), also for a
   window that its driver placed below the kernel's own (`sys_burrow_detach_for_proc`): the window
   itself still ends in one hold (`may_leave`), for its claim has to be free when the call returns. A
   table that this empties goes back to the pool, and a touch may need one again, as it does in
   the program's own memory. Not so for a waterhole, whose touch never needs memory, not even
   after an unmap that was refused: `leaves_go_in` leaves it one leaf in each table that serves
   it, that of its last page there. A table with a leaf in it is given back by nobody, neither by this
   call nor by the unmap of other memory in the same 2 MiB. To keep the tables that this call
   empties was not enough for that (audit round 36, F2; `long_loops.lent_comes_back`,
   `.lent_and_refused`, `.lent_beside_own`). So a waterhole that is mapped many times in small
   parts leaves a leaf of each part to the one hold ([[sub-kernel-vma]] has the times; audit
   round 37, F4). One leaf for a table that several parts share would not do: a sibling may
   unmap the part it belongs to. A device window's
   leaves stay. If another call took something meanwhile, both again, four times
   at most (`READY_LOOKS`); then only the wait. The lock stays held after the last of it. A second
   look passes over the pages whose leaves have gone, so in dense memory it does not let the lock
   go and nothing more can be taken (`long_loops.unmap_looks_again`). In sparse memory it does, and
   a sibling that unmaps each time gets a turn at each look: without a bound the call went on as
   long as the sibling did (audit rounds 31, F2, and 32, F2; `long_loops.unmap_looks_four_times`).
   The steps have a bound because for a day only leaves had one, and a call that found none looked
   through 60,000 mappings in one hold (round 32, F1). The leaves go last because the wait is as long as the others' unmaps
   are, and what is touched during it would be left for the one hold (audit round 30, F2;
   `long_loops.leaves_go_last`).
2. *One hold decides and takes the range* (`vma_unmap_in`, [[sub-kernel-vma]]): every
   refusal first, then the whole range from its addresses. It releases 256 pages at most.
   A mapping past that leaves the list with what it holds.
3. *What left is given back* (`burrow_gone_end`), a piece at a time. `struct vma_gone` is on
   the call's stack and linked in `AddrSpace.leaving` until it is empty, and the call does
   not return before. Another call that helps (`burrow_leaving_finish`) takes a piece under the lock
   and frees what died of it after the unlock, into a `struct vma_dead` of its own. Until that is
   free its `struct vma_help` stands in `gone->helps`, and the unmap's call sleeps on
   `gone->unhelped` until there is none.

So a refused call changes nothing, a sibling finds the range mapped whole or not at all,
and when the call returns every page that nothing else holds is free: the space's budget, the
account and the pool have it back. Until 2026-12-26 a helper freed what it had taken and nobody
waited for it, so an unmap could return first, and a program at its account's limit be refused the
memory it had just given back (audit round 10 B, F2). For some hours after that a helper freed
nothing, which left all of it to one thread (below). Now it frees and is waited for
(`long_loops.the_unmap_waits_for_its_helper`, and on the host a sleeping unmap that ends inside its
helper). A thread whose death is decided does not wait. It clears `of` in each help and leaves, for a
helper always frees what it holds, and one that finds `of` empty touches the unmap's stack no more
(`long_loops.a_dying_unmap_does_not_wait`). The wait is as long as one piece takes to free. That
includes no server's answer: a file's last close sends its clunk and goes (`dev9p_close`). So it is
a brief one (`sleep_brief`, [[sub-kernel-rendez]]): a note that a handler may still take does not
end it. The helpers may end in any order. A thread that is to die ends the
call in the first step only, with nothing unmapped (`long_loops.dying_unmap`). The first form (2026-12-25, never on
`main`) unmapped piece by piece, and what a sibling mapped meanwhile could have it refused
after its first piece (audit round 28, F2).

What leaves is in no count of the space's: `vma_count` falls when a mapping goes out of the
list. That is why a long unmap finishes the others' first. It then takes its own in the
same hold, so at most one call at a time has more than a piece still to give back, and a
space has at most `PROC_VMA_MAX` mappings, as many again that leave, and 256 for each
short unmap (`long_loops.one_leaves_at_a_time`). Before that rule each thread in an unmap
could hold 65,280 of them, counted nowhere (audit round 29, F2). What the mappings leave dead, the
Burrows and the claims, has the same bound: who releases a piece frees it before it takes another,
so a thread holds the records of 256 mappings (`long_loops.help_frees_what_it_takes`), and those of
what its own hold took whole: a driver's own device windows, for which there is no such bound. Lent memory leaves
in pieces as the rest does (`may_leave` in `vma.c`).
While helpers left the dead to the unmap's call, that could wait for its CPU with as many as it had
mappings, and the next long unmap start beside it; and a waterhole's mappings did not leave at all,
so one call was owed a claim for each of 32,768 (leda's reading of the landing, 2026-12-26,
S29-581; `long_loops.waterholes_leave`). Two calls that give back at
once are two entries in `AddrSpace.leaving`, and either may end first
(`long_loops.the_older_ends_first`).

Two more calls have to know of what is leaving. A fork's copy begins only when nothing is
(`copy_begin`, `burrow_leaving_finish`): a page on its way out would be the child's for life. A
thread that is to die gives that wait up. The
anonymous merge maps free slots of a live Burrow, so `burrow_lazy_extend` takes none that
has more mappings than the list shows, and one with something leaving always has.

Of the tables that the hold empties, `GONE_TABLES` (64) go back in it, and the rest after it, in
pieces (`burrow_gone_end`). They are the first thing given back there: they stay paid for, no
other call finds them, and the free of a dead Burrow may close a file and sleep. One part no piece
cuts: a device window (MMIO, DMA, host memory of the program's own), its leaves and itself. Only
the holder of a hardware claim has one, and the claim is free when the call returns.

`MAP_FIXED` is the same three steps with the new mapping put in during the second
(`burrow_map_fixed`, `vma_replace_gone_in`), so there is no hole for a sibling's `mmap` to
land in. `burrow_protect` and `SYS_JIT_DESTROY` send their leaves ahead and change the rest
in one hold ([[sub-kernel-syscall-dispatch]]). A fork copies in pieces of its own
([[sub-kernel-addrspace]]).

Tests: `long_loops.detach`, `.detach_pieces`, `.kinds_that_leave`, `.dying_file_map`,
`.protect_refused_late`, `.map_over`, `.map_over_in_one_step`,
`.many_mappings`, `.no_struct`, `.refused_at_the_end`, `.refused_by_a_sibling`,
`.beside_what_leaves` (a fork gives back first what is leaving), `.mapped_where_it_leaves`, `.map_file_over`, `.fork_pieces`. The walk
of the list is one per piece, `protect.range_walk_is_linear`. `tools/test-burrow-ranges.py` runs this file with
`vma.c`, `pagemap.c` and `addrspace.c` on the host at every build: random calls against a
shadow of every address, more of them at each pause, among them an unmap that falls asleep
between its hold and its end, and a commit of memory (below), and alone never more than 256 leaves
or 256 pages in one hold. A hold that ends before its wait for the other CPUs is an error, and so
is the end of the last hold on copies that wakes no fork. Each run ends with an unmap of 400
mappings and a device window behind them, which may not leave with the others. A piece that ends with fewer leaves must have used up the steps
that finding them may take. It keeps its own account of who pays for an eager block, and
forks sealed ones. It models no page tables, files, devices or code, and one thread. Mapped
files are `tools/test-burrow-files.py`'s, at every build too: with `image.c`, and with
sessions that end while an unmap, a fork that finishes it, an exit or a pin holds the last of
an image; every file must then be closed once, under no lock.

At B-1a' the fixed map lost its unconditional PTE teardown:
the surgery is `vma_replace_gone_in`, whose detach uninstalls after its
refusals are decided, so a refused MAP_FIXED no longer costs the window a
re-fault. Its shape refusals are `-T_E_INVAL` now, its surgery's `-T_E_*`
pass through, and `burrow_map_fixed` passes the owner as the payer.

**An idle image's pages are spare** (S29-747, 2026-12-28). `v->spare` is how many of a FILE Burrow's pages the pool
counts as spare: all that are resident, and since 2026-12-30 the nodes over them, while the cache's handle is its only
holder, else none. A node goes with the last page below it, so the count is what a strip of the whole image gives. While
the nodes were left out, a program that was short by these alone was refused, once a search for room ended by that count
([[sub-kernel-mm-phys]]; `image.the_nodes_over_idle_pages_are_spare`).
`spare_settle_locked` sets it and moves the pool's count by the difference (`capacity_spare_moved`,
[[sub-kernel-mm-phys]]). It runs under `v->lock` where a handle comes (`burrow_ref`) and where a handle or a mapping
goes and another holder is left. A mapping comes only to a Burrow that somebody holds or maps already, and a page is
installed only through a mapping, so neither has to call it. A private image is never spare: `v->cached` is false,
and its payer has it.

`v->lock` is no longer the last lock of its chain there: the count may cross a threshold, and then the pressure
teller is woken under it, which takes that thread's own lock and a run queue's. Nothing takes a Burrow's lock under
either.

A page that an idle image gives up is spare until it is free. The strip takes each page off `v->spare`, with the nodes
that go with it, and puts `PG_SPARE` on them, and `free_pages` takes both of the pool's counts down together. In its
first form the last drop of an idle image had all its pages taken at once, before the first was freed, so for as
long as the free took the pool looked fuller by the whole image, and whoever polled for pressure was woken for it.
Since 2026-12-30 an image that the cache lets go of is stripped first, in steps ([[sub-kernel-image]]): the last free
of a FILE Burrow meets no spare page, and stops the machine at one.

Witnesses: `image.idle_pages_are_spare`, `image.an_idle_one_goes_quietly` (beside either threshold, stripped and
evicted, with nobody told), and `tools/test-burrow-files.py`, which compares the count with the idle images after
every call, between a lookup and its map, and wherever the CPU is offered; fourteen planted faults.

**The strip (the round-2 close; bounded at round 3).** `burrow_image_strip(v,
want, leaving)` is the Image cache's reclaim on a FILE Burrow ([[sub-kernel-image]]):
`pagemap_take_next` by resident slot from 0 with `as = NULL` (a FILE map's
nodes were never charged to a space), the nodes and the pages strung on the
caller's list through `page->next`, no COW put (FILE never shares a page), until `want`
pages are taken or the map holds nothing (B-1a' audit F14: a pick costs what
was asked, never a whole image; the next strip of the same image continues
from the lowest slot left);
the Burrow stays live and cached, so the next mapper's fault pages it in
again from the pinned Spoor. The caller guarantees no mapping and no handle
but the cache's can reach the map -- the {1,0} idleness the cache proves
under its own lock -- which is what makes taking a page nothing else names
safe. It frees them once it has let that lock go, for a free wipes (2026-12-29). No address space is refunded here: a FILE page's holders were refunded
when their leaves went ([[sub-kernel-vma]]), and an idle image has none. The
protect, the unmap and the decommit clear their leaves
through `vma_uninstall_range_in`, and the detach's phase 2 through `vma_clear_one_in`, mapping by mapping,
so a FILE mapping's refund lands on the right counter; a detach over mappings that count no
leaf clears the range in one walk.

## The test file is claimed, not newly described (2026-10-07)

`kernel/test/test_burrow.c` was UNOWNED -- `quaestor owner` put it among the 109
unclaimed files under `kernel/test`, which is how a test file ends up describing
a surface nobody is responsible for. It is claimed here because this dossier owns
the code it exercises, which is the convention the memory dossiers already follow
(vma, fault, addrspace and pagemap each claim their own).

Nothing new is asserted by the claim: the five AS-R9 witnesses it added --
`settled_drop_retains_nonfinal_charge`, `settled_drop_exact_payer`,
`settled_mapping_drop_defers_free`, `unmap_failure_leaves_mapping_attached`,
`unmap_interior_start_refused` -- are already described above, each beside the
arm of the repair it pins. What changes is that churn in that file now flags THIS
dossier, which is the point of ownership.

`burrow_map_in` answers `-T_E_NOMEM` for a Vma the slab refused and for the VMA cap, and `-1` for an argument the caller got wrong or an overlap. Exec reads that `-1` as the image's fault, and a shell runs a file at fault as a script.

## The commit (2026-12-26, `dec-2026-12-26-heap-commit`, S29-518)

`burrow_commit` is behind `SYS_BURROW_COMMIT` (148) and the phenotype's `MADV_POPULATE_WRITE`. A lazy page is
charged at its first touch, and a touch that a limit refuses ends the program; a commit asks
beforehand. ARCH 6.5 "Commit" is the contract and SHARED-MEMORY-ACCOUNTING 21 the design. The
caller holds no lock.

1. *Look* (`commit_admits_in`, `stock_whole`). The range has to be covered without a hole by plain lazy
   mappings that may be written (`commit_admits`: what a decommit admits, and `VMA_PROT_WRITE`), wherever they lie,
   else `-T_E_INVAL`. `lack_in` then counts what it lacks, 256 pages at a time with the lock free in
   between: `pages` of the pool, and of these `charged`, which the space pays for. The two differ by
   the copies of pages that a fork shares, since `page_count` has the shared page already. A node of the
   map or a page table is counted with the first page under it (`pagemap_lacks`,
   `mmu_tables_lacking`, each asked about the page before), so the sum is exact and not a bound. A range can go from
   one Burrow to another and back into the first, whose node must not be counted again. So the slot looked at last lies on the
   Burrow itself (`count_slot`, under the `as->lock` of the one space that maps it), with the number of the count that put it
   there (`count_run`); a count begins with a number nobody had (`lack_none`), so marks of an earlier one, or of
   a sibling's in between, say nothing.
2. *Pay and fetch* (`stock_more`). Has the space's budget room for `charged` (`addrspace_has_room`)? Then the account and the
   pool are asked and charged for `pages` (`user_pages_pay`), and the space last. So a refusal has charged nobody,
   not even while the pool reclaimed; only when somebody takes the room between a look and its charge does something go back.
   Then the pages, zeroed, with no lock held, onto a
   `struct user_stock` ([[sub-kernel-mm-phys]]) that lies on the call's stack. When the pool has room and the machine has
   no page, the account is told here. A request for more than
   the pool has is refused before anybody is asked, so no account is told of a shortage. Nothing is asked for
   nothing: a space over a budget that came later commits what it has already.
3. *Put in* (`put_piece_in`). 256 pages in one hold of `as->lock`, each through `userland_put_in`, which is the
   demand-zero fault arm with the stock as the place its pages come from ([[sub-kernel-fault]]). There is
   no second copy of the install, the copy-on-write break or the table walk. In the same hold and before it, the piece is
   counted again: a sibling may have decommitted something since, or forked, which makes a page that
   was there one to copy, and the call then pays for the
   difference first. So the stock never runs out inside a hold. A fork that is copying the space is waited
   for wherever the lock is taken (`addrspace_lock_change`: at the beginning, at the end of
   `stock_more` and in `burrow_piece_pause`): a leaf put in during a copy would let the parent
   write to a page that the child has ([[sub-kernel-addrspace]]).
4. *Give back* (`stock_back`). What a sibling's own touches made unnecessary leaves the stock, and its charges
   with it.

There is no undo, because a page belongs to the program once it is mapped: a sibling may have
written to it. So `-T_E_NOMEM` from the first payment means that nothing changed, and one from a top-up in the
middle leaves in what the stock had covered. A thread that is to die stops between two pieces with
`-T_E_IO`. What a sibling unmaps or protects meanwhile is passed over.

The stock is a parameter all the way down and never a field of the address space: the fill of a sealed
code region installs without `as->lock`, and would have taken pages from another thread's stock.

A sibling's first touch of a page while a commit of the same pages is under way at the limit is refused, for the
call holds what that page needs. The heap gives nobody a page before its call is over.

Tests: `commit.*` (nine) and `long_loops.commit`. `commit.costs_what_the_touches_do` compares the count with what a
twin program pays by touching, over 24 random ranges that cross the seam of a mapping or the end of a table, eight of them
through a third mapping and back;
`commit.beside_a_sibling` runs one that touches, gives back, unmaps, protects or forks; `fork_copy.who_waits` and
`fork_copy.a_commit_that_has_paid` have a commit begin during a copy, and a copy during a payment, and `fork_copy.a_commit_in_the_middle` that one which begins during a copy
asks for no page before it has ended; `commit.looks_for_room_a_step_at_a_time` has the reclaim give
little and often. The model is
`specs/capacity.tla` with `capacity_commit.cfg` and three buggy configurations ([[spec-capacity]]).
`tools/test-burrow-ranges.py` has these among its random calls too (S29-669): an eager block with its leaves, a private copy with its own, page tables
that are refused anywhere, siblings that cut, unmap and map between two pieces, and lent memory that the kernel takes back; each piece has its leaves when
the lock goes, and refused, nothing that the call made is left and everything of a sibling's is. One of the siblings makes a private copy that is refused
while the unmap beneath it still gives back (`refused_beside`), for that undo has to wait for a long one and then look again.
`tools/test-burrow-ranges.py` has a commit among its random calls: it must put in all of a plain range and refuse any
other, hold no more than it put in when nobody else ran, in one payment, and leave no moment's charge on the space when it is refused.

## The lazy bias and the extension (2026-10-19, B-3e vote 2)

ARCH 6.5's merge ([[sub-kernel-vma]]) grows an `ANON_LAZY` Burrow under a
mapping that absorbs a neighbouring reservation. Two fields and two functions
carry it.

`lazy_va0` and `lazy_va0_set` (under `v->lock`) hold the Burrow's BIAS, the
address of its byte offset 0. `burrow_lazy_bind_va0`, called by `vma_insert_in`
once a mapping is linked, stamps it at the first mapping and compares every
later one; a mismatch sets `lazy_multi_bias`, and `burrow_lazy_extend`
refuses such a Burrow. Only the merge needs one bias, and a kernel caller may
map one lazy Burrow twice, so a second bias disqualifies rather than
extincts. Other types return at once: a CODE Burrow's two aliases differ by
design.

`burrow_lazy_extend(as, exempt, v, maps_here, first, n)` readies slots
`[first, first + n)` for a mapping to cover. It refuses (-1, nothing changed) a
Burrow a handle names, or one whose `mapping_count` exceeds `maps_here`, the
caller's count of its mappings in `as` (another space maps it): a handle or a
second space could reach it from outside this address
space, and none does today (`ANON_LAZY` keeps no handle past construction,
`burrow_share_into` refuses it, and Loom and weft need eager `ANON`). For the same
reason nothing claims it today ([[sub-kernel-retention]]). One that is or was claimed
is refused all the same, since a claimed object keeps its size
(`anon_merge.a_claimed_burrow_is_never_extended`). It then
checks, rather than trusts, that the slots that already exist hold no page
(`pagemap_next_resident`, O(depth) over an empty range). The caller found
their addresses unmapped, so by `NoOrphan` none is resident; a resident one
would reach EL0 as old memory where a fresh reservation reads zero, so it
extincts ("a slot no mapping covers still holds a page (NoOrphan broken)"). A
Burrow that ends short of the range grows (`pagemap_grow`, nodes charged to
`as`), and `page_count` and `size` move under `v->lock`. The caller holds
`as->lock` throughout, which is what excludes every other mutator of an
`ANON_LAZY` map during the growth ([[sub-kernel-pagemap]]).

**NoOrphan on every unmap path.** Finding the slots empty is sound only if
every path that unmaps a lazy range releases its slots first, and one did not:
the exact-match unmap (today `burrow_unmap_dead_in`) removed the VMA and left
its resident slots in the Burrow. Its callers unmap a VA the kernel placed,
but the Loom ring setup's three failure paths and weft map's failure and
CAS-loser paths re-take `as->lock` between their map and their unmap, so a
sibling thread could detach the ring, reserve a lazy region of the same size
at the same VA, and have the unmap remove THAT. Before the merge this leaked
the space's page charge (the sole mapping's Burrow was freed by
`pagemap_destroy`, which uncharges nothing). With it, a protect could make the
removed VMA one piece of a Burrow that outlives it, and a later extension over
those offsets would extinct: a user-triggerable extinction. The unmap now
releases a plain `ANON_LAZY` mapping's slots before the remove, as the range
detach does, and those five unmaps go through an identity check
(today `burrow_unmap_made`'s and `sys_loom_ring_detach`'s own). Witness:
`anon_merge.unmap_releases_lazy_slots` (OPEN-BUGS 20:36Z).

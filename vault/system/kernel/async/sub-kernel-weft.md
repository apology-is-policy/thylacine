---
id: sub-kernel-weft
type: sub
parent: moc-kernel-async
title: "Weft — one page, two Procs, no copy"
code:
  - kernel/weft.c
  - kernel/include/thylacine/weft.h
  - kernel/test/test_weft_ring.c
  - kernel/test/test_weft_share.c
audit: hard
guarded-by: [inv-i37, inv-i30, inv-i9, inv-i32]
validated-by: [spec-weft, spec-weft-readiness, gate-smp]
locks: []
abis: []
design:
  - "docs/NET-THROUGHPUT.md"
  - "docs/reference/125-weft.md"
created: 2026-08-02
updated: 2026-12-29
---
## Purpose

A confined Proc's network bytes normally cross into the network daemon by being
copied — into a kernel buffer, out again. Weft replaces the copy with a page both
Procs map: the daemon does the capability work once, at grant, and the bytes then
move through shared memory with nothing mediating each operation.

The isolation is the grant. The speed is the *absence* of per-operation
mediation. Those are the same design decision seen from two sides, and the rest
of the mechanism exists to make the second one safe.

This is also the tree's first shared page. Before it, no region was reachable
from two Procs at once.

## Contract

Three calls, and none of them hands a shared object to anyone:

- **Share** — a driver-tier Proc registers a region it already owns and receives
  a kernel-scoped identifier. Gated on the hardware-creation capability, because
  the registry is a small fixed global and an ungated caller could squat it.
- **Map** — a Proc holding a flow's data fid asks for the flow's region. The
  kernel asks the *server* for the identifier over its own protocol round-trip,
  claims it, and maps the region in. Idempotent: a second call returns the same
  address.
- **Unshare** — the registrant disarms one of its own unclaimed identifiers.
  Its death disarms the rest: its last live thread out drops each unclaimed
  share's registration pin (`weft_share_release_owner`, from
  `proc_exit_last_out`) after the handle close has quiesced its devices, since
  a pin can be a DMA Burrow's last reference ([[sub-kernel-death]]).
- **Give back** — a share whose asker died before the server's answer came. The 9P client
  reads its identifier from the late Rweft and a closer calls
  `weft_share_give_back(id, server_stripes)`: the claim of a map, with nothing mapped. The
  sharer's charge ends with it where its own mapping has gone
  (`proc_page_refund_space`). Until 2026-12-27 nobody took such a share back before its
  server ended, and 64 of them left none for a window or a flow. Witnesses:
  `weft.share_given_back`, `p9_closer.late_share_goes_back`,
  `9p_client.late_weft_share_to_sink`.
- **A sharer that unmaps first** — it may unmap the block while the share is on offer, and the
  claimed pin is then what its charge hangs on (`Burrow.payer_unmapped`). A claim that is
  refused drops the pin by `weft_pin_drop`, which refunds the space that paid; once a guest has
  the block mapped, `weft_sharer_settle` does (`burrow_shared_charged`), for from then on the
  guest is counted for it, also when the sharer is its own guest (`burrow_share_into` keeps the
  mark that a mapping of the payer's would clear). So no binding's pin and no reaper's drop ever
  carries a charge. What a registration held goes the same way (`share_let_go`): the space
  that paid is found by its number, for the owner may have left it by an exec.
  Until 2026-12-27 those drops told nobody, and the sharer paid for the block to its own end.
  Witnesses: `weft.sharer_unmaps_first`, `weft.owner_left_the_space`,
  `devsrv.seat_import_gates`.
- **Import** (Lictor's seat import, 2026-09-22) — a trusted broker claims an
  identifier only if its registrant's stripes match the peer the broker's accepted
  connection names. The seat-import syscall checks the seat service and its
  hardware-creation capability before it claims.

**The identifier is a name, not a key, and every claim says who may have made the
share (2026-12-22).** `weft_share_claim_from(id, stripes)` is the registry's one
claim: it consumes the entry once, and only if the Proc with those stripes
registered it. A mismatch answers nothing and leaves the entry for its own claim.
The stripes are always the kernel's stamp on a connection. The import passes its
accepted peer's. The map passes the session's server's
(`weft_share_claim_offered`, `p9_client.server_stripes`, [[sub-kernel-ninep-client]]):
the `/srv` service's poster, which is the Proc that registers, for the network
daemon, the compositor, Lictor and the audio daemon alike.

A session over a transport the caller supplied has no stamp and claims nothing.
That is the case the rule is for. Until 2026-12-22 the map claimed any live
identifier, on the argument that one never reaches a client and so cannot be
forged. But identifiers count up from 1, and `SYS_ATTACH_9P` lets a program be the
server that answers its own Tweft: it could name each number in turn and map
whatever share was between its registration and its claim, another program's
buffer, window or flow ring. A wrong guess cost it one round-trip.

One relay is allowed, and named by the kernel. The compositor offers clients the
host objects Lictor holds and shares for them (GPU-DESIGN 6.2.1), so through a
session the seat's designated compositor serves, the claim also takes what the seat
service made (`proc_seat_relayed_stripes`, under the process-table lock, read before
the registry's). It does not run the other way, and a third Proc's share is not
relayed. `9p_srvconn_transport.weft_maps_the_servers_share` drives the six cases
through a real attach and the syscall's own body, one variable apart;
`sys_attach_9p.claims_no_share` drives the self-served session, whose control is the
same session with the owner stamped in. There the owner is the seat service with no
compositor, because nobody's stripes read 0 as the session's do, and the relay must not
take the one for the other.

**Who pays while it crosses (MM-2, 2026-12-24).** Wherever the last pin or mapping goes, its pages
go before their price (`weft.retention_ends_last`). A registration is a claim on the sharer's account
([[sub-kernel-retention]]); without memory to record it, there is no share. `weft_share_claim_from`
answers with that claim named, under the registry's lock, for its owner may be gone after. The
caller settles it once it has claims of its own, or once it has let the Burrow go. A map makes two
of those: a hold for the mapping, in its descriptor, and one for the binding's pin (`weft_binding.hold`),
since neither ends with the other. A withdrawn or orphaned share settles after its pin's drop
(`share_let_go`). The reaper settles for the client whose memory it takes: the
mapping's claim in the sweep's one `vma_dead_finish`, and then the binding's, which pays until its
unpin. A zero Burrow has no claim: it is the
client's private memory.

Nothing transfers a region *handle* between Procs. The kernel maps both sides;
the capability is holding the namespace-gated fid. That was the deliberate choice
over delegating a handle, which would have created a duplicable cross-Proc
reference to police.

## Mechanism

### Admission is minted, never asserted

A shareable region is one of exactly four kinds, and the kernel decides which by
reading the region's *type*, not a flag its creator set:

- an ordinary anonymous region — a flow ring;
- a device-passive framebuffer region, which the device **reads**;
- a graphics buffer object, which the device **writes**;
- a host-visible hostmem region — the Warp Model-B GPU command ring, which the
  host GPU process **reads**.

The middle two are distinguished by immutable subtype bits (`weave` / `gpu_bo`)
set only by the allocation calls that mint them on a `kobj_dma`. The fourth is not
a `kobj_dma` subtype at all: it is keyed on the burrow *type* being
`BURROW_TYPE_HOSTMEM` carrying a `kobj_pci` — a PCI hostmem-BAR window whose bytes
a guest maps and the host GPU process reads as a Venus command ring (see
[[sub-tapestryd]]). Everything else — a plain device region holding a command
queue or descriptor table, and all memory-mapped I/O — is structurally
unshareable. There is no flag a caller can set to admit one.

The claim maps the region read-write, so the caller must hold **all of it, writable, in one
mapping** (since 2026-12-24; until then the call asked only that the mapping was not executable and
began at the region's start). The kernel's clock page is an anonymous region of one page that every
space maps read-only: it could be offered, and a client could then rewrite the clock of every process.
So could a block sealed against writing that a fork shares, and the pages of an executable's segment
beside one whose execute right was taken off. An offered region is marked (`burrow_note_written_past`), and
a fork refuses to share it from then on, sealed or not. Sharing a region the
device *interprets* is therefore impossible by construction, which is the point:
the discriminant is minted at allocation by the kernel (a subtype bit, or the
burrow type) and is create-immutable.

**One ANON mapping is refused by its VMA, not its type: a private Loom ring
(October 12).** A private ring's Burrow is plain ANON, so the type gate admits it.
Its pages submit operations as the ring's creator, and no other Proc may ever map
them; fork omits them for the same reason. `sys_weft_share_for_proc` therefore
refuses any VMA tagged `VMA_FLAG_PRIVATE_RING` before the type gate. The register
side is the only way in, because the claim side sees only registered Burrows. The
regression is the weft-share assertion in `loom.private_bridge` (qualification
image), with mutant M7 ([[sub-kernel-loom-bridge]]).

**The hostmem kind must be widened in lockstep at BOTH reading sites, and once it
was not.** Admission is read twice — `weft_claimed_kind` (the claim-time
cross-check) and `weft_binding_alloc_maponly` (the binding allocation) — and a kind
the first admits but the second rejects is not half-shareable, it is a fid that
claims clean then maps to nothing. V-2 added the `HOSTMEM` arm to
`weft_claimed_kind` and missed `weft_binding_alloc_maponly`, so a claimed hostmem
share fell through to a NULL binding (`t_weft_map` returned -1) — a latent
half-widen closed by Warp V-3b-1c-2b's F1, which added the matching binding-alloc
arm. The two sites widen together or the kind is broken; that lockstep is the
invariant, and the half-widen was the bug.

**The direction of device access is what separates the two device kinds, and
neither direction weakens the admission argument.** What matters is that the
device treats the region as *data* — pixels in, pixels out — rather than as
instructions to execute.

The claim path re-derives the kind from the type and cross-checks it against the
server's declared geometry — a ring must declare a count of slots whose ring fits
the region (`weft_ring_view_of`, the same layout the binding keeps), and **every**
map-only kind must declare none (framebuffer, graphics buffer, and the hostmem
ring alike), since none has a descriptor ring and a declared geometry over one is
a contradiction. A server whose declaration contradicts its own registered region
fails closed and is never mapped. Until 2026-12-29 a ring of a count that fits none
was mapped, found out at the binding and taken out again; since it is refused here, a
binding that cannot be made says one thing only, that there is no memory for it.

**The two *DMA* device kinds are read by test order, in two places here**, and the
ordering is unambiguous only because the allocator cannot mint a region that is
both. That guarantee lives in [[sub-kernel-hwcap]]'s constructor — an enumerated
argument, so the illegal combination cannot be written at the call — and nothing
at either reading site says so. Verified: that constructor is the sole writer of
either bit across the kernel. It holds, and it holds at a distance. The hostmem
kind sidesteps this ambiguity entirely: it is keyed on `type ==
BURROW_TYPE_HOSTMEM` (with a `kobj_pci`), a discriminant disjoint from the
`kobj_dma` subtype bits, so its arm cannot collide with the weave/gpu_bo test
order — it is a separate branch, admitted or refused on its own terms.

### The pin is the lifetime

Registration takes a reference on the region and the registry holds it. A claim
*transfers* that reference to the binding recorded against the data fid; closing
the fid drops it. So a region that a server registered but the kernel never
claimed cannot leak: either a claim takes ownership, or the server's death
sweeps it.

The client's *mapping* is a separate reference. The file's last close takes it out
when the Proc that mapped it makes that close, and else it goes with the address space
that it is in. The region frees when both reach zero, in either order.
The refcount lock is per-region rather than per-Proc, so it serializes the two
Procs' teardown races exactly as it already serialized two threads' — which is
the whole cross-Proc proof, and the reason the substrate needed almost no new
code.

### A private view of the geometry

The shared page begins with a header carrying magic, slot count and region
offsets. The kernel writes it once, at grant, for the guest to read — and then
never reads it back. It keeps a private view holding the same geometry, computed
from the region's contiguous kernel address and validated at layout time, and
every bounds check on the hot path reads *that*.

A guest scribbling its own header therefore cannot move the kernel's idea of
where the payload region is. It is the same discipline as [[sub-kernel-loom]]'s
private counters, applied to a geometry instead of an index.

### Descriptors are copied before they are believed

The guest produces `{offset, length}` descriptors into a split ring. The drain
copies each into kernel memory, validates it — reserved flags clear, non-zero
length, and the extent inside the payload region with the sum computed wide so a
hostile pair cannot wrap back in-bounds — and emits only validated snapshots.
A rejection increments a counter rather than failing the drain.

The producer's tail is acquire-loaded, pairing with the guest's release-store
after it finishes writing a slot, so a half-written descriptor is never read.
The guest mutating a slot *after* posting it is a different problem, and the
snapshot is what defends that one.

### The readiness poke

Waiting for the network by polling costs a syscall and latency. Instead the
producer bumps a counter in a shared cache line and the consumer reads it at
memory speed. This is the push counterpart to the elicited-readiness pull the
9P poll bridge does.

The no-lost-wake argument is the store-buffer litmus test, in shared memory
across a Proc boundary. Before parking, the consumer publishes its intent and
re-reads the counter; on an edge, the producer bumps the counter and reads the
intent. Each side does a sequentially-consistent store then load on *opposite*
words, so in the global order at least one sees the other's write — and an edge
arriving in the parking window is never lost.

The two word-pairs sit on separate cache lines and each has a single writer.
The producer never writes the consumer's words even to wake it; the wake is a
separate rendezvous.

### The completion contract for a true zero-copy send

A zero-copy send completing means only "queued": the page may still be read by
the network device, and for a reliable stream it stays live until the peer
acknowledges. Releasing the pin when the operation completes reuses a page that
is still in flight — the exact use-after-free that io_uring's buffer-notification
mechanism exists to prevent.

So the design holds the pin until the *last* of three holders clears — the
daemon's stack, the device, the peer acknowledgement — and only then posts a
second, notification completion. The tracker's holder set is the complete state:
in flight if and only if it is non-empty, release emitted exactly once on the
emptying transition, and a stray or duplicate or late clear is a no-op. A caller
that releases only on that signal cannot release early, by construction.

This mechanism is built, modelled and tested. It has **no production caller** —
see [[seam-f-notif-unwired]].

A close that comes after its Proc has left its address space, from one of the last drops
of a dying Proc ([[sub-kernel-death]]), unmaps nothing: the mapping went with the space
(`weft_binding_clunk_unmap`). The reaper reads the same NULL as "teardown owns it".

### What is unmapped without the program's asking goes in pieces too

A framebuffer or a GPU buffer may have 16,384 leaves. A detach by the program takes them out
`SCHED_LOOP_STRIDE` a hold of the space's lock ([[sub-kernel-burrow]]); since 2026-12-27 (S29-660) so does what
Weft unmaps by itself: the fid's close, the two undos of a map (`weft_map_claimed`: no binding, or a sibling's map on
the same fd came first) and the reaper. The first three are `burrow_unmap_made`: the leaves in pieces, then the
mapping in one hold, and in each hold it is looked at again whether this buffer's whole mapping is still there. The
thread may be one that is to die: it goes on to the end.

The reaper takes a mapping with the registry's lock held, so it lets the leaves go before that
(`weft_reap_leaves_ahead`): a sweep first collects the long ones that are due, with a pin on each space, lets the
registry go, and has their leaves out by `burrow_made_leaves_ahead`. A close may end the binding meanwhile. So nothing
of the binding is read again, the buffer's address is compared and not followed, and copies of the space are held
off, for by then the client's own memory may be there. A space that a death path walks is left alone from
that hold on. The batch that follows decides everything anew, and finds the last piece and what the client has
touched since. The reaper is a thread of the kernel's, which gives the CPU away between two pieces only as in the
body of a call (`sched_body_begin`, S29-670).

Witness: `weft.what_it_unmaps_goes_in_pieces`, 600 pages: closed, lost to a sibling's map, reaped, refilled; a client
that puts memory of its own there between two pieces keeps it with every leaf; and a space quiesced between two
pieces keeps the rest.

### The orphan reaper

If the compositor serving a framebuffer dies, a client's mapping keeps the pixel
pages alive but semantically dead. Without intervention the client pins them
until it exits.

A kernel thread sweeps the registered map-only bindings (framebuffers, GPU
buffers, host-visible ranges); one whose serving session has been dead past a
grace period is force-reclaimed — the server's pin dropped, the client's
shared-in charge uncharged. A framebuffer's stale mapping is unmapped
cross-Proc: the client was warned, and a later touch faults.

A GPU buffer's or a host-visible range's mapping is **refilled** instead (vote
M102, COMPOSITOR-SUPERVISION.md section 10): Vulkan keeps memory mapped from a
lost device valid for host access, so the address stays mapped, over fresh
demand-zero memory of the client's own at the same length and prot (never
executable). The replace runs in the one hold of the space's lock — the old
mapping's PTEs go, then the new mapping goes in — so no instant exists at which
the address is unmapped. The zero pages are charged to the client as it touches
them, like any lazy page, and a client at its cap takes `snare:segv` on the
touch. The binding is re-armed on the zero Burrow and holds its construction
ref, so the close unmaps the zero pages exactly as it would have unmapped the
buffer, and the identity guard cannot meet a recycled Burrow. A slab shortfall
changes nothing: the orphan stays mapped and registered, and the next sweep
tries again. The sweep goes on past it. A pass takes a batch of due bindings at a
time, and a binding is looked at once a sweep (`reap_pass`), so however many
refills fall short, those behind them are still reached: a buffer nothing maps any
more and a framebuffer, neither of which needs the slab and both of which give
memory back (`weft.reap_short_refills_pass_a_weave`). `weft.reap_refills_a_gpu_buffer` and
`weft.reap_refills_a_hostmem_range` check the refill, the freed buffer, the
re-armed binding and the close; `weft.reap_refill_at_cap_faults` the cap at the
touch; `weft.reap_refill_retries_when_short` the shortfall (the VMA slab refused
on test).

The reaper parks indefinitely on an empty registry rather than ticking, so an
idle machine has no periodic wakeup. Only the registration of a first binding
ends that rest (`weft.reap_a_first_binding_wakes_the_reaper`).

The kernel test suite runs beside the live reaper thread, which sweeps on the
real clock once a second from a real registration's wake until the registry
empties. A test drives its own sweeps on a synthetic clock, so a live sweep
landing inside a test's window would stamp or reclaim the test's binding and
decide the test by when the thread's second came up. A binding a test
registers (`weft_reap_register_for_test`) is therefore invisible to the
thread's `weft_reap_sweep`, and its registration wakes nothing; only
`weft_reap_sweep_for_test` sweeps it. `weft.reap_live_sweep_leaves_test_bindings`
drives the thread's own sweep against a dead test binding. The other half --
the test sweep never touches a real binding -- holds by the same comparison
and has no witness: the one real binding of the suite, the one that wakes the
reaper, is gone when its test ends, a moment later.

Its liveness test reads the session's dead latch, which only an *active* receive
path sets. So the guarantee is narrower than it looks: it reclaims a client whose
session **observed** the death. One that maps and then never touches the session
again is never observed dead, and rides the budget and exit-time teardown
instead — bounded, just not early.

## Data structures

**The shared region** — a header, the readiness cache-line pair, the descriptor
array, then the payload. Descriptor offsets are payload-relative, so a descriptor
*cannot* address the header or the descriptor array however it is crafted.

**The private view** — the trusted base, size, slot count, offsets, and the
consumer position, all kernel-only.

**The share registry** — a 64-entry table of `{identifier, region, owner}`,
identifiers monotonic and never zero.

**A binding** — the region and its pin, the guest address as a weak record, the
size, the kind, the mapper's claim on what the pin keeps, the mapping Proc's pid, the private view (zero for a
framebuffer), and the reaper's linkage.

**The holder tracker** — two words, kernel-private, never on the shared page. The
client sees only the completions.

Every ABI structure's size and load-bearing offsets are pinned by compile-time
assertion.

## Concurrency

**The registry lock is a pure leaf.** Every reference take and drop happens
outside it, because dropping one can free a region and reach the page allocator.
Registration takes its reference before publishing the entry, so a slot never
names a region it does not hold alive.

**Cross-Proc mapping** composes the existing map path, which was already
Proc-agnostic and already serialized the dual refcount under the per-region lock.
Each Proc takes its own address-space lock then the region lock; those are
distinct per-Proc locks converging on one inner lock, so there is no cycle.

**The map install is a compare-and-swap** against the fid's binding slot. Two
threads of one guest mapping the same fid each build a binding from a distinct
identifier; exactly one wins, and the loser tears its own down and returns the
winner's address.

**A batch of the reaper meets no fork.** It takes the space's lock plainly, under the registry's, where it could not
wait for a fork's copy ([[sub-kernel-addrspace]], `addrspace_lock_change`). It never has to: what it unmaps or refills is lent
memory (`VMA_FLAG_SHARED_IN`), and no copy of a space begins while `shared_map_pages` counts any. After a
refill the zero pages are the client's ordinary memory, and the sweep has let the binding go; the close that unmaps them holds
copies off. The leaves that `weft_reap_leaves_ahead` takes down before the batches are another matter: by then the client's own memory
may lie there, so it drops the registry's lock and holds copies off itself.

**The reaper's order** is registry lock, then the process table, then the
target's address-space lock -- but never the space's lock under the table lock.
The find, under the table lock, matches the pid, gates ALIVE and PINS the space
(a Proc on the table owns its space, so the pin is taken on a live descriptor);
the table lock and its interrupt mask drop at the walk's end, and the sweep then
takes the space's lock with interrupts on and unmaps under it alone. The pin
keeps the descriptor and its page table alive; the drain takes the same lock, so
the unmap sees the list whole or drained. Until 2026-11-14 the find took the
space's lock under the table lock and returned holding it, so an RFMEM sharer or
the Proc itself holding that lock for a clone or an insert walk made the reaper
wait with the global lock held and interrupts off (OPEN-BUGS
2026-11-14T17:55:58Z). The find hands back the SPACE it pinned, and the sweep
uses only that pointer, because exec swaps a Proc's space under the table lock
alone (until 2026-10-08 the sweep re-read the Proc's pointer after the walk;
vmaguard audit F1). A pin counts in `ref`, never in `owners`, which is what the
device-death quiesce and the image join read, so the reaper's pin is no sharer to
either.

**Whether to unmap is decided under the space's lock, from the space alone.**
The device quiesce sets `as->quiesced` under that lock before its lock-free walk
([[sub-kernel-death]]), and the sweep unmaps only while the flag is clear, so it
either finishes before the quiesce's lock or keeps out. Until 2026-11-14 the skip
was read from the Proc -- `PROC_FLAG_EXIT_CLOSING` and a `ref` of 1 -- and a kernel
pin (a loom private ring holds one through the close) made `ref` 2 while the
quiesce, reading `owners`, walked unlocked anyway: the sweep could free a VMA
under the walk (OPEN-BUGS 2026-11-14T19:39:35Z). A SHARED space is unmapped as
usual, because the quiesce does not walk it and the survivor's drain would come
only at the survivor's death (audit r3 F1). The space's pin drops after the
registry lock, beside the Burrow pins, since it may be the last and free the page
table.
`weft.reap_unmaps_the_space_it_pinned` swaps the space inside the window between
the find and the unmap, and checks that the find held no lock and one more
reference there, and that the sweep unmapped and uncharged the old space, left no
lock held and dropped its pin; `weft.reap_skips_an_exit_closing_proc` runs the
exit close as exits() does (the flag, then the quiesce) and checks the skip;
`weft.reap_skips_a_pinned_sole_owner` does the same with a pin on the space; and
`weft.reap_unmaps_a_shared_exit_closing_space` checks that a shared space is still
unmapped.

Registration and unregistration take the registry lock alone, never the table
or a space lock. The close path unregisters before reading the binding, and the reaper repoints the
region pointer (to nothing, or to a refill's zero Burrow) under the registry lock, so neither side sees a half-reclaimed
binding.

**The unmap-at-close guard** re-checks that the address still holds *this*
region. The recorded address is a record, not a claim: after an explicit detach
an unrelated mapping can land there, and it must survive the close untouched.

## Invariants enforced

**[[inv-i37]]** — dataplane integrity. Registration is the capability, there is
no per-operation mediation, the buffer lifetime is defended, the descriptor ring
cannot be used to reach outside the payload, and the share is bounded by the
flow.

**[[inv-i30]]** — the snapshot discipline, lifted from the operation descriptor
to the payload descriptor: copy, validate, act on the copy.

**[[inv-i9]]** — the readiness poke's no-lost-wake, in the shared-memory form.

**I-5**, whose own home is the handle table and is not yet swept: regions the
device *interprets* stay unshareable, so a shared page never becomes a path to
hardware authority. The kernel-minted admission gate is what carries that here —
recorded as a claim this area upholds rather than one it owns.

**[[inv-i32]]** — the client's cross-Proc pin is charged to a dedicated per-Proc
budget. The pages are the *sharer's* commitment, so the client's ordinary page
count is untouched; this separate axis is what bounds a client's pin, including
across a sharer crash. A client past it hears `-T_E_NOMEM`, as one does that has
no VMA or no addresses left, or whose binding the kernel has no memory for
(S29-699, S29-788, 2026-12-29; it was -1, the answer for a share that is none):
`weft.map_pays_retention` refuses a map in each of these ways, and each allocation
of the call in turn, and looks that neither side pays.

**And the sharer's own charge had nothing settling it at all.** The daemon
detaches its ring when a flow closes — every closed zero-copy flow — while the
guest's mapping and the binding's pin live on. So the drop that finally frees the
pages is the *guest's* address-space teardown: generic code, in another process,
holding that process's lock, with no way to name who paid. Sixty-four pages per
closed flow, monotonically.

The release rule is now: the sharer settles **when the region is shared out and
this process has unmapped it**, whether or not the pages freed. Both of this
file's settle sites — the explicit share unregister and the owner orphan sweep —
take their decision inside the reference drop (`burrow_unref_settled`,
[[sub-kernel-burrow]]): AS-R9 found that claiming the record, dropping the pin
and restoring the record on a non-final drop left a window in which another
holder's final drop freed the descriptor under the restore. Once it has
handed the region across and let go of its own view, it cannot reach those pages,
and charging a process for memory it cannot touch caps it for nothing — from
there the consumer's own shared-mapping axis accounts them.

**The discriminator is deliberately "shared out" and not "does anything still
hold this."** A process's *own* other claim — a ring registered into its own
async ring, say — also keeps the region alive, and there the charge must stay
until that claim drops. The broader test would release it early, which is the
budget-inflating direction.

Worth recording plainly: **the leak breached no bound only because the daemon
happens to be exempt.** That exemption follows from an identity chain granted for
entirely unrelated reasons, so the safety was a coincidence of two independent
gates rather than a property anyone enforced — and the first non-exempt driver
would have made it a live monotonic leak.

## Error paths

`-1` from share for a non-driver caller, a zero or oversize length, an
unresolvable or non-whole-region address, an inadmissible region type, a
mapping that the caller may not write itself, whole, or a full registry — in which case the flow simply stays on
the copy path. `-1` from map for a non-9P fid, a server without the round-trip,
a bad or replayed or already-disarmed identifier, a kind mismatch, no address
space, or allocation failure. `-1` from unshare for an identifier that is not a
live entry of the caller's.

Validation returns `-1` for a framebuffer binding, an address below the payload
region, an offset outside the descriptor domain, or a failing bounds check — and
every caller reads that as "fall back to copying", not as an error.

## Performance

The measured result is worth stating carefully, because an earlier claim in the
scripture was wrong and was corrected. Against the copy path at matched size the
aggregate is a **dead heat**, not a win and not the "10× slower" once recorded.
The data movement itself is about twice as fast — the same per-operation cost
over roughly half as many operations, since a push absorbs more than the send
window.

Both paths spend about 95% of their time in the same place: a bulk sender fills
the window and waits for the writable edge. That stall is transport-independent
and is a registered seam elsewhere; it is not a cost of this mechanism.

The threshold below which payloads stay on the copy path is 1 KiB — the same
hybrid split the orthodox 9P transport uses.

## Prosecution

- **Admission stays kernel-minted.** Anonymous, or the allocation-time
  framebuffer subtype. Never a creator-asserted flag, and never "any device
  region".
- **The kind is derived from the type**, and the server's declared geometry must
  agree or the claim fails closed.
- **The kind gate on validation is the single chokepoint** closing all three
  data-drive consumers for a framebuffer binding. Splitting it per-consumer
  reopens the gap it closes.
- **A claim ends after the reference it stands for**, on every path of a map and an import, and the
  sharer's after the claimer's own stand.
- **The pin balances exactly once** — transferred at claim, dropped at close, or
  swept at owner death. Reference operations stay outside the registry lock.
- **The geometry is read from the private view, never the shared header.**
- **A descriptor is copied and validated before use**, with the extent sum
  computed wide.
- **The budget charge and uncharge pair on the mapping flag**, so every teardown
  of a shared mapping uncharges.
- **The sharer settles on "shared out", never on "still held".** Broadening that
  test to any surviving reference releases the charge while the process's own
  claim is still live — an under-count, which is the direction that breaks the
  bound.
- **A refund goes to the recorded payer, not to whoever is dropping.** The
  claim is taken inside the reference drop (`burrow_unref_settled`), never
  before it with a restore after (AS-R9: a sibling's final drop in that gap
  freed the descriptor under the restore); the reaper's sweep uses the same
  settled drop, because the owner it is sweeping is not necessarily the payer.
- **The two device kinds are disambiguated by test order** in both the kind
  derivation and the binding allocation. That is sound only while the two subtype
  bits are mutually exclusive by construction, which is enforced in another
  subsystem's constructor and stated at neither reader.
- **The close-time unmap keeps its identity guard.** Trusting the recorded
  address alone tears down whatever now lives there.
- **The reaper unregisters before the close reads the binding**, under the same
  lock. Reordering those is a use-after-free.
- **The readiness words keep one writer each**, and both sides keep the
  sequentially-consistent store-then-load. Weakening either ordering reopens the
  lost wake.
- **The pin releases at the notification, never at the operation**, if and when
  the holder tracker is wired.

## Seams

- **[[seam-f-notif-unwired]]** — the buffer-lifetime tracker has no production
  caller; today's safety comes from the daemon copying.
- **The reaper only sees observed deaths.** A client that maps and goes quiet is
  reclaimed at its own exit rather than at the grace.
- **A map refused for want of memory pins a flow to the copy path
  permanently**, because the identifier was consumed but no binding installed and
  the idempotent return re-reports it. A flow's ring has one driver, so its server
  gives out one share. The compositor's pixels and GPU buffers have no such rule, and
  there every request has a share of its own ([[sub-tapestryd]], 2026-12-25).
- **The mapping-Proc identity is a bare pid.** Sound while pids are monotonic and
  unreused, which is the tree-wide precedent: since thread-model C6 a pid is drawn
  once from the id space Procs and threads share (`proc_id_alloc`) and never
  reused.

## Caveats

- **Both files describe themselves as the third sub-chunk.** The header says
  "this header is the substrate: the descriptor-ring ABI and the validating
  consumer" and lists the delivery calls as future work; the file's opening line
  says the same and states that the delivery "is Weft-6". The share registry, the
  claim path, the framebuffer kind and the orphan reaper are all *in these two
  files*. Third consecutive area where the summarizing prose describes an earlier
  version while the comments beside the code are current and carry their audit
  references.

## Provenance

[[chg-2026-08-02-async-sweep]], [[chg-2026-08-16-weft-third-kind]].

## The map asks no right, but of a confined Proc (2026-12-22, B-4)

`SYS_WEFT_MAP` maps the region for reading and writing whatever the file was opened for, and the
graphical programs rely on it: libtapestry, SDL, Mesa and Lictor open the map file for reading. So
the call asks nobody for the write right. Of a confined Proc it asks for both rights (`-T_E_ACCES`),
because to such a Proc a file is no more than its rights ([[dec-2026-12-22-b4-same-file-again]]). Witness, both ways:
`9p_srvconn_transport.weft_map_of_a_confined`.

## What a program maps comes out of the pool (2026-12-28, S29-701)

`weft_map_claimed` asks `weft_pool_has_room` before the retention claims. The sharers are exempt from the pool's size, so a
ring may have come out of the system's reserve, and the program that maps it keeps it when the sharer has let go. For a caller
that is not exempt the pool has to be within its size with the ring counted (`capacity_within_size`); a DMA buffer that is
outside the pool enters it (`kobj_dma_enter_pool`, [[sub-kernel-hwcap]]), and one that a voucher paid for is there. The refusal is `-T_E_NOMEM` and uses the
share up. `weft.nothing_from_the_reserve` has both kinds one page short, one page short with something to reclaim, with
room, and for an exempt caller, and a buffer that is in the pool already mapped once more with not a page left there.
`weft.enters_the_pool_once` has a weave of two blocks, and a second claim of it that comes while the first looks for room.
`weft.a_claim_beside_the_last_look_counts` has the second take the last room when the first has been refused and is about
to be told so: the first asks once more (2026-12-30).
`weft.unmapped_before_its_entry` (S29-700) has the sibling that unmaps a ring between the
look of `SYS_WEFT_SHARE` and the entry in the table.

## A mapped region needs no memory at the touch (2026-12-27, S29-650)

`weft_map_claimed` puts the whole region's last-level entries in before it binds anything
([[sub-kernel-burrow]], `burrow_fill`). The client used to pay for the page tables at its first touch, and a
compositor's client whose account was full ended there, inside its own drawing code, though the map had
answered well. Now the map answers `-T_E_NOMEM`. The order is share into the space, hand the mapping its claim
(`vma_retain_in`), fill, bind. So a refused fill takes the mapping out with its claim, and the caller drops the
registration's pin and the claim kept for the binding; the share is used up, as with every other refusal after the claim.
It does not look for the mapping any more after such a refusal (S29-662): the address is free from then on, and the same buffer there is one
that a sibling thread was given in the meantime (`weft.refused_map_leaves_a_siblings`).

A thread that is killed between two pieces of the leaves takes the mapping out as well (S29-654). A space that a child shares
(`RFPROC|RFMEM`) lives on, and a mapping that no binding names is found by no close and by no reaper: the sharer's pages
would be held, and counted against the client, until that space ends.

A refused fill leaves `shared_out` set on the sharer's Burrow, as a share that has ended does: the mark is never cleared. What it
decides is only when the sharer's charge is given back, at its detach and not at its last claim's drop (S29-653).

A flow's ring goes with its file, as a window does (S29-703, 2026-12-28): the last close of the file unmaps it
(`weft_binding_clunk_unmap`) when the Proc that mapped it makes that close. Until then a program that opened many
flows one after another kept 256 KiB of each, mapped and counted against it, until it ended, and could not be
forked by copy, which lent memory refuses ([[sub-kernel-addrspace]]). A Loom ring that has the
file registered keeps the file open, so the later of the two closes unmaps. Where another Proc's thread closes last,
or an SQPOLL ring's kthread, the mapping stays until the client detaches it or ends.

A further `SYS_WEFT_MAP` on the file answers where the mapping is (`weft_binding_again`), and -1 to a caller that does not
have it: one that unmapped it, one that has the file by descent, one that runs another program since. The recorded address
alone would name nothing there, or other memory of the caller's. Witness: `weft.goes_with_its_file`,
`9p_srvconn_transport.weft_maps_the_servers_share` and, through `dev9p_close` itself, by the Proc that
mapped it and by another, `9p_srvconn_transport.weft_goes_with_the_close`. With netd's own flows, in a guest:
`ls-weft-flows`, where `net-echo` maps a ring twice through one file.

Witness: `weft.map_comes_with_its_leaves`, over a compositor's window, a GPU buffer and a flow's ring: with every
shortfall of page tables the map is refused, neither side pays, and nothing is bound; with exactly enough, every
page can be written at once. `weft.map_killed_between_the_leaves` kills the caller after the first 256 of 600 pages: nothing is
bound, mapped or paid for.

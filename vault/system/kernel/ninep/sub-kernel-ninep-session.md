---
id: sub-kernel-ninep-session
type: sub
title: "9P session state machine (9p_session)"
parent: moc-kernel-ninep
code: [kernel/9p_session.c, kernel/include/thylacine/9p_session.h, kernel/test/test_9p_session.c, kernel/test/test_9p_fid_table.c]
audit: hard
guarded-by: [inv-i10, inv-i11]
validated-by: [spec-9p-client, spec-tag-pool, spec-fid-table, gate-smp]
locks: []
hazards: [haz-shared-stream-desync]
abis: []
design: []
created: 2026-07-31
updated: 2026-12-26
---
## The kernel's hand-overs (FT-3a3, 2026-12-15; ARCH 21.12 part 7)

Each chunk also holds three masks over BOUND slots: `parked` (a directory fid the 9P Dev keeps),
`queued` (a fid queued to the closer) and `queued_ne` (queued by a close for a Proc that is not
exempt), counted in `n_parked_fids`, `n_queued_fids` and `n_queued_nonexempt`. `park_events`
counts the parks. The mark is made in the hold of the client's lock that enters the fid in the
Dev's table, so a walk that swept before it sees the count move and sweeps again, instead of
answering ENFILE beside a fid the kernel holds. `p9_session_fid_handover(s, fid, how, exempt)` drops the slot's charge and sets the
mark (PARK or QUEUE; KEEP, the image cache's, marks nothing). It refuses the root, a slot not
BOUND, one already queued, and a parked one unless it is now queued: a reclaimed or evicted fid
whose Tclunk could not be sent goes to the closer. `send_clunk` clears the marks at the build and
records on the entry whether the fid was queued, so `retract_unsent` of the closer's own Tclunk
queues it again in the same class. `p9_session_fid_unpark` and `_unqueue` clear one mark;
`p9_session_charge_bound` charges a re-issued parked fid to its new holder. `slot_wait(s,
reserved, queued)`: a queued fid the walker may wait for makes the room STAGED (it parks for the
closer's push), never FULL, so ENFILE and ENOMEM come only with nothing reserved or queued; at the
reserve boundary only users' reservations and users' queued fids count (`p9_session_at_reserve`).
Witness: `9p_fid_table.handover`.

A fourth mask, `held`, is a reservation with no request yet: `p9_session_hold_slot(s, exempt)` takes
the lowest free slot for a walk to come, and `p9_session_send_walk_held` builds that walk into it, or
`p9_session_drop_held` gives it back. It is counted apart (`n_held_slots`): in use, as a bound slot
is, and waited for by nobody, because its holder may be stopped with its Tmkdir unanswered and no
reply is owed for the slot until it walks. Witness: `9p_fid_table.hold_slot`.

## The slot's payer (FT-3a2, 2026-12-15; ARCH 21.12 part 5)

Each chunk also holds `payer[64]` and a `share` bit mask: the record a slot is charged to
(`struct FidPayer`, [[sub-kernel-ninep-client]]) and whether that charge counts against its
share. The client charges before the build and, once `send_walk` has reserved the number,
names the payer with `p9_session_charge_slot(s, fid, payer, share)`, which refuses with no
hook, a slot not RESERVED, or one already charged. The session drops a charge through
`s->fid_uncharge` (`p9_client_init_storage` sets it to `fid_payer_uncharge_slot`; a bare
session has none and charges nothing): at the Tclunk's build (`send_clunk`, so a Proc at its
share is never refused for its own unread Rclunks), at every release (`slot_release`: the
walk's refusal or a partial Rwalk, a take-back, an abandoned walk's Rflush), at
`p9_session_drop_charges` (the client's death: no Tclunk follows), and at
`p9_session_close` and `_destroy` (every slot, before the chunks are freed). A bind keeps the
charge; a taken-back Tclunk's fid, bound again, stays charged to nobody.
`p9_session_fid_payer_for_test` reads a slot's payer and share bit.

## The fid table by slot (FT-3a1, 2026-12-15; ARCH 21.12 parts 3, 4 and 6)

A fid's number is its slot. The table holds one state per number -- `P9_FID_FREE`,
`P9_FID_RESERVED`, `P9_FID_BOUND` -- in `struct p9_fid_chunk`s of `P9_FID_CHUNK` = 64
(`state[]` + `n_used`): `fids0` inline, `fid_dir` (64 chunk pointers) allocated with the
first growth, `n_fid_chunks` allocated, every chunk kept until destroy. A page holds
several chunks: it is allocated with the first of them, and freed as one. Every slot not FREE
lies in an allocated chunk and is counted once, in `n_bound_fids` or `n_reserved_slots`.
The root's slot is `root_fid`, which `p9_session_init` requires below 64; the Rattach binds
it (`fid_bind_root`), and nothing reserves a slot before the session is OPEN.

- **Number at the reservation.** `p9_session_send_walk(s, .., src, exempt, &new_fid, ..)` and
  `_walkgetattr` (`new_fid` NULL: the query form) take the lowest FREE slot below the
  walker's limit (`walk_slot` -> `fid_lowest_free`, skipping full chunks), mark it RESERVED
  and return its number. The old destination gates (not bound, not the root, no live op on
  it) are structural: a live op names only bound fids and its own reserved slot.
- **Release.** `slot_release` (from `clear_outstanding`) makes the slot FREE: the Rclunk,
  the walk's refusal, a take-back, the Rflush of an abandoned walk with no Rwalk before it.
  `slot_bind(s, t)` makes it BOUND: a walk's full Rwalk (also `honour_late_walk`'s), or the
  take-back of a Tclunk (`retract_unsent`). `p9_session_send_clunk(.., fid, exempt)` turns
  the fid's slot BOUND -> RESERVED at the build, so its number is not handed out while the
  Tclunk is unanswered (I-11).
- **Growth.** `p9_session_slot_room(s, exempt)` (const) answers FREE, GROW (room only by a
  chunk), OWED, STAGED or FULL; `p9_session_fid_room(s, exempt)` resolves GROW by
  `fid_grow` (a non-sleeping kmalloc under the client's lock, up to `P9_SESSION_FIDS_MAX` =
  4096, Stratum's `STM_9P_MAX_FIDS`, which `tools/check-fid-cap.py` compares at build time)
  and, the chunk not had, answers OWED or STAGED while any reservation is held, else
  `P9_SLOT_NOMEM`. `fid_alloc_limit` caps the allocation: 4096 from init, the allocated
  slots after `p9_session_reserve_fids(s, fids)` (the twin of `reserve_tags`, for an owner
  that pays for its memory up front: a private Loom session), lowered by tests.
- **The reserve and the class.** Each reservation records its Proc's class
  (`p9_outstanding.slot_exempt`; `n_reserved_nonexempt` counts the others). A walker's
  limit is the cap if exempt, else `P9_SESSION_FIDS_MAX - P9_FID_RESERVE` = 3840. At the
  limit `slot_wait` waits on every reservation at the cap but only on the reservations of
  Procs that are not exempt at the reserve boundary (vote M95); OWED needs any frame on the
  wire. The dispatch result carries the binding walk's class (`bound_exempt`) for an
  orphan's Tclunk.
- **Tests' helpers** (KERNEL_TESTS): `p9_session_fill_fids_for_test(s, used)` binds the
  lowest FREE slots (growing) to a target fill; `p9_session_free_fid_for_test(s, fid)`;
  `p9_session_n_reserved_nonexempt`, `p9_session_fid_slots`. `test_9p_fid_table.c` holds the
  five witnesses: reuse only after release, a flushed walk holds its slot, growth, ENOMEM
  only with nothing owed, the reserve boundary and its class rule.

## On the wire (R19-R21, 2026-12-08)

Each outstanding entry carries `sent`, false from `mark_outstanding` (its
`entry_zero`) until a push calls `p9_session_mark_sent(s, tag)`: every blocking
push in its own lock hold, the private engine's cursor and handshake at a
frame's last byte (a no-op for an inactive or out-of-table tag). The same call
clears a held slot's `slot_unsent` and returns true when it did; it replaced
`p9_session_slot_pushed` (R21). The client's demux kills the
session on a reply to an active tag that is not yet sent
([[sub-kernel-ninep-client]]); the session itself reads the flag nowhere.

## The slot room (FT-2, 2026-11-30; ARCH 21.12)

Each reservation (`slot_reserve`, FID-LIFECYCLE section 9) starts unsent: `slot_unsent`
on its outstanding entry, counted in the session's `n_unsent_slots`.
`p9_session_mark_sent(s, tag)` clears the mark once the whole frame is on the wire, and
returns true only when it changed. `slot_release` clears it too, and the
reset paths zero the counter. `p9_session_slot_room(s, exempt)` answers a walk that names
a new fid (the growth and class rules are above):

- `P9_SLOT_FREE` -- a slot is FREE below the walker's limit.
- `P9_SLOT_GROW` -- none is, but the table may grow a chunk below the limit.
- `P9_SLOT_OWED` -- at the limit, a reservation it may wait for is held and some
  reservation is on the wire (`n_reserved_slots > n_unsent_slots`), so a reply will free
  or bind a slot.
- `P9_SLOT_STAGED` -- at the limit, every reservation is still off the wire.
- `P9_SLOT_FULL` -- nothing it may wait for is reserved, or the session is foreign or
  destroyed.

The four values are the model's guards ([[spec-fid-table]]); the client's waits are in
[[sub-kernel-ninep-client]]. `p9_outstanding` stays 40 bytes. `p9_session_n_unsent_slots`
is a KERNEL_TESTS accessor.

## Tlock and Tgetlock (B-3h, 2026-10-29)

`p9_session_send_lock` and `p9_session_send_getlock` build the two requests
on a bound fid, with the fid as `proc_id` and the caller's `client_id`: Stratum keys a
lock by its fid, and a server that keys by the other two sees the same owners
within one session, since dev9p names one `client_id` on a fid (fid numbers restart
per session).
They are read-shaped for the fid table: neither changes what the fid names. The dispatch arms parse Rlock's status into
`p9_dispatch_result.lock_status`, and Rgetlock into `.getlock` (plain
scalars, safe past the call).

## Purpose

The per-session tag pool + fid table + outstanding-request bookkeeping — the
code realization of `specs/9p_client.tla`'s state machine. It composes the
[[sub-kernel-ninep-wire]] codec (builders on send, parsers on dispatch) and
is itself composed by [[sub-kernel-ninep-client]], which owns the
concurrency (the session has **no locks**: every call runs under the
client's `c->lock`). The flush/abandon machinery here is where I-10's
retirement rules are mechanically enforced.

## Contract

- Lifecycle: `p9_session_init(s, root_fid, msize)` / `p9_session_close`
  (refuses while any op is in flight — the spec's `CloseSession`
  precondition) / `p9_session_destroy` (clobbers `P9_SESSION_MAGIC` first so
  use-after-destroy fast-fails).
- Send side: `p9_session_send_version/attach/walk/walkgetattr/clunk/flush`
  plus the IO (`lopen/lcreate/read/write`), metadata (`getattr/setattr/
  readdir/statfs/fsync`), mutation (`symlink/mknod/rename/readlink/link/
  mkdir/renameat/unlinkat`), and Weft (`weft/weftio`) families. Each
  validates preconditions, allocates a tag, builds the frame into the
  caller's buffer, and records the outstanding entry. Returns frame bytes or
  `-1`.
- Receive side: `p9_session_dispatch_rmsg(s, rmsg, len, out)` — tag-indexed
  pairing, per-kind parse + state mutation, results surfaced in
  `struct p9_dispatch_result` (cleared on every call by the dispatcher, padding
  included; the caller must not read fields after a `-1`). Its large parts, a
  walk's qids, a getattr's record and a statfs's, share one room (`body`), and
  `kind` says whose it is.
  `p9_session_dispatch_flushed_rmsg` (2026-09-30) is its flush(5) twin for an
  `awaiting_flush` tag whose owner still waits: the same parse, mutation and
  result, but the tag is not freed (`-1` on a tag with no flush); it clears
  `owner_waits`, because the op has now acted.
- Repair surface (#845/#52/#53): `p9_session_send_flush(oldtag)`,
  `p9_session_abort_unsent(tag)`, `p9_session_retract_unsent(tag)`,
  `p9_session_flush_rollback(oldtag)`, `p9_session_flush_retract(oldtag)`,
  `p9_session_flush_owner_waits(oldtag, waits)`,
  `p9_session_mark_abandoned(tag)`.
- Queries: `is_open`, `fid_bound`, `inflight`, `has_free_tag` (an op would
  get a tag now: the client asks before every build, ARCH 21.11 part 3),
  `has_flush_tag`, `async_room`, `n_bound_fids`, `n_reserved_slots`,
  `n_reserved_nonexempt`, `fid_slots`.
  `has_free_tag` and `has_flush_tag` may grow the table (the chunk stays), so
  they take a non-const session.
- `p9_session_reserve_tags(s, tags)` allocates the chunks `tags` tags need and caps
  `tag_limit` at the end of the chunks the table then holds (a reservation the first chunk
  already covers allocates nothing), before the session is in use; a reservation reaching the last chunk still
  stops below 0xFFFF (NOTAG names no request), as an unreserved table does: filled, it holds
  a request on every tag below NOTAG and then refuses an op and a Tflush alike (R22-R23,
  2026-12-08; `9p_session.reserved_tags_never_admit_notag`). `tag_limit`'s writers are init
  (P9_TAG_LIMIT), the reservation and tests. After it `has_free_tag` never allocates: a
  private Loom session uses it because it asks for a tag under the ring's lock.
- The tag table, for the client (2026-10-07): `p9_session_entry(tag)` (NULL
  past the table), `p9_session_next_active(&tag)` (the active entry at the
  lowest tag at or above it, idle chunks skipped), `p9_session_owner` /
  `p9_session_set_owner` (the client's rpc registered on an active tag; an
  inactive tag takes none and the call returns false, so an owner never
  outlives its tag), `p9_session_next_sync_owned(&tag)` (as `next_active`, over
  the entries a sync waiter owns), and `p9_session_mark_async(tag)` (counts the
  op against the async share).
- `retract_unsent` returns `0` when it took the op back and `-1` on a guard
  (inactive, flushed or abandoned tag) or a failed re-bind; the tag is freed
  either way once it passed the guards.
- `p9_dispatch_result.bound_new_fid`: the new fid a walk's reply bound, or
  `P9_NOFID`. An ownerless dispatch hands it to the client's orphan sink.

## Mechanism

**State machine**: INIT → (Rversion, NOTAG, out-of-band) → VERSIONED →
(Tattach/Rattach, binds `root_fid`) → OPEN → CLOSED. Tversion never enters
the tag table — it uses NOTAG (0xFFFF, never allocated) and the dispatcher
special-cases Rversion in state INIT, negotiating msize DOWN to
`min(server, proposed)`. It validates the exact supported 9P2000.L dialect
and refuses a negotiated size smaller than a frame header before publishing
VERSIONED; syntax alone is not protocol agreement.
`9p_session.version_handshake` includes those refusal regressions.

**Tag table (2026-10-07, ARCH 21.11, `dec-2026-10-07-tag-pool`)**: tag value
== table index, tags 0..0xFFFE (`P9_TAG_LIMIT`). Chunk 0 (`tags0`,
`P9_TAG_CHUNK` = 64 entries) lives in the session; `alloc_tag` takes the
lowest inactive entry and, when a share is full, `grow` adds the next
64-entry chunk. A session with a user at one end has `n_own` of them at
`tags_own` (`p9_session_use_pool`: three, in the client's own block, cleared when
the table grows into them), which take no memory; past those `grow` allocates one
(`KP_ZERO`; the 1024-pointer directory with the first) under the client's
spinlock -- no allocation there sleeps -- and keeps it until `p9_session_destroy`
frees it. A failed allocation is no free tag, never an error. Each chunk counts its active entries, so `alloc_tag` skips full chunks
and `next_active` skips idle ones: a walk over a grown table costs what is in
flight. Each chunk also counts its sync-owned entries (`n_sync`: an owner on an
entry not marked async), kept by `set_owner`, `mark_async` and
`clear_outstanding`; the client's reader handoff walks only those, so thousands
of async ops in flight do not lengthen it (audit r1 F1). The table never
shrinks: a session that once held 16384 deferred async ops keeps its 1024 chunks
and the directory (about 4 MiB) until destroy, on the accounts that made it grow
or, on a session of the system's own, out of the reserve and bounded (I-32).

The shares (part 2) are of the table as it stands (`share_room`): an op (any T
but Tflush) is admitted only while `n_active - n_flush` is below half of the
tags the table has and below `ops_max` (`P9_OPS_MAX` = 32767), and a full share
grows the table by a chunk first; a Tflush takes any free entry. A victim has at
most one Tflush and keeps its tag until the Rflush, so flushes never outnumber
ops and a Tflush finds a tag always, also in a table that memory does not let
grow. A table at `tag_limit` is bounded by the constants alone
(`2 * P9_OPS_MAX <= P9_TAG_LIMIT`, a `_Static_assert`, keeps the headroom of a
whole one); a reservation caps `tag_limit` low (the private engine's does), and
that engine sends no Tflush. Async ops that may park on the server (`mark_async`
with `parks`, `n_async`) are admitted by the client only while
`p9_session_async_room` says so: below a quarter of the table and `async_max`
(`P9_ASYNC_MAX` = 16384), growing it the same way. One that is answered at once, for
a thread that waits (a poll's snapshot), is async too (no sync waiter owns it, so the
handoff walk passes it over) but is counted in the op share alone.
`ops_max`, `async_max` and `tag_limit` are session fields set from the constants
at init; tests lower them (a `tag_limit` at the share stands in for a reserved
table). Back-pressure still surfaces as a send-side `-1`, never a silent
overwrite; above it the client waits for a tag ([[sub-kernel-ninep-client]]).

Each entry also carries the client's registration (`owner`, which replaced
the client's `inflight[]` array: an entry cleared drops its owner), the
`async` flag, and, on a flush victim, `flush_tag` -- the tag of its Tflush, so
`flush_unstage` finds the flush without a search.

**Fid table**: the slot table above (4096 since FT-3a1; 1024 after the #198
fid-ceiling chain, 256 before), indexed by number. `SendClunk` **unbinds at send time** — the canonical
client discipline: no further op can target the fid even while the Rclunk is
in flight, and an Rlerror on the clunk leaves it unbound (the client already
treated it as gone). `send_walk` pre-checks fid-table capacity (RW-4 R-B-F1)
so exhaustion fails closed *before* the round trip.

**Reserved slots (2026-09-29, FID-LIFECYCLE section 9).** Every outstanding
op that may leave a fid bound when it ends holds a slot of the table
(`p9_outstanding.holds_slot`, counted in `n_reserved_slots`): a walk naming a
new fid reserves the slot that fid will bind, and a Tclunk keeps the slot of
the fid its build unbound until its reply or a take-back. A new reservation
needs a FREE slot below the walker's limit (`slot_room`); a walk's bind or a
take-back only turns a reserved slot into a bound one (`slot_bind`, by number). So bound plus
reserved never exceeds the table, and neither a walk's Rwalk nor a take-back
can find it full, even when the caller dropped `c->lock` to park after the
build. This retired the walk's old dispatch-time capacity race (a peer
bound the last slot while the walk waited, and the walk failed with EIO
although the server had bound its fid). `clear_outstanding` releases a slot
still held. The dispatch-side bind failure that remains is only a duplicate
bind, which completes the op as a **synthetic Rlerror EIO** rather than
returning `-1`, because the client latches the whole shared session dead on
a dispatch `-1` (the R3-F1 lesson).

**Exhaustion here is silent at BOTH endpoints, which is what made it the
invisible layer of the #198 hunt.** `fid_alloc` refuses before any
T-message is built, so the client sees a generic failure and the server
never learns a request existed — three rounds of theorizing at either end
died on a refusal that sat between them. The ceiling was lifted 256 ->
1024 rather than made dynamic; the refusal path is unchanged, so the same
blindness returns at 1024. A future ceiling hunt should instrument here
first, not last.

**Per-op-family send preconditions** (the spec's "no other in-flight op on
the same fid" discipline, enforced via `any_outstanding_on_fid`):

| Family | Concurrency on one fid |
|---|---|
| lopen, lcreate, setattr, rename | EXCLUSIVE (server-side fid/identity mutation) |
| read, write, getattr, readdir, statfs, fsync, readlink, weft, weftio | CONCURRENT (offset/identity explicit on the wire) |
| symlink, mknod, mkdir, renameat, unlinkat, link | CONCURRENT on the dirfid (server serializes per-entry) |
| clunk | EXCLUSIVE + send-time unbind |
| walk / walkgetattr | destination fid must be unbound, un-targeted, non-root, ≠ NOFID |

`any_outstanding_on_fid` has **seven callers** (clunk, walk-new_fid, lopen,
lcreate, walkgetattr, setattr, rename) — the in-code comment demands the
list stay current because a stale list narrows future audit scoping
(#52/#53 R2-F2). It EXCLUDES `abandoned` entries and `awaiting_flush` entries
whose owner is gone: a cancelled op will never act on its fid, so it must not
block a fid op — this is what makes Tflush-then-immediately-Tclunk (the #294
cancel-at-close) legal before the Rflush arrives. A flushed op whose owner
still waits (`owner_waits`, flush(5), 2026-09-30 round 3 F4) stays LIVE: a
reply that beats its Rflush is applied in full, so it may yet act on its fid.
The client sets the bit when it stages that Tflush and clears it when the
owner dies in the flush wait; `dispatch_flushed_rmsg` clears it once the op
has acted, and `flush_unstage` and `clear_outstanding` reset it. The Tflush
entries themselves are skipped too: a flush acts on no fid, and its entry
carries `root_fid` only as a placeholder, which refused a setattr of a
raw attach root fd while any flush was in flight (flush(5) round 4 F4,
pre-existing since #845; flush(5) made flushes routine).

**The retirement rules (I-10 mechanized).** A tag frees by exactly one of:

1. Its reply arrives → `clear_outstanding` in the dispatch tail.
2. It was abandoned with a Tflush in flight (#845): `send_flush` sets
   `victim->awaiting_flush` and records `flush_oldtag` on the flush's own
   tag. A late original reply on an `awaiting_flush` tag is
   **absorbed-without-completing** (dispatch returns 0, no clear) — the
   **Rflush is the sole authority** that frees the victim (the TFLUSH
   dispatch arm). Freeing on the late reply would allow reuse while a stray
   twin reply is still possible — the exact I-10 mis-attribution the naive
   fix introduces. flush(5) says a reply that arrives before the Rflush is
   honoured as though the request had not been flushed, and the only fid
   state a reply creates is a walk's new fid: `honour_late_walk` binds it
   into the slot the walk reserved (a TWALK on any Rwalk, a TWALKGETATTR on
   a full walk only) and reports it in `bound_new_fid`. `holds_slot` doubles
   as "not yet honoured", so a duplicate late reply binds nothing; an
   Rlerror binds nothing, and the Rflush then releases the reservation.
   When the owner still waits (a caught note, 2026-09-30), the client uses
   `dispatch_flushed_rmsg` instead: `apply_rmsg` -- the shared body of the
   type check, per-kind parse, mutation and result -- runs in full, and the
   tag stays reserved all the same. The walk arms' `slot_bind` releases the
   slot, so a duplicate still binds nothing.
3. It was never sent (#52): `abort_unsent` clears it immediately — sound
   only because the transport send contract is all-or-nothing (zero bytes
   pushed ⇒ the server never saw the tag ⇒ no late reply can exist).
   Fail-soft guards: inactive / `awaiting_flush` / `abandoned` tags are left
   alone.
   `retract_unsent` (NP-4b, the async submit's full-ring path) also re-binds
   the fid a never-sent Tclunk unbound at build, into the slot the Tclunk
   kept: the server still holds it, and 9p_client.tla has no step for a send
   that never happened. Since 2026-09-29 every never-sent Tclunk on a live
   session is taken back this way (the client then returns `-P9_E_AGAIN` and
   the fid goes to the closer, [[sub-kernel-ninep-attach]]); `abort_unsent`
   keeps a dead session's, whose fids died with it.
4. Its owner is gone with NO flush in flight (#53): `flush_rollback` (the
   flush frame itself hit EAGAIN — undo: free the never-sent flush tag,
   clear `awaiting_flush`, set `abandoned`) or `mark_abandoned` (the flush
   could not even be built — pool full / wrong state). An `abandoned` tag is
   freed by its late original reply, drained ownerlessly. The `abandoned`
   bit exists because a rolled-back victim without it counts LIVE in
   `any_outstanding_on_fid` and refuses the #294 cancel-then-close Tclunk —
   re-opening the netd slot leak on exactly the congestion path #53 targets
   (the #53-audit F1). Its owner STILL WAITS and the flush never left
   (2026-09-30): `flush_retract` frees the flush's tag and clears
   `awaiting_flush` WITHOUT setting `abandoned`, so the victim is an ordinary
   live op again, guards its fid, and is freed by its reply (case 1). Both
   undo through `flush_unstage`.

**Rflush residual** (documented in the dispatch arm): a NON-conformant
server's duplicate Rflush after the flush tag was freed+reused is
indistinguishable on the wire (9P has no per-tag generation) — the generic
"one reply per tag" trust envelope, [[seam-845-untrusted-server]].

Both walk arms parse with the op's own requested count (`walk_nwname`) as the cap,
not `P9_MAX_WALK`: every caller sizes its qid and attr arrays by what it asked, so a
reply naming more fails the parse, which is a protocol violation and ends the
session. An ownerless late reply under a flush is absorbed and binds nothing.

**Walkgetattr partial-walk nuance**: the TWALKGETATTR dispatch arm binds
`new_fid` ONLY on a full walk with a real destination (`nwqid ==
walk_nwname && new_fid != P9_NOFID`) — correct 9P2000.L partial-walk
semantics, required by the multi-name POUNCE. The plain TWALK arm still
binds unconditionally (its callers send 0/1 names, where partial cannot
exist — the deferred refinement is noted in place).

## Who pays for the tables (2026-12-24, audit round 12, F2; ARCH 21.11 part 1)

A program decides how many requests wait and how many files are open, and its server how
long: up to 1 MiB of tag chunks and 11 pages of fid chunks a session, kept until its end.
`p9_session_use_pool`, called with the Larder's mark (`p9_client_use_pool`, at both attach
sites, [[sub-kernel-ninep-attach]]), makes both tables grow in the user pool, on the account
of whoever makes them grow (`table_alloc`, `alloc_user_bytes` in [[sub-kernel-mm-phys]]). A thread
of the kernel's, a closer or a ring's poll thread, has no account that a limit binds, so what it makes
them grow by is on `payer`, the account that paid for the session (`account_current_or`), or the system's where the
system attached it. A limit is asked under the accounts' lock, which may not be
taken under `c->lock` (SHARED-MEMORY-ACCOUNTING 6). So where the payer has one, or an account above it,
`grow` and `fid_grow` get no memory (`alloc_user_bytes`), and the table says what it lacks:
`p9_session_tag_lack(s, async)` and `p9_session_fid_lack(s, exempt)` answer a directory, a chunk, or NONE
where no piece would help (no limit, room already, a table at its cap, a chunk in a page it has). The
client lets its lock go, has the piece made with the limit asked (`p9_session_piece_alloc`), and gives it
(`p9_session_give`), which refuses one that is no longer the next, or a chunk of tags that no share wants any
more: a peer has grown the table, or the session has ended, and the piece goes back. A directory is given alone and stays, so a chunk refused after it
leaves the account with one or two pages. Until 2026-12-26 the growth was counted and no limit asked, and a
program could go about 4 MiB a session past its limit (S29-546). The
pool reclaims before it refuses, under `c->lock`: a user's 65th open file may cost somebody's
cached page, not an error. Refused, a tag is waited for (64 are in the session itself) and a
walk waits or answers ENOMEM. What a growth may take is its caller's to say (`enum p9_grow`,
audit round 13): the TCB's walk or op is never refused (`P9_GROW_EXEMPT`; a clunk is not the
TCB's, since closers send them for everybody), and a submit under a lock that others need
takes only what is free (`P9_GROW_SPARE`). `p9_session_wants_memory` tells a full share that
memory alone keeps from growing from one at its cap; the client's wait asks again by it. A session that has already grown keeps the kernel's memory, so
a free always matches its allocation. Loom's service sessions reserve their tables up front
and are charged there. Tests: `9p_session.tables_are_paid_for`, `9p_session.tables_in_a_full_pool`,
`9p_session.a_limited_payer_is_asked_apart`, the client's three that end in `under_a_limit`,
`9p_session.shares_follow_the_table`, and both `whose_cache` tests ask the mark.

## Data structures

`struct p9_session`: magic (`0x50395345` "P9SE"), state, root_fid, msize +
negotiated_msize, the fid table (`fids0`, `fid_dir`, `n_fid_chunks`, `fid_alloc_limit`,
`n_bound_fids`, `n_reserved_slots`, `n_unsent_slots`, `n_reserved_nonexempt`), the tag table (`tags0`, the
inline `struct p9_tag_chunk`; `tag_dir`, `n_chunks`; the counters `n_active`,
`n_flush`, `n_async`; the limits `ops_max`, `async_max`, `tag_limit`),
monotonic `next_op_id`, sent/completed counters. `struct p9_tag_chunk`: 64
entries + `n_active` + `n_sync`. `struct p9_outstanding` (40 bytes): `active`, `kind`
(the T-opcode), `fid`, `new_fid`, `op_id`, `awaiting_flush`, `abandoned`,
`holds_slot` (a reserved fid-table slot), `flush_oldtag`, `walk_nwname` (the walk's
own count, which caps both walk kinds' replies and says whether one was full),
`mutates` (the op changes the server: by kind, and a Tlopen only with `O_TRUNC`; leg
`9p_session.mutates_mark`), `flush_tag` (a victim's Tflush), `async`,
`owner` (the client's registered rpc). `n_reserved_slots` counts
the held slots. Compile-time: MAX_OUTSTANDING ∈ [1, 0xFFFE] (room for NOTAG); the
fid chunks cover `P9_SESSION_FIDS_MAX` exactly, and the reserve leaves room below it.

`p9_session_kind_mutates` is the kind table behind `mutates` (leg
`9p_session.mutates_kinds`, over every kind), and an honoured late reply clears the mark.

`p9_session_send_lock` and `p9_session_send_getlock` carry `client_id` from their caller: the identity a
take's records count against on the server (operator vote 38). Its `proc_id` stays the
fid, the owner within one session.

## Concurrency

None internal — deliberately. The session is a pure state machine mutated
only under the client's `c->lock` ([[lock-9p-client-c-lock]]); its
dispatch runs from the elected reader's demux and from synchronous submit
failures, both lock-held. Any future caller outside the client must bring
its own serialization.

## Invariants enforced

![[inv-i10#Statement]]

![[inv-i11#Statement]]

Enforcement sites: `alloc_tag`/`clear_outstanding` + the four retirement
rules above (I-10); the slot states + send-time clunk-unbind + the
per-family preconditions (I-11): a number is handed out only while FREE. Bound plus
reserved slots never exceed the allocated table, so a take-back restores exactly the binding the build
removed (I-11) and a walk's server-side bind is never lost to capacity. The dispatcher's type check (`expected_r ==
kind + 1`, Rlerror always admissible) plus tag-echo verification per parse
arm closes reply mis-pairing (the spec's `OutOfOrderCorrectness`).

## Error paths

Send: `-1` on state/magic/precondition/window-full/codec failure. Dispatch:
`-1` on malformed header, inactive tag, tag out of range, type mismatch,
parse failure — the CLIENT treats a dispatch `-1` as a protocol violation
and latches the session dead ([[haz-shared-stream-desync]]), which is why
the two LOCAL failure arms (a duplicate bind on walk/walkgetattr, the only
refusal a reserved slot leaves) deliberately complete with a synthetic
`T_E_IO` error instead.

## Performance

`alloc_tag`: O(chunks + 64) with full chunks skipped; `inflight` and the
share checks are O(1) counters; the reader handoff walks only chunks holding a
sync waiter. `any_outstanding_on_fid` (seven fid-exclusive builds), the client's
`mark_dead` and `/ctl` snapshot walk every active entry, idle chunks skipped:
O(in flight) under the client's lock, up to the op share on a session that holds
that many (OPEN-BUGS, audit r1 F1). O(n_bound) fid scan. The tag wait is not
FIFO: a waiter re-tests on every freed tag and a fresh op may take one first
(`tag_pool.tla`'s strong fairness on `Take` is an abstraction, r1 F7).
The table allocates only when a share of it is full (ops at half, parked async ops
at a quarter) and the session has no chunk of its own left -- a 4 KiB page per
chunk and an 8 KiB directory once -- and frees at destroy.

## Prosecution

- **The retirement matrix**: any new path that clears an `awaiting_flush`
  tag outside the Rflush arm is an I-10 break (`dispatch_flushed_rmsg` applies
  a reply and must never free its tag); any path that widens
  `abort_unsent` beyond the zero-bytes-pushed set mis-reclaims a live tag
  (a misclassified partial push breaks the stream AND I-10).
- **`any_outstanding_on_fid` caller-list currency** (seven today) and its
  exclusions (an `abandoned` op, a flushed op whose owner is gone, a Tflush
  entry) — removing either of the first two re-opens the #294 clunk-refusal
  leak, and removing the third refuses root-fid ops during any flush; adding
  an exclusion without the will-never-act-on-the-fid argument breaks the
  live-op discipline.
- **Dispatch `-1` vs synthetic-error discipline**: a new dispatch arm that
  returns `-1` for a LOCAL condition kills the shared session for every
  mount that resolves through it (the R3-F1/R-B-F1 class).
- **Send-time unbind ordering** (unbind BEFORE `mark_outstanding`) and the
  walkgetattr full-walk-only bind.
- The `t != oldtag` argument in `send_flush` (alloc_tag skips the active
  victim, so `mark_outstanding(t)` cannot clobber the victim pointer; a growth
  adds a chunk and moves no entry, so the pointer also survives a grow).
- **The tag table's counters and shares** (ARCH 21.11): `n_active`, `n_flush`,
  `n_async` and each chunk's `n_active` change only in `mark_outstanding` /
  `clear_outstanding`, and `mark_async`; a path that sets or clears `active`
  any other way breaks the share arithmetic, and with it `FlushAlwaysFits`.
  Prosecute an op admitted without the op-share check (a new `alloc_tag(s,
  true)` caller that is not a Tflush voids the headroom), a victim with two
  Tflushes, an entry pointer held across a `kfree` (only destroy frees), a tag
  at or above `tag_limit` handed out, an `owner` set on an inactive entry, and
  an owner written other than through `set_owner` or `entry_zero` (it would
  skew `n_sync`; an undercount hides a sync waiter from the reader handoff).
- **Slot accounting**: every path that ends an op must release its
  reservation (`clear_outstanding` does, first) or turn it into a binding
  (`slot_bind`); only a NEW reservation may check `slot_available`. A path
  that reserves without the check, or binds without releasing, lets bound
  plus reserved exceed the table and a take-back fail.

## Seams

- [[seam-845-untrusted-server]] — the one-reply-per-tag trust envelope
  (duplicate Rflush / duplicate replies from a non-conformant server; wire
  tag generations are the v1.x ABI lift).
- Partial-walk binding on the plain TWALK arm (bind-unconditional; safe for
  its 0/1-name callers, refined only if a multi-name TWALK caller appears —
  noted in the dispatch arm).

## Caveats

- `p9_dispatch_result` is cleared per call; never read fields after a `-1`
  return, nor a member of `body` that is not the reply's kind. It is a caller's
  local, and two of them lie on the deepest chains of the kernel stack (the
  waiting op's, and the elected reader's that takes another op's frame below it),
  which is why `body` is a union.
- `zero_result` clears by words, not by fields, and the word is a type that may
  alias them (`__may_alias__`): the kernel is built with strict aliasing, so a
  plain `u64` store could be moved behind a field's. A ring's getattr and statfs copy
  their record to user memory as it lies here, and `struct p9_attr` has 7 bytes of
  padding and `struct p9_statfs` 4: cleared by fields (until 2026-12-25), those
  carried what the kernel stack had held. `9p_session.getattr_round_trip` and
  `.statfs_round_trip` soil the result before the dispatch and look at the padding.
- Tversion is unflushable (NOTAG, never in the tag table) — `send_flush`
  rejects it structurally; it is also valid in VERSIONED (so a hung Tattach
  IS flushable).
- The session knows nothing of msize payload clamps — those live in the
  client (CF-3 `client_max_read_count`/`client_max_write_payload`); the
  dispatcher's Rread/Rreaddir `data_cap` is derived from
  `negotiated_msize - 11`.

## Provenance

(generated from incoming `touched` edges — shaped by P5-session,
P5-wire-io/-meta/-mutation, #845 [[chg-2026-06-04-845-tflush]], #294
[[chg-2026-06-21-294-cancel-at-close]], #52/#53
[[chg-2026-07-13-5253-send-dispositions]], POUNCE P-2/P-3, RW-4 R-B-F1.)

## Tests

`kernel/test/test_9p_session.c` — ~51 registered `9p_session.*` cases: the
handshake, per-family round trips with synthesized Rmsgs, every send-side
refusal (unbound fid, bound destination, root violations, in-flight
conflicts, state gates), dispatch rejection (wrong tag / wrong type /
inactive), and the flush machinery regressions
(`9p_session.flush_reclaims_both`,
`9p_session.late_reply_does_not_free_awaiting_flush`,
`9p_session.abort_unsent_reclaims_tag`,
`9p_session.flush_rollback_restores_victim` — the last two revert-probed at
their landing). The reservation and flush(5) (2026-09-29, each seen RED by a
sabotage): `9p_session.walk_fid_full_no_latch` (leg (b): a peer's walk cannot
take a walk's reserved slot, and the Rwalk binds into it),
`9p_session.clunk_retract_after_peer_fill`,
`9p_session.flushed_walk_late_reply_binds`. The living owner's flush(5)
(2026-09-30): `9p_session.flushed_reply_honoured_for_waiting_owner` (the whole
reply is applied, the tag stays reserved, a duplicate binds nothing, a
wrong-type reply is refused, an Rlerror is honoured) and
`9p_session.flush_retract_restores_live_op` (the retracted op still guards
its fid, and its reply frees it), `9p_session.flush_owner_waits_keeps_fid_live`
(a waiting owner's op guards its fid until it has acted; a dead owner's does
not) and `9p_session.flush_names_no_fid` (a Tflush in flight does not hold the
root fid; a live op on it does).

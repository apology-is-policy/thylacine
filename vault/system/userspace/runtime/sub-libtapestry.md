---
id: sub-libtapestry
type: sub
title: "libtapestry — the client weave and the shared event ring"
parent: moc-userspace-runtime
code:
  - usr/lib/libtapestry/src/ordered.rs
  - usr/lib/libtapestry/src/seat.rs
  - usr/lib/libtapestry/src/lib.rs
  - usr/lib/libtapestry/src/ring.rs
  - usr/lib/libtapestry/src/admission.rs
  - usr/lib/libtapestry/src/relief.rs
  - usr/lib/libtapestry/src/offers.rs
  - usr/lib/libtapestry/src/window.rs
  - usr/lib/libtapestry/Cargo.toml
audit: hard
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/TAPESTRY.md"]
created: 2026-08-04
updated: 2026-12-30
---
## The re-attach's pace (December 15, M86 d)

`Reattach` paces a re-attach for a client that keeps working between tries:
the console renderers keep draining their console so no program blocks on a
full pipe. `Reattach::begin(now)` is bounded by `COMPOSITOR_RETURN_MS`
(`within(now, ms)` by any bound). The first try is due at once; each failed
one (`failed(now)`) puts the next `connect_retry_ms` later, 50 ms doubling to
500 ms, but never past the bound, so the last try falls on it; `failed`
answers false once the bound has passed. `wait_ms(now)` rounds up, so a poll
that waits it never wakes before the try is due. `connect_within` keeps the
same pace with a sleep between tries. Host tests
`a_re_attach_tries_at_once_then_backs_off`,
`the_last_try_falls_on_the_bound_and_then_it_ends`,
`a_poll_for_wait_ms_never_wakes_before_the_try` and
`the_keepers_horizon_bounds_the_default_re_attach`.

`PresentWatch` is the patience of a renderer whose presents fail (2026-12-22).
`failed(now)` says to give up once at least 240 have failed and `PRESENT_GIVE_UP_MS` (60 s)
has passed since the first; `landed` starts it afresh. A GPU stall refuses every direct
present for up to 30 s, and the bare count of 240 it replaces was about 4 s of one. Host
tests `a_stall_the_broker_ends_never_ends_a_renderer` and
`presents_that_never_succeed_end_it_after_the_bound`.

`FirstConnect` is the patience of a console renderer's first connect, which may
come while the keeper is between two incarnations. `failed(now, &e)` gives the
pause before the next try, or `None` to give up: `Connect` and `Gone` run on a
`Reattach` to the keeper's horizon, and any other error, which only a living
compositor gives, gets 25 tries 200 ms apart. Host tests:
`a_first_connect_waits_out_an_absence_to_the_keepers_horizon` and
`a_living_compositors_refusals_are_few_whatever_absence_came_before`.
`global_ctl_once`, the one-shot ctl write before any surface exists, answers
`Gone` when the compositor died under it: after a failure it opens the same
tree's `ctl` to read, which a dead session fails and a living one that refused
the verb does not.

## A program with one window that gives its pixels back (2026-12-25)

`window::Window` is a fullscreen storage surface (TAPESTRY-STORAGE) on a private SQPOLL ring, with the answer to a
refusal (SHARED-MEMORY-ACCOUNTING section 19) in it. It is made at one pixel, as a session's rebuilt tile is, and comes to its pane's size in the first `turn()`: made at the
display's size it would need more than its pane does, and that refusal would be final. `turn()` waits and takes the compositor's offers itself. It hands out
`Paint` (the whole window, at the size it has now; never the one pixel, `paintable`), `Dark(why)` once when the user is to be told that it has nothing to show, and
every other event. While it waits for another size with a picture at the old one, `Dark` is not said. `follows` decides which: a stale offer and pixels given back are nothing to the program; a size refused for
memory leaves the old pixels, which want the paint all the same; a resume that failed for good leaves it dark until it is
shown anew; a size that failed for good ends it, as `handle_configure`'s error did. The ring is SQPOLL because the waits between
two looks at the account have an end, and a plain ring's reads are driven only inside a wait that has none. Its pixels leave the account what
a session's tile leaves (`Keep::on`, read again with each size since the display may be another): a program of a session is on the session's account, and one that took the last of the room
would have the kernel end the session at the next page it touches.

A window holds no other pixels whose going would begin its looks again. So `Relief::came` begins them for every `CONFIGURE` that a waiting pane takes note of, also at the size
it has: the compositor sends those when a pane beside it went. What the last try read stays, so another try needs news of the account.

After its eight quick looks a pane that waits is looked for once in two seconds (`SLOW_PAUSE_NS`), as long as it waits: another program may give memory back, and
nothing says so while the account's level stays the same. `deadline` is the next look of either kind, and `soon` the next quick one: an owner that gives up what cannot be had
does so when that is None. `eased` begins the quick ones again for a word from outside.

`relief::Watch` is a watch on the program's own account (`ACCOUNT_WATCH`, [[abi-memory-account]]), to be polled for reading. `news` reads it and has `Level` say what a change
asks for: `Short` when the level rose, unless it said so less than 10 s ago (`AGAIN_NS`), and `Eased` when it fell. The session has one; `Window` has none, since it has no caches.
`figures` is the query's room for the class pixels are charged to (version 3's `room`), and not worked out from its limit any more.

`relief::Relief` (when to ask again for what was refused) and `offers::answer` (what an answer to an offer comes to) are halcyond's
session's too, which has a pane for each tile ([[sub-halcyond]] says how it uses them). They came from there and are pure.
Host tests: `relief::tests`, `offers::tests`, `window::tests`. `Window` itself ran as `gallery`'s in
`ls-halcyon-under-pressure.exp` on the Pi (2026-12-26): its pixels are given back while it is hidden, and it has them again
under a limit, once there is room.

## Compositor gone, and the re-attach (December 15, vote M98)

What a follower needs of the global `ctl` it reads in one go (`EventRing::ctl`, 512 bytes:
the display's lines and the keyboard's come first, and the longest title of a layout leaves
them room). `display_info` and `display_scale` take the display's; `display_and_keymap` also
gives the rest of the `keymap` line, or nothing where that line is not there to its end. A
buffer that ends inside a character counts as far as its last whole one (`characters`), so a
title can never cost the display.

`TapError::Gone` says the compositor is gone; `Closed` keeps saying that the
compositor retired one surface (COMPOSITOR-SUPERVISION sections 6 and 10).
When a session's server end vanishes, the kernel ends every read in flight on
it with the device-gone `-ENODEV` (`CQE_GONE`; kernel/9p_client.c
`client_mark_dead_locked`), which tapestryd never answers itself. The pump
latches `RingCore::gone` on any event read's `CQE_GONE` (`says_gone`, whatever
slot or generation it names, since a session dies whole), and `take_event`
answers `Gone` for every slot once its backlog drains, whether or not that
slot's own read has ended; a blocking `wait` with nothing in flight answers
`Gone` too. A call that fails on the ring passes its error through
`EventRing::verdict`: a present, `reweave`, `handle_storage`, `release`, the
surface and global ctl verbs, `interaction_control`, a surface creation. A
non-blocking pump reaps what the kernel posted, so a death that failed the
call is seen at that failure, and the error becomes `Gone` if the ring has
seen one (`ring::verdict`). A death that no read was in flight to see has told
the ring nothing, so `verdict` then asks (`RingCore::ask_gone`, 2026-12-21):
one Loom read of the session's own `ctl`, tagged `UD_ASK`, on a table entry
past the 48 slots that no surface takes, into a landing zone of its own. The
kernel answers a read on a dead session at once with the reason it died; a
live compositor answers it as any other. The wait is the ENTER's alone, with no
sleep between two of them: on a ring with a poll thread the kernel counts a
request the thread has not taken yet, so the ENTER comes back with a completion
([[sub-kernel-loom]]). Whatever completes meanwhile is
routed as ever (`settle`, the pump's reaping half). `EventRing::alive()` is
the same question for a client about to act on the failure of a call it made
on the session root itself (halcyond's rebuild). `Busy`, the compositor's own
answer, `Full`, this library's refusal, and `NoRoom`, the one's or the other's, stay as they are and reap nothing.
The seat, admission and ordered channels keep their own errors.

`EventRing::connect_within(within_ms, flags)` re-attaches: it opens
`/srv/tapestry` and retries while the open fails, pausing 50 ms and doubling
to 500 ms (the keeper's own back-off bounds, `Reattach`'s pace above), for at
most `within_ms`; a failure past the open returns at once, `Gone` when the
compositor died under it (`adopt_flags` asks before it blames the protocol).
`COMPOSITOR_RETURN_MS` (159 s) is the
keeper's horizon ([[sub-libdriver-discovery]]), pinned to libdriver's
`KEEPER_HORIZON_MS` by a host test through a host-only dev-dependency; the
guest build does not link libdriver. Dropping every `Surface` of the old ring
before the kernel's orphan reaper runs, 2 s after the death, is the client's
part. `Surface::fullscreen_within(within_ms)` is the whole re-attach for a
one-surface client (tapestry-demo; gallery by `Window`, below): a fresh private ring by
`connect_within` and a fullscreen surface on it, a ring that dies before the
surface is up tried again on the same pace, all within the one bound.

Only a stream that broke while the compositor lived (`-EIO`, a malformed
frame) reads as `Closed`: the kernel names a vanished server end the same way
whether the reader or a send met it first ([[sub-kernel-ninep-client]]). Host
tests `a_device_gone_completion_ends_every_stream_as_gone_after_its_backlog`,
`only_the_device_gone_completion_says_gone`,
`the_rings_own_question_has_an_entry_no_surface_takes`,
`a_failure_on_a_gone_ring_reads_gone_unless_the_compositor_answered_it`,
`the_re_attach_waits_out_the_keepers_whole_horizon` and
`the_re_attach_backs_off_to_its_cap`; eight mutants, each red on its test.
The wrappers, `ask_gone`, `connect_within` and `fullscreen_within` are guest
code with no host test; the runtime witnesses are `ls-gpu-sever` (the console
and an SDL program re-attach), `ls-halcyon-session-restart` (a session,
once and then across two deaths in a row) and `ls-halcyon-session-rebuild` (a
session whose tiles' pixels do not fit one budget at once).

## A refused event read is asked again (December 15)

The kernel refuses an async read it cannot send (no free tag, no async room,
or a full send ring) with `-EAGAIN` and a live session (kernel/9p_client.c,
`p9_client_submit_async`). The compositor session's send ring is twice its
msize (`SRVCONN_RING_CAP`), so a near-msize write on a ring's session while
its reads re-arm can be refused. `route` latched every negative result
closed, so such a refusal ended a live surface's event stream and its owner
read `Closed`; halcyond and aurora read that on their main surface as the
compositor's death and exit.

`route` now marks a refused slot `refused` and leaves its stream open
(`CQE_AGAIN`), and `arm_wanted` skips it. Every pump ends by lifting the
refusals, sleeping the back-off and arming them again: 1 ms after the first
refusal, doubling while a pump reaps only refusals, at most
`REFUSAL_BACKOFF_MAX_MS` (32 ms), and any other completion restarts it. No
pump returns with a live stream unread, so a client blocked in `poll(2)` on
the ring fd is woken by the read's completion or by its next refusal, and a
lasting shortage costs one pump per back-off, never a spin. `EventRing::poll`
therefore sleeps up to the cap while refusals last. Host tests
`a_refused_read_keeps_its_stream_and_is_asked_again_once_lifted`,
`a_retiring_slot_frees_on_a_refusal_too`,
`a_slot_joined_again_carries_no_old_refusal` and
`the_back_off_grows_while_only_refusals_come_back_and_restarts_on_progress`;
seven mutants, each red on its test. The pump's sleep and re-arm are guest
code and have no host test.

## `Surface::frame` -- FRAME is opt-in (November 18, vote 144)

`Surface::frame(on)` writes `frame on` or `frame off` on the surface's ctl
(TAPESTRY 18.4). A surface starts disarmed and receives no FRAME until a
pacing client arms it; a re-created surface must arm again. Intent is a
separate axis (the clock's rate, not delivery). So `EventRing::wait` and
`Surface::wait_event` are bounded only by events now: FRAME ticks count only
while some surface on the ring is armed and visible. A client that wants a
bounded wait arms FRAME, or takes a polled ring and gives `poll(2)` its limit
(halcyond folds its own deadlines into one poll, aurora uses
`Surface::wait_event_for`; the battery arms A and B).

`EventRing::take_stranded` (round 48 F1): any surface's poll reaps the whole
ring into every slot's queue, so a later pump can file an event for a surface
whose owner already drained it this pass, and the ring fd no longer shows it.
A slot marks `drained` when a take finds it empty; routing into a drained
slot marks it `late`; any take clears the mark. `take_stranded` reports a late
slot that still holds events and clears every mark, so a slot its owner never
drains costs at most one extra pass, never a spin. Host tests in ring.rs
(three mutants of the marks, each killed).

## Cooperative hidden storage (October 4)

TAPESTRY-STORAGE.md is implemented on Astra; native storage regressions and
the five-row50boot SMP/UBSan matrix pass.
Owned content opt-in, TEV_STORAGE13 and exact visibility tokens preserve the
semantic surface while retiring hidden pixels. Fresh pixel generations bind
weave/present fids; full unheld repaint precedes publication. Client mapping,
Tapestry generation, backend import and scanout each retain their own lifetime
obligation. There is no quota increase or forced reclaim. Legacy clients keep
their prior lifecycle. The library exposes open_storage_claim_on, open_storage_on
(the same where the compositor puts any new window), handle_storage,
is_drawable and is_ready; the renderer must quiesce pixel borrows before handling
storage, and withhold blind input until a successful repaint.

`poll_event` answers a waiting Suspend offer ahead of the slot's other events
(`ring::take_suspend`), and `poll_suspend` answers nothing else. `Surface.dormant`
says that the compositor holds no pixels, so a size that arrives meanwhile is
acknowledged and maps nothing. A resident surface can lack a mapping too: when a
new generation does not fit beside the old, `reweave_once` closes the old one
(`unmap`) and maps once more, and if that fails the surface stands with no
pixels until its next CONFIGURE, of the same size included, or its next reveal.
A surface without storage maps once more too, and there a second refusal is its
end. Until 2026-12-25 the second request could not succeed, because the
compositor repeated a share that the first had used up ([[sub-tapestryd]]). The
probe `kaua-term-probe --storage` fills its own shared-in bound and shrinks one
surface of each kind (scenario `tapestry-storage`).
Host test
`a_suspend_offer_is_taken_ahead_of_a_size_offer_and_nothing_else_moves`, two
mutants, each red.

`EventRing::gone` says whether the ring has been told of the compositor's death.
It reaps first and makes no round trip. A client asks it before it paints after a
wait of its own, because the kernel takes the mappings back 2 s after the death
(`WEFT_REAP_GRACE_NS`) and `pixels` would then fault.

[[spec-tapestry-storage]]:287states/7namedmutants; existing present model6clean/
10namedmutants.122Tapestry+23library tests;11actual-source mutations. Native
stale offer/fid, mapping pin/nonalias, first-full-frame, abort/retry and legacy
checks pass. Actual mapping refusal after22retained generations recovers after
release without surface destruction. Full-width16PTY/14controller physicalF10
passes; hidden output survives reveal and resize. The matrix has50individualPASS outcomes and zero in every failure class.
Its boot coverage does not qualify graphical workloads, Pi or minimum displays;
real Halcyon failed-reveal capture and application activation remain open. Evidence and limitations:
docs/HALCYON-INTERACTION-STATUS.md, work/oct4-hidden-storage/self-review.md.

## A surface's pixels are paid for by who asks (2026-12-24)

`send_funded` sends the three lines that have the compositor allocate: `create`, `resize` at a new size
(a hidden surface has no pixels, and the same size allocates none), and `storage resume`. It sets the
weave's pages aside on the caller's account with a voucher of this connection, the ctl fd being its
name, adds the word `fund=` ([[sub-libhalcyon]]), and closes the voucher after the answer, whatever it was.
A refused reservation is returned and nothing is sent, since the compositor refuses a line that names
nobody (2026-12-25). `ENOSPC` (the connection carries its 64, or the program its eight) and `EAGAIN` (no random
numbers yet) come back as `ENOMEM`, so `NoRoom`: `Busy` promises another offer, and the compositor, which
heard nothing, makes none. TAPESTRY.md 18.3a has the contract, [[sub-kernel-voucher]] the kernel's side.

It is public for a program that speaks the ctl itself: `halcyon layout restore` makes its placeholder
with it, and `tapestry-battery --surface W H` a surface for a scenario that works from the shell.

A resume is paid for at the size last acknowledged. If the pane has another by then the answer is
`Busy`, which `handle_storage` always could say, and another offer comes behind the new size.

In the guest `kaua-term-probe --storage` asks `send_funded` for both of its refusals
(`fund::sent_or_not`): after a reservation past the page budget, and after one with the program's eight
vouchers taken, the surface can still be created, so nothing was sent. `refused_and_asked_again` has a
resume, a size and a new surface refused with all eight taken, and the first two taken with the same events
afterwards, the resume behind another size of the pane.

## Local ordered-stream progress

The ordered exchange exposes runnable local work: a deliverable retained record
or a read/write needing submission. The service folds this into its poll timeout,
so consuming a record rearms the channel without waiting for an unrelated seat
State timeout. Pending I/O and decisions awaiting their write CQE do not spin.
HSC remains first in the executor pass; no extra timer or authority is introduced.

## Ordered interaction channel

`ordered::Channel` selects one unused ctl fid on the existing declared session
connection. It has independent read/write SQEs and nonoverlapping 80-byte buffers
in one registered allocation. It keeps a decision private until the exact write
CQE succeeds, regardless of completion order. Receiver faults are terminal.
Ring retirement precedes buffer and fid release; no borrowed UI ring is used.
A parked read does not prevent writes. HSC cancellation uses its separate lane.

## Independent seat channel (October 2)

`seat` separates normal-connection HSR setup from HSC cancellation. `reserve`'s write
parks through an episode with the compositor. The table can then refuse it for a moment,
as the compositor returns or before the coordinator's first sample, so a refusal retries
on the same fid with a higher request number, up to 200 times at 10 ms. The latter
uses an independently opened resident service connection, fixed 96-byte buffer,
four-entry SQPOLL ring, monotone request/CQE identities and one exchange. Pump
never waits on rendering. Ring teardown precedes registered buffer/fid release.
HIA `preopen`/`from_file` moves only an owned File from setup to the service
executor, which constructs its own Ring; no unsafe Send of EventRing or Ring.
The original `open` also retains its EventRing. Registered in-flight HIA storage
must remain alive even when the broker has cancelled the action.

## Internal admission client (October 1)

`Surface::interaction_control` is the synchronous setup/test helper. The
`admission::Channel` opens one ctl on the same authenticated EventRing session
at setup, registers a fixed 120-byte buffer and fd with a four-entry SQPOLL
Loom, and drives one request WRITE followed by positioned receipt READs.
There is one exchange and one SQE in flight, with no per-action allocation,
open or blocking wait. The renderer can include `poll_fd()` in its existing
wait set. The channel retains its session and drops the ring before its buffer
and fd. Cancellation invalidates the broker ticket; an in-flight channel is
drained or dropped before reuse. New channel construction is setup, not an
allowed per-action substitute for asynchronous operation.

The pure Exchange matches monotonically unique CQE tags and request IDs,
handles partial reads and backpressure, rejects duplicate/reordered CQEs,
and refuses exhaustion. Exact denied decisions remain errors; malformed or
truncated replies poison the channel. The reusable compositor ctl retains one
exact request/decision, rejects old or altered IDs, and returns exact retries
without re-running ACK/CHECK. Receipt correlation is not clipboard authority.
The native admission probe exercises the channel with the actual clipboard
broker; application endpoint/controller activation remains outstanding.


## Purpose

The client half of the graphics protocol: connect to the compositor,
create surfaces, get a zero-copy mapping of each surface's framebuffer,
draw into it, present, and receive events. Every graphical program links
this; [[sub-aurora]] is the one that matters, since it is the console, and
halcyond is the one that stresses it, since it drives a whole
session's worth of surfaces — tiles, tag bars, menus, the status bar — from
one process.

The naming is the design in miniature — a loom weaves threads into fabric,
a tapestry is the woven picture. The client maps a surface's *weave* and
operates a ring to present into it.

**One session, one ring, many surfaces (H-3c-2).** The load-bearing shape
this crate settled into: an `EventRing` is ONE 9P session to `/srv/tapestry`
plus ONE Loom ring, and every surface opened *on* that ring shares both,
taking a slot for its own event queue. The one-surface convenience
constructors (`Surface::fullscreen` / `open`) still make a private ring each
— aurora, the battery, tapestry-demo and warp-prove are single-surface and
unchanged — but a multi-surface client (halcyond) opens ONE ring and every
tile, chrome bar, menu and status bar rides it. The reason is not tidiness;
it is a kernel constraint that a two-ring client silently starves (see
Mechanism).

## Contract

`EventRing::connect()` opens a session to the compositor and sets up its
ring; `EventRing::adopt(root)` wraps a session root fd the caller already
holds (the ring owns it thereafter). `Clone` is another handle to the same
ring — the session closes with the last handle. Surfaces are then minted on
the ring:

- `Surface::fullscreen_on(ring)` / `open_on(ring, w, h)` — a content surface.
- `Surface::chrome_on(ring, pane_id, w, h, leaves)` — a `Role::Chrome` tag bar bound
  to a pane (H-3b); renderer-gated server-side.
- `Surface::menu_on(ring, w, h)` — the one ephemeral `Role::Menu` surface
  (H-3c); invisible until the compositor places it, and torn down by the
  compositor itself. The owner places it with `menu place <id> <x> <y>`, plus
  the word `dialog` for a card that takes the backdrop (HALCYON-INSTRUMENT
  section 10 as revised 2026-09-16); the library carries no verb of its own
  for that, the owner writes it through `global_ctl`.
- `Surface::status_on(ring, w, h)` — the `Role::Status` bottom bar (H-3d);
  `w` must be the display width and `h` one status unit or the compositor
  refuses.
- `Surface::open_claim_on(ring, w, h, token)` — a content surface steered
  into the specific empty leaf a restore token names (H-4b).

`Surface::fullscreen()` / `open(w, h)` are the private-ring shorthands: they
make an `EventRing` and open one surface on it.

`EventRing::connect_within(within_ms, flags)` is `connect` with a bounded
retry, for the re-attach after `TapError::Gone`; `Reattach` is its pace, for
a client that works between tries.

Per surface: `pixels()` hands out the current draw slot as a mutable pixel
slice. `present(rect)` (or `present_rects` / `present_hold`) pushes it,
waits for that submission's completion, and rotates to the next slot.
`handle_configure(ev)` absorbs the compositor's redraw and resize requests,
returning whether the geometry changed. `display_scale()` is the display's
scale in percent, for a client that sizes its own text by it
(HALCYON-SCALE 4): one read of the ring's global `ctl`, and 100 when that
names none, so an older compositor reads as unscaled. `None` when it cannot be
read, which says nothing about the scale: the client keeps the one it had. It is
asked, not told: a client asks at its start and at every configure.

Per ring: `wait()` blocks until ANY surface on the ring has an event, then
routes every reaped completion to its surface's queue; `poll()` reaps
without blocking. A surface's own `wait_event()` / `poll_event()` then take
from *its* queue. `global_ctl(cmd)` writes one verb on the ring's session
root ctl — the conn every surface shares — so a session declaration made
before the first surface names exactly the conn those surfaces will belong
to.

**Authority is carried by which descriptor you hold, not by a check on what
you named.** A surface's control verbs ride the fid the `surface/new` mint
rebound onto that surface — the owning connection, by construction, because
no other connection can even resolve the surface. `global_ctl` rides the
ring's own conn for the same reason. This is the shape that makes the
per-opener session load-bearing rather than tidy: the compositor's gate
checks the connection's kernel-stamped peer, so a verb sent over a shared
mount would carry the mounter's identity, and the shape forecloses that
without an addressing argument.

`Surface::drop` retires the surface (a `destroy` verb, then it leaves the
ring slot, then closes its fds); `EventRing`'s last handle closes the
session.

## Mechanism

**The wire is a handful of file operations and no custom protocol.** Open
the service for the session root; open `surface/new`, which rebinds the fid
onto the new surface's control file and reads back its id; write a `create`
command (with the role/claim suffix for a chrome/menu/status/claimed mint);
open the weave, read its geometry, map it; open the present and event nodes;
join the ring. The compositor-side protocol is 9P throughout, which is why
this crate is small.

**One session per ring is load-bearing, not a convenience.**
`loom_wait_for_completions` (kernel/loom.c) pumps the session of the ring's
FIRST in-flight op only, so a ring spanning two sessions would silently
starve the second: its replies would land only inside a blocking wait or one
of that thread's own RPCs on that session. The H-3c lever measured exactly
this across halcyond's earlier two-rings-on-two-sessions arrangement — a
tile's CONFIGURE arrived only at the next pane-tree RPC, and a menu's
keystroke never. Collapsing to one ring over one session is the fix, and it
is why the shared-ring constructors exist.

**A present is a synchronous write whose completion is the recycle gate.**
`present` stages a fixed-layout descriptor into the surface's region of the
ring's registered staging buffer and does a `t_write` of the present on the
present fid; the compositor composes inside that write's dispatch, so the
Rwrite IS the recycle gate, and the calling thread is the session's reader
for the duration (in-flight event replies demux to CQEs meanwhile). This
replaced an earlier Loom WRITE that bought nothing and cost a second
registered handle per surface.

**Event delivery is a per-slot single-shot read, demultiplexed by tag.**
Each surface's event read is armed into that surface's 128-byte region of the
one registered staging buffer; the completion's `user_data` packs the slot
in bits 40.., a per-join generation in bits 8..40, and the op class in the
low byte. `EventRing::wait` arms every idle slot's read (`arm_all`), blocks
in ONE `enter(GETEVENTS)`, and routes each reaped completion by its tag into
that slot's queue. `poll` is the submit-only form — a non-blocking enter on a
non-SQPOLL ring demuxes nothing, so replies land only inside a blocking wait
or this thread's own RPCs. Reads stay single-shot because a multi-shot read
would re-arm into the same region and overwrite an undrained delivery —
droppable for a frame tick, a lost keystroke for the classes that must never
drop.

**The registered-handle table is index-stable, with a placeholder fid.**
`ring::table` rebuilds the whole table at every join/leave (the kernel has no
per-entry update — `Ring::register_handles` has `IORING_REGISTER_FILES`
replace-whole semantics), and index == slot index: a live slot holds its
event fid, every other index (free, retiring, or left) holds a read-only
`ctl` PLACEHOLDER fid the ring opens once at `adopt`. The stability is the
point: `loom_drain_sq` can leave an SQE unconsumed (the CQ admission gate,
the chain gate), and a dense rebuild between arm and consume would re-bind
that SQE's index to another surface's fid. A stale read on the placeholder
returns text nobody reads — never another surface's event.

**The slot lifecycle is the I-7-shaped hazard, handled in `ring.rs`.** A
`join` takes a free slot and bumps its generation. A `leave` frees the slot
at once if no read is armed, else marks it RETIRING — kept until the
in-flight read completes, so a stale completion can never write a re-minted
surface's region (the generation in the tag is the belt on that brace). A
completion for a slot whose generation has moved on is dropped; a completion
on a retiring slot frees it; a refusal (`CQE_AGAIN`) leaves the stream open
and is asked again after a back-off; any other `result <= 0` (EOF or error)
latches the slot's stream closed so a poll caller cannot re-arm through the
end forever and an errored read's inline CQE cannot satisfy every wait at
once (a spin).

**A resize maps the new generation before unmapping the old.** The ack is
the server's generation fence; a *fresh* weave descriptor is opened (the old
one's kernel-side mapping is pinned to the old generation), the geometry
re-read, the new weave mapped, and only then the old descriptor closed — so
the client stays mapped throughout. The slot cursor restarts, because every
slot of the new generation is untouched.

## Data structures

`EventRing { core: Rc<RefCell<RingCore>> }` — a cheap-to-clone handle; every
public entry borrows the core once for its duration.

`RingCore { ring: Ring, staging: RegisteredBuffer, slots: Vec<ring::Slot>,
placeholder: OwnedFd, root: OwnedFd }` — the Loom ring, the one registered
staging buffer (`MAX_RING_SURFACES` × `EV_REGION` = 48 × 128 B), the slot
table, the placeholder fid for empty table entries, and the session root
(closed with the ring). No manual `Drop`; fields drop in declaration order
(the Loom first, the root last).

`ring::Slot { used, retiring, event_fd, armed, closed, gen, pending }` — the
per-slot bookkeeping. `pending` is the surface's event queue; `gen` is the
completion-matching generation; `closed` is the stream-end latch.

`Surface` no longer owns a session. It holds a *clone* of the `EventRing`, a
`slot: u16` (its place on the ring), the ring's session `root` (read-only —
the ring closes it), its four fids (ctl, weave, present, event), the geometry
(`w`/`h`/`stride`), the `slot_stride`/`nslots`/`map_va`/`cur_slot` of the
mapped weave, a `presents` counter, and `slot_seen: [u64; MAX_SLOTS]` (per
present-slot, the `presents` value at which it was last drawn, or
`SLOT_UNSEEN` — the age bookkeeping `age` reads).

Constants: `TEVENT_LEN` = 24 (the wire event record), `EV_REGION` = 128 B
(the per-slot landing zone), `EV_CAP` = 4 × 24 (records per read),
`MAX_RING_SURFACES` = 48 (chosen as the session's 64-tag table minus the
synchronous RPCs' share — a parked event read holds a tag; since ARCH 21.11
the table grows and ring ops hold at most the async share, so 48 is the
ring's own bound), `SLOT_QUEUE_CAP` = 256 (the
client-side per-slot backlog before arming stops), `MAX_SLOTS` = 8 (the
present-slot rotation the age array bounds).

`Event` is the decoded 24-byte record (kind/code/value/rune/mods/flags/tick).
`TapError` has a `Full` variant (no free ring slot) alongside the transport
and protocol errors; its `Busy` is load-bearing rather than informational —
it means a resize offer went stale and the caller should keep draining.
`NoRoom` (`ENOMEM`; 2026-12-25) is load-bearing too: the caller's account refused the voucher, or
the compositor had no memory, before anything changed. It says that the offer stands, so the same event can
be handled again. That holds for a size whoever refused it, and for a resume when the account did: when the
compositor cannot allocate a resume it was paid for it ends the offer, and `resume_refused` answers `Map`.
A surface to be made answers `NoRoom` for want of memory at either end, and `Create` for the rest. After a resize the surface keeps its size, its
pixels and the standing offer, as one that never acks does (TAPESTRY.md 18.3), so the console
renderers, the chrome sets and `gallery` go on where they took every error but `Busy` for the
surface's end; a tile of a session says that its new size is unavailable, as before. It was a
CONFIGURE all the same, so `handle_configure` invalidates every slot and the caller repaints.
`Surface::pixel_bytes` is what the pixels a surface holds take on the account of who made it, 0 without a mapping.
`EventRing::keep_free(keep)` keeps that much of the account's room: `pay`, through which every surface of the ring has its
pixels allocated, answers `ENOMEM` with nothing sent when less would be left than the surface leaves. That goes with what it is
(`Leaves` and `Keep`, [[sub-libhalcyon]]; `Mint::leaves`): a window all that is kept, a menu a quarter of the heap's part, the bar and the rail nothing, a
chrome surface what its owner says (`chrome_on`, and `leave` when the pane was filled or emptied). `needs` is the room there has to be, on a surface for its
own kind and on the ring for the kind it is given, and `figures` the reading, with nothing taken off. A query and
not a second voucher, which would for a moment hold the room that another thread's next page needs. 0 by default, and then
the account alone answers.
A storage surface that is not dormant and has no pixels, since a granted resize could not be mapped, answers any
`CONFIGURE` by mapping the generation that stands: the compositor grants no other until that one has been presented, and then
offers the newer size again.

`Mint` (internal) is what `create` mints: `Content`, `Chrome(pane_id, leaves)`,
`Menu`, `Status`, or `Claim(token)`.

## Concurrency

Single-threaded by construction. The ring's state lives behind
`Rc<RefCell<RingCore>>`; every public entry takes one short borrow, and
`route` pushes into queues the core owns, so no callback re-enters a Surface
while the core is borrowed. There are no locks and no cross-thread sharing:
a ring and its surfaces are owned by one caller. `Clone` on an `EventRing`
shares the core by reference count, not across threads.

## Invariants enforced

None of the enumerated *system* invariants. This is client code above the
privilege boundary: it reaches the display only through a service its
caller's namespace already grants, and the compositor validates every
request. A defect corrupts this client's own surfaces.

It sits on the *client* side of the surface-share machinery, whose integrity
property (I-40 / I-7) is the kernel's and the compositor's. What this crate
must not do is misuse a mapping it is handed, or route one surface's event to
another — the latter is the slot-lifecycle discipline in `ring.rs`, which is
exactly why that module is factored out syscall-free and host-tested: a
completion lands only in the slot AND generation it was armed for, a retiring
slot is never re-armed and never reused until its last read completes, and
the table index is the slot index.

## Error paths

Every fallible entry returns `TapError`. The surface construction path uses a
cleanup closure (`fail`) that closes the descriptors opened so far, and once
`create` has succeeded server-side it uses `fail_created`, which writes
`destroy` before closing — so a failure past the create point does not leak a
server-side surface for the session's life (the H-3c-2 round F2 fix: the mint
already took a per-conn slot, so a bare close would pin it).

`route` latches a slot `closed` on any `result <= 0` except a refusal
(`CQE_AGAIN`, asked again), so both EOF and a transport error end that
surface's stream for good, and `take_event` returns `Err(Closed)` once the
stream ends and the backlog is drained, or `Err(Gone)` once the ring has seen
the device-gone completion; a call that fails on such a ring answers `Gone`
too (`verdict`). `join` returns `TapError::Full` when the ring's 48 slots are
taken.

A resize failure *after* a successful ack is unrecoverable for that surface:
the server has moved to the new generation while this client still holds the
old mapping, so presents would show zeroed slots. Callers treat any non-busy
error there as fatal, and aurora does.

## Performance

One ring and one registered staging buffer per client, shared across up to 48
surfaces; no allocation on the present path beyond the command strings. A
present blocks until its own completion — the recycle gate — so a client's
frame rate is the compositor's. `wait` wakes on the first event across all
surfaces and drains in one enter, so a session with many idle surfaces pays
one blocking syscall per event batch, not one per surface.

## Prosecution

- **A completion routes only to the slot AND generation it was armed for.**
  The tag packs both; `route` drops a mismatched generation. Without it a
  re-minted slot would inherit a departed surface's in-flight read.
- **A retiring slot is never re-armed and never reused until its read
  completes.** `leave` marks retiring when armed; `join` skips it; `route`
  frees it on the completion. A reuse-before-completion would let a stale read
  write a live surface's region.
- **The table index is the slot index, rebuilt whole.** A dense rebuild that
  moved a live slot would re-bind an unconsumed SQE to the wrong fid.
- **Every construction failure past `create` says `destroy`.** Otherwise a
  refused weave/present/event open pins a server-side slot for the session.
- **A stream-end latches closed.** Otherwise a poll re-arms through EOF
  forever and an errored read spins every waiter.
- **`Gone` is the device-gone completion alone, and it is the whole
  ring's.** An end-of-file or a server's error read as `Gone` ends a session
  on a closed menu; a `Gone` kept to its own slot leaves the client drawing
  on a dead compositor's other surfaces past the orphan reaper's grace.
- **A refusal is not a stream-end, and never a spin.** The kernel's
  `-EAGAIN` says the session is intact; closing on it ends a live surface.
  Asking again at once spins while the shortage lasts, and leaving it
  unarmed strands a client blocked in `poll(2)`.
- **The geometry reply's stride is validated before the mapping is used.**
  Four of the five fields are checked; the fifth — `slot_stride` — is the one
  the `pixels()` safety argument names and the parser trusts.
- **Authority writes stay on the caller's own connection.** A shared mount
  would carry the mounter's identity; the surface-ctl and global-ctl shapes
  ride the owning conn by construction.

## Seams

No damage-tracking help — a client computes its own rectangles. No
double-buffer abstraction beyond the slot rotation. No timeout on any
operation.

**SQPOLL (KT-1.5b).** `EventRing::connect_sqpoll` / `adopt_flags(root,
SETUP_SQPOLL)` sets up a kthread-driven ring: the kernel poll-thread drives
the session's reader and posts completions asynchronously, so the ring fd
(`poll_fd`) becomes pollable and a multiplexing client can wait in one
`poll(2)` over the ring plus its other streams instead of blocking in `wait`.
Any 9P transport may back an SQPOLL ring (LOOM.md 8.6). halcyond's unified poll uses this, and
aurora since 2026-12-29: `Surface::wait_event_for(ms)` waits for one surface's event and no longer
than `ms`, which works on such a ring only (aurora's held input, [[sub-aurora]]).

## Caveats

- **The one unsafe construction's safety comment names the one geometry field
  the parser skips** (task #154). `pixels()` computes its slice base from
  `slot_stride` and states "slot_stride >= w*h*4" as established. The parser
  checks the other four fields of the reply (width, height, row stride ==
  w*4, slot count against `MAX_SLOTS`) and not `slot_stride`. The property
  holds — the compositor computes the slot stride as a page-rounded span — so
  this is a trust-the-server fact written as a checked one, the shape
  [[sub-netdev]] carries at a different joint.

- **The present wait has no bound.** It loops until its own completion
  arrives; a wedged compositor blocks the client indefinitely. Arguably
  correct — the compositor *is* the display, and a renderer with nowhere to
  present has nothing useful to do — but it is worth seeing next to
  [[sub-tls]]'s inverse defect, where the bound sits on the one loop that
  cannot stall.

- **Event reads stay single-shot.** Until the ring can hand out distinct
  buffers per delivery, a multi-shot read would overwrite an undrained one.
  The single-shot re-arm after each drain is correct by construction, one
  arm per delivery batch.

- **The slot bookkeeping is host-tested; the syscall half is not.** The
  crate splits into a default `guest` feature (the `Surface` + the Loom +
  session halves, which need libthyla-rs and the guest) and, with
  `--no-default-features`, the wire types plus `ring.rs` alone — host
  tests drive the routing invariants against a synthetic staging buffer
  (`cargo test -p libtapestry --no-default-features --target
  aarch64-apple-darwin`): an error/EOF stream-end, a dropped older
  generation, a retiring slot freeing on any completion, index stability
  across a rebuild, the full-queue arm stop, whole-record clamping, a foreign
  tag ignored, the join bound, and a refused read kept and asked again
  (December 15). The others are the H-3c-2 audit's regressions
  (F1 re-arm-forever, F2 refused-create leak, F3/SA-4 table stability, F4
  unbounded queue) as executable counterexamples. What stays unproven by test
  is everything behind `guest`: the actual weave map, the resize reweave, the
  present/recycle path — their whole proof is still that the console comes up
  and halcyond drives a session, which exercises the happy path of every
  guest function and few of its failure paths.

## The restore auto-claim (2026-09-02, H-4b-3a)

`Surface::open` auto-consumes an inherited `TAPESTRY_CLAIM` from `/env`
(`take_env_claim`, guest-gated): the offset the restore tool seeds into a
spawned child's environment, a one-shot 32-hex `u128` placement token. When
present, `open_on_bound` upgrades a Content mint to `Claim(token)`, so the
child's FIRST content surface lands in the leaf the tool placed it in and the
child never learns about placement (13.7's opaque cookie; i3 append_layout
minus the swallow hack). One-shot per process via a `CLAIM_TAKEN` latch, but
correctness does not depend on it -- the server-side consume is already
one-shot, so a spent or inherited-stale token falls back to focus placement,
and the latch only spares the wasted "claim unmatched" round trip. Absent or
malformed -> a normal un-placed open, so a normally-launched program is
unaffected (proved: ls-gfx-panes 33/33, the battery has no such var). The
restore TOOL that mints the tokens + spawns the children LANDED at H-4b-3b
(`halcyon layout restore`, in the halcyon crate). H-4b-3b also hardened the
consume: `take_env_claim` now `remove_file`s the spent `TAPESTRY_CLAIM` from the
consuming child's OWN `/env` (a per-Proc deep copy -- the spawner's is
untouched), so a grandchild spawned from a restored child cannot inherit a token
that names a leaf already taken. Best-effort (a `/env` that cannot unlink only
ever degrades a grandchild to focus fallback, never a foreign placement). The
H-4b arc audit closed 0 P0 / 0 P1 / 0 P2 / 2 P3 (NOT dirty); this surface drew
no finding.

## `global_ctl` and `TEV_LAYOUT` (2026-09-05, the KT-1 audit)

`EventRing::global_ctl(cmd)` writes one verb to the compositor's root `ctl` on
the ring's own conn -- the conn every surface minted through `open_on_bound`
shares -- so a `session on` written before the first `fullscreen_on` declares
exactly the conn the surfaces will belong to. Any refusal collapses to
`TapError::Protocol` (E_PERM for a non-session principal, E_BUSY for a seat
held by another principal's live tiles); the caller decides whether to retry
or degrade -- halcyond does both. `TEV_LAYOUT` (kind 10) is the event a
declared session conn receives on one of its surfaces at every structural
layout pass, `value` the layout epoch: re-read `layout`. Other clients never
see it.

## `set_single_slot` — the single-slot discipline (2026-09-05, the fullscreen-zoom fix)

`Surface::set_single_slot(on)` sets `Surface.single_slot`, and when on the
present path stops rotating the draw slot (`if !self.single_slot { rotate }`):
every present redraws and pushes slot 0, the app's own framebuffer, complete by
construction. It is the client-side DECLARATION that answers the compositor's
#56 patchwork latch honestly -- a native single-slot client (thyla_tap's
discipline; the tapestry-battery's `singleslot` leg) declares it, so partial
damage from it is a hint, not a rotating accumulator's patchwork, and
[[sub-tapestryd]] letterboxes rather than crops it. The compositor's own
`slots_presented` bitmask is the belt (it never sees a second slot from such a
client); this is the brace. See [[sub-tapestryd]]'s fullscreen-zoom section and
[[haz-latch-keyed-on-proxy]].

## `TEV_CHORD` widened: the delivered close (2026-09-15, I-7b)

`TEV_CHORD` (kind 12) carries the Super chords the compositor does NOT act on
itself, because they live in the environment rather than in the compositor.
I-7 defined `code` 1 = picker and 2 = help, both with `value` 1. I-7b adds
**`code` 3 = close the focused pane**, and it is the one whose `value` is not
1: it carries the FOCUSED PANE's id, so the owner acts on the compositor's
focus at the instant the chord fired rather than re-deriving it from a
`layout` file it may have read a wake ago.

It is also the only delivered chord with a FALLBACK, and that asymmetry is
deliberate. The picker and the keyboard reference exist nowhere but the
environment, so with no registered rail there is nothing to do but say so and
drop them. A close must still HAPPEN: [[sub-tapestryd]]'s `deliver_chord`
therefore reports whether the rail actually took the event, and its `Close`
arm performs the structural close itself when there is no rail (the legacy
profile, or no session) or when the rail's queue was too full
to take it -- which retires that rail. In a declared session under Instrument
it is refused and said instead (2026-12-25): nobody can say whether the tile
runs a program, and a running one is never closed unasked.

The owner's half belongs to [[sub-halcyond]]: it asks with the
HALCYON-INSTRUMENT 14.5 running-close dialog when the named tile's last
command is RUNNING, and closes by verb otherwise, carrying NO final-tile
protection -- section 6.5 reads `Super+Q` as the structural act.

## `TEV_CHORD` code 4: the history chord (2026-09-25, TC-1b)

**`code` 4 = forget the focused pane's history**, its `value` the FOCUSED
PANE's id, as the close's is. Unlike the close it has no fallback: the
compositor holds no transcript, and nothing but this chord may delete one, so
with no registered rail the chord is said and dropped, like the picker and the
reference. The owner ([[sub-halcyond]]) resolves the id against the tiles it
hosts and forgets that tile's history, and only its history. There is
deliberately no verb that does the same.

## The ring says a session's layout notice (2026-09-29)

tapestryd fans a declared session's structural notice (TEV_LAYOUT) to ONE of
its surfaces -- the lowest surface slot the seat owns ([[sub-tapestryd]]) --
and after enough churn that is as often a chrome, the status bar or a menu as
a tile. A notice is an event on that surface's stream, so it was only as good
as its surface: a pump that never looked for it dropped it, and a surface its
owner dropped took it along -- `ring::leave` clears the slot's `pending`, and
`ring::route`'s retiring arm discards the dropped surface's last read. The
Operator's Manual chunk's device run 13 lost one that way: a restore onto a new
workspace never filled its pane ([[sub-halcyond]]).

`ring::route` now returns whether a completion carried a TEV_LAYOUT, scanning
every whole record of the batch -- also the retiring arm's, whose events still
go nowhere -- and `RingCore` latches it as `layout_hint`. `EventRing` gains
`take_layout_hint()` (read and clear) and `layout_hint()` (peek). The ring
reaps every surface's completions as they arrive, so the mark is set whichever
surface the compositor picked and whether or not its owner ever polls it for
the notice. A hint on every `leave` was rejected: a surface that fails to mint
and is retried on each relayout would keep the loop spinning. Pinned by
`a_layout_notice_is_reported_wherever_it_rides` (a notice second of three; a
batch without one; a dropped surface's last read; EOF and a stale generation
report nothing), red when the retiring arm drops the notice and when only a
batch's first record is scanned.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

### Frame intent and native titles

`Surface::intent(FrameIntent::Static | Dynamic)` writes the existing compositor
intent control. Static is the server default and allows idle throttling;
Dynamic keeps the frame clock active only while the surface is visible.
Gallery declares Static; animated clients may toggle intent as playback changes.
This does not change presentation fences or buffer ownership.

`Surface::surface_ctl("title ...")` updates the hosting pane's tag, which the
session uses as the native application's header. It must follow successful
surface creation. It does not create a second title store or confer authority
over another pane.

## Pointer shape preference

`Surface::set_cursor(CursorShape)` sends the standard surface ctl command.
The owning connection and live surface generation gate the write. The stored
preference affects only the surface under the pointer; it cannot change another
surface, upload an image, warp the pointer or capture input. Divider tracks have
a compositor-owned resize shape (`docs/HALCYON-INTERACTION.md` section 14).

## Completion-scoped payload borrows (AS-R8)

RingCore::pump calls ring::route_completion with a lazy range accessor. Only a
matching slot/generation completion invokes it, and only for that completion's
positive bounded byte count. The view starts at the slot's EV_REGION offset;
other surface regions may still be written by pending reads. EOF/errors/stale
completions never borrow payload. The old whole-staging mutable slice is gone.

Ordered Channel has independent read/write submissions: completed_read checks
exact read tag and RECORD_BYTES before creating an immutable RX view. A WRITE
completion never references RX while READ is pending. Admission/seat use
completed_read_len to require a matching current READ and valid byte count;
stale/duplicate/write/error CQEs get no payload view. Request copies use direct
mutable ranges, never a whole-allocation reference across another operation.

All raw registrations explicitly acknowledge the unsafe asynchronous contract;
channel field order still closes/joins the ring before dropping backing/fids.
The Exchange rules prevent reusing request bytes before WRITE completion and
retain unresolved operations after enter errors. Event reads remain single-shot.
27 host tests include four new ownership assertions; four source mutations fail
their named tests. This correction adds no wire message or clipboard authority.

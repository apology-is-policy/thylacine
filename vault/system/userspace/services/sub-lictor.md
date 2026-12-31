---
id: sub-lictor
type: sub
title: "Lictor - the trusted graphical seat and normal hardware broker"
parent: moc-userspace
code:
  - tools/interactive/ls-graphical-sak-pointer.exp
  - usr/lictor/src/quiescence.rs
  - usr/caps-probe/Cargo.toml
  - usr/caps-probe/src/main.rs
  - usr/lictor/Cargo.toml
  - usr/lictor/src/backend/device.rs
  - usr/lictor/src/backend/gpu.rs
  - usr/lictor/src/backend/gpu/cursor.rs
  - usr/lictor/src/cursor_queue.rs
  - usr/lictor/src/eventq.rs
  - usr/lictor/src/window.rs
  - usr/lictor/src/backend/import.rs
  - usr/lictor/src/backend/input.rs
  - usr/lictor/src/backend/intake.rs
  - usr/lictor/src/backend/mod.rs
  - usr/lictor/src/backend/screen.rs
  - usr/lictor/src/backend/seat.rs
  - tools/test-lictor-card.py
  - tools/host-tests/lictor-card.rs
  - usr/lictor/src/backend/server.rs
  - usr/lictor/src/endpoint.rs
  - usr/lictor/src/fence.rs
  - usr/lictor/src/framing.rs
  - usr/lictor/src/gpu_api.rs
  - usr/lictor/src/batch.rs
  - usr/lictor/src/choice.rs
  - usr/lictor/src/follow.rs
  - usr/lictor/src/keymap.rs
  - usr/lictor/src/layout.rs
  - usr/lictor/src/lib.rs
  - usr/lictor/src/texture.rs
  - usr/lictor/src/limits.rs
  - usr/lictor/src/main.rs
  - usr/lictor/src/model.rs
  - usr/lictor/src/news.rs
  - usr/lictor/src/notice.rs
  - usr/lictor/src/objects.rs
  - usr/lictor/src/proxy/gpu.rs
  - usr/lictor/src/proxy/hostmem.rs
  - usr/lictor/src/proxy/input.rs
  - usr/lictor/src/proxy/mod.rs
  - usr/lictor/src/proxy/news.rs
  - usr/lictor/src/render.rs
  - usr/lictor/src/typography.rs
  - usr/lictor/src/type_metrics.rs
  - usr/lictor/src/type.bin
  - usr/lictor/src/type2.bin
  - usr/lictor/examples/render-preview.rs
  - tools/bake-lictor.py
  - tools/interactive/ls-graphical-sak.exp
  - tools/interactive/ls-halcyon-keymap.exp
  - tools/interactive/keys_in.py
  - tools/interactive/ls-graphical-keys-overrun.exp
  - tools/interactive/ls-graphical-keys-behind.exp
  - tools/interactive/ls-graphical-keys-deaf.exp
  - tools/interactive/ls-graphical-rest.exp
  - tools/interactive/serve-rest.tcl
  - tools/interactive/ls-graphical-sak-states.exp
  - tools/interactive/ls-graphical-sak-recover.exp
  - tools/interactive/ls-graphical-sak-dead.exp
  - tools/interactive/ls-graphical-sak-chained.exp
  - tools/interactive/ls-graphical-sak-soak.exp
  - tools/interactive/ls-graphical-sak-start.exp
  - tools/interactive/ls-graphical-sak-refused.exp
  - tools/interactive/ls-graphical-sak-unread.exp
  - tools/interactive/ls-graphical-sak-scale.exp
  - usr/lictor/src/gap.rs
  - usr/lictor/src/rest.rs
  - usr/lictor/src/rpc_client.rs
  - usr/lictor/src/skein.rs
  - usr/lictor/src/wire.rs
  - kernel/include/thylacine/seat.h
audit: hard
guarded-by: [inv-i1, inv-i2, inv-i5, inv-i9, inv-i27, inv-i34, inv-i40, inv-i45]
validated-by: [prose]
locks: []
hazards: [haz-driver-panic-dos]
abis: [abi-trusted-seat, abi-native-nonblock]
design: ["docs/BOARD-CARD-LOSS.md", "docs/GRAPHICAL-SAK-OWNERSHIP.md", "docs/GRAPHICAL-SAK-PORTABILITY.md", "docs/HALCYON-TRUSTED-EPISODE.md", "docs/COMPOSITOR-SUPERVISION.md"]
created: 2026-09-18
updated: 2026-12-31
---
## A gone compositor is retired, then the next admitted (2026-12-15; COMPOSITOR-SUPERVISION.md section 4)

The ledger's owner is the compositor incarnation, by its stripes, that first
bound it. Lictor learns of that incarnation's death from the kernel. Once the
owner holds no connection, Lictor compares it with `SEAT_CLIENT`, which it asks in every
pass; the kernel clears the designation at the client's exit and reports only a live one,
so an answer that is not the owner's stripes is its death. The last hang-up can be seen
before that, and then `/dev/seat` wakes the loop at the exit. A designated peer
whose stripes are not the owner's says the same at its accept, since the kernel
designates no other compositor while the owner lives. A connection that closes
while its compositor lives is only a closed connection.

From the death to the successor's first accepted bind is the gap. Each pass of
it runs at seat phase 0 and outside any request, and asks the device for one
thing. `Gap::pass` (`gap.rs`) chooses it from what it finds and reads the outcome.
The device, the screen and the seat are behind the trait `Glass`, so the same code
runs on the host against a scripted device. While a command is outstanding nothing
is asked: a refusal met then is no answer of the device's, and counting it would
give the field up on a device that never answered.

A command that missed its deadline is answered all the same once its chain retires.
`Controlq::settle_stall` checks the chain's fence and keeps the response under the
stall's number (`gpu_api::LateAnswers`, the last four), and `Gpu::late_answer` tells
it once. The gap takes that answer for each of its commands, and the retire for a
detach and a destroy, as if it had come in time, so a device that is late every time
still gets to the end; asked again instead, each command would be late again. A free
that meets a stall is owed instead, and the owed-free pass sends it again: that
costs the retire nothing. The gap drops a late answer from before an episode,
since the episode took the image and scanout 0 for itself.

A resource's create that a stall met is owed a free by lictor itself
(`Device::unreserve`): it may be made yet, and its owner was told it is not. A host
object's retire that a chain stands in the way of is owed too (`Device::take_ring`):
its share goes at once, its ledger entry retires, and what is left, the unmap and the
free with its extent, is an owed free like any other (`Gpu::owe_host3d_ring`), with the
pass's stand-down and the barrier that keeps a context that renders without pause from
holding it off. While a program still maps the object it is parked, and owed when that
program lets go (`ParkedRing::clear`). `warp-prove ring-xproc` witnesses
the debt paid, and paid beside such a context, on a Venus host. The window its offsets come
from is `window.rs`, first fit over the gaps between the places.

When the gap begins, every chain still parked is released unpublished
(`Gpu::release_parked_chains`). All are the dead compositor's, or an earlier one's. The
device never saw them, no one waits for them, and published run by run they would keep
the retire waiting 30 s for each readback among them. Then, in order:

- Scanout 0 is taken off the dead incarnation's frame onto the neutral field, in three
  commands: the trusted screen's background (`render::BG`) is uploaded to the
  screen's image (`Screen::upload_field`), the image is bound (`bind_field`), and the
  display is flushed (`flush_field`), since some show a new scanout only then. The flush
  is a pass of its own because an accepted bind also frees what waited for it
  (`drain_condemned`): a stall there would take a flush sent in the same pass. A
  bind whose answer was lost is asked again, though the display may already name the
  image. After three answered refusals of either, together, scanout 0 is disabled
  instead; if that is refused too, the retire goes no further, because scanout still
  names the frame.
- The pointer the dead compositor left is hidden (`cursor_hide_output`): its
  plane lies over every scanout, and only a compositor's request moves or hides
  it. `Plane::maybe_shown` is set before the command that shows it and cleared by
  a proven hide alone. Its clear pixels go up by the control queue first, so their
  answer can come late like the field's, and then only the lane's two commands are left
  (`cursor_upload_taken`). The plane's image is Lictor's own, so a busy cursor lane
  is passed over and asked when it is idle, and a refused hide is not asked
  again. Neither holds the retire back. A successor's pointer is left alone.
- One step of the retire runs (`Device::retire_step`). The owner's links are
  detached, its resources freed, its contexts destroyed and its host rings
  released, in that order (`gpu_api::retire_order`), each through the request
  the compositor would have sent. So each waits on the chains that can reach its
  object exactly as that request does (`gpu_api::retire_pick`): a step that
  parks is passed over for the next, a free that only what may never end can
  reach is taken as a debt, and a step the device refused is not asked again.
  Pins go only with the device's proven retirement in `reap`; a dead engine
  keeps them all. After 30 s (`RETIRE_MS`) a retire asks only while a chain keeps
  the next compositor out anyway; what it did not get to is set aside.
- When no step is left to ask, `gpu_api::settle` decides. With nothing of the
  owner's left the retire is done. While the device has retirements to finish it
  waits, for as long as something changes and one second more (`SETTLE_MS`; no
  safety rests on it). A host ring that a client's program still maps is parked and
  is waited for by nobody. Then the owner is reset to 0, the fence completions and
  vindications nobody can take now are dropped, and the held peers are admitted.

What is left at that point is set aside (vote M108; `Retire::Done(left)`, said as
"set aside M of the gone compositor's N objects"). The ledger is the list: an entry
stays under the dead compositor's stripes, which the kernel never gives another, so
`Objects::check` answers `WrongOwner` to every later compositor and `reserve` answers
`Busy` for its id. The owed-free pass and the reap of parked rings run under any
owner, so a leftover still ends when what held it does: the free detaches the links
the ledger has for the resource whoever owns them (`Objects::links`, `unlinked`; a
link left behind would keep `retired` from ever releasing the pins). The rest is asked
for again by `Device::retire_leftover`, on the serve pass at phase 0 while no retire is
under way: one step a pass, and a look a second once there is nothing to ask. A look that
falls due while it cannot be taken (an episode, a retire, an engine that takes no command)
keeps the loop at the pace of what is in its way and no faster (`rest::look`). It takes
a context first, whose destroy ends all its links at once, and asks only for what no
chain can reach (`gpu_api::leftover_pick`), so nothing is taken as a debt there. When
an owner's last entry goes it says "all that was set aside of an earlier compositor's
is gone". What the device refused stays refused (`retire_refused`, by owner) and keeps
its id until the machine restarts. So does a context whose chain never ends, and that
chain's fenced slot.

The next compositor is told where to start (`gpu_api::First`, in the reply to its
`Info`): per kind, the start of the widest run of ids no entry has
(`objects::free_run`), or 0 when nothing of that kind is left. The widest run and not
one past the highest, because an id a compositor chose near the end of the range
would leave its successors none. `First::seam` covers the public context ids, taken
from what Lictor keys by one: chains in flight, abandoned or parked, and released
streams (`Gpu::seams_named`). A new context with a left chain's id would be credited
with its late retirement, would have its readbacks parked behind it (`ctx_on_device`)
and, after a released stream, would run nothing at all.

A peer the kernel designates in the first 2 s of the gap (`gap::HOLD_MS`) is held:
accepted, set nonblocking and not served, so its connect's handshake waits. A held
peer that dies is closed; at the retire's end each one is admitted if the kernel
still designates it. Past the 2 s a held or a new peer is refused: `rpc_client::open`
reads the closed connect as a refusal, and the compositor exits `EXIT_REFUSED`, which
the keeper starts again without counting it for up to 30 s ([[sub-warden]]). The hold
is short because of the secure attention key. While a peer is held the kernel names a
living compositor, and that one cannot acknowledge an episode, so the key would fail.
Refusing the held peers at the chord instead would fail it too: the kernel ends an
episode whose designated client dies in it. Lictor's own death ends it as well, so Lictor panics
without a line (`last_words::withhold`, [[sub-libthyla-rs]]): a line would wait for the episode's end. A
retire waits longer only on chains the device may still run. With a dead engine,
or scanout 0 still on the dead compositor's frame, it cannot begin
(`Retire::Stuck`): that is said once, with the count of objects left, no compositor
is admitted, the field stays, and the secure attention key still works.

The field and the trusted screen share the screen's image, so that image may be
displayed outside an episode. `Screen::field` records that, from the field
bind's first command until a later accepted bind queued behind it: a client's
bind (`Device::take_bound`), an episode's restore (`deactivated`), or the
exclusion `paint` now makes before it uploads anything of an episode while the
field may be shown. Nothing of an episode's therefore reaches a scanned image
before the exclusion, as `activate` requires. Meanwhile the screen remakes and
lets go of nothing (`follow` returns at once), which keeps the `unref_own` and
`parks_on_late_bind` arguments: no service resource the display may name is
freed. An episode in the gap returns to a blank output, and the next pass shows
the field again.

The design puts the retire's count in Lictor's stats. The per-reply `Stats`
record is the compositor's wire, so the count is said on the console instead
("retired the gone compositor's N objects"), from the ledger's `count_of`.

Tests: lictor host `what_is_left_of_an_owner_is_its_live_links_contexts_and_resources`,
`an_owner_is_held_until_its_last_retirement_and_link_are_gone`,
`a_retire_runs_in_device_order_and_frees_a_ring_only_by_its_release`,
`a_retire_asks_the_first_step_nothing_stands_in_the_way_of`,
`a_refused_step_is_not_asked_again_and_only_a_free_goes_past_what_may_never_end`,
`a_retire_settles_clean_waits_for_the_device_and_sets_the_rest_aside`,
`what_is_set_aside_keeps_its_id_from_the_next_compositor`,
`the_free_run_is_the_widest_one_and_not_only_what_follows_the_highest_id` and
`a_leftovers_owed_free_is_unlinked_under_a_later_owner`;
each of seven mutants of that logic (a retiring entry listed, a retiring entry
forgotten, a ring freed by a plain unref, contexts before resources, no debt
taken, a refused step asked again, a stuck step before a wait) turns one of
them red. `gap.rs` has sixteen tests of its own, and with
`a_retire_past_its_time_asks_only_beside_a_wait`,
`what_was_set_aside_is_asked_again_once_nothing_can_reach_it` and
`a_late_answer_is_one_commands_and_is_told_once` they turn red under each of sixteen
more mutants: a late answer never taken, taken over an episode, taken as a yes, told
twice or to any stall; the pointer's late pixels not counted, or the answer of another
command counted for its lane; the flush left out, asked once for the whole gap, or asked
again after a refusal; a start held to the end; the retire's time ignored, or ending
it beside a wait; and of what is set aside, a refused step asked again, a free taken as
a debt, and contexts not first. The runtime witness is `ls-gpu-sever`: the pointer hidden, the objects
retired and the successor admitted, while `caps-probe --stranger`, an ordinary
program of the user's, is refused with the old compositor named, with none named and
with the new one named. A stranger that Lictor held for a while before it refused it
would pass there. `ls-graphical-sak-client-death` has the compositor die inside a
trusted episode: the starts tried while the seat is failed are refused with no
compositor named, and the retire and the admission come only after RESTORED.
`ls-gpu-set-aside` (`thylacine.test-set-aside`, read by a test-mode Lictor from the
kernel's command line; no request arms it) has the first retire take the free of the
lowest resource as refused: the object is set aside, the next compositor is told ids
past it and serves a login and a window, and at its own death nothing is set aside.
`tools/warp/warp-set-aside-late.exp` (GL host) is the witness of `First::seam`: a chain
Lictor is made not to see end (`warp-prove late-hold`) is abandoned at 30 s and its
context set aside; the next compositor's first client context lets it end
(`test_hold_orphaned`), and that client must count no fence it did not issue. The old
context is then destroyed, and the ledger says that nothing is left of it.
`tools/warp/warp-ring-late.exp` (a Venus host) has a program map a host ring over the
restart: the ring is set aside, the next compositor comes at once, and the ring is freed
once nothing maps it. The program never lets go; the kernel takes the mapping of a dead
compositor's client 2 s after the death. `retire_leftover` must say that it gave the ring
back, because the next compositor's own bring-up makes a ring and frees the others first.
`ls-gpu-gap-late` (`thylacine.test-gap-late`, read by a test-mode Lictor from the
kernel's command line; no request arms it) has every command of the gap answered past
its deadline: no command's late answer may be taken twice, and the gap must end.
`tools/warp/warp-gap-late.exp` is the same on a GL host, where the retire also detaches
links and destroys contexts. No device witness reaches the release of parked chains when
the gap begins.

## A refused connect is named (2026-12-15; COMPOSITOR-SUPERVISION.md section 3)

Lictor refuses a peer by closing it at its accept. For a client that is the
connect's 9P handshake reading end of file, which the open answers `EIO` (devsrv
leaves no errno of its own); a broker that is gone leaves no `/srv/lictor` to
walk. `rpc_client::open` therefore answers a root open that failed `EIO` with
`Error::Refused` and any other failure with `Error::Hardware`, so a compositor
the seat could not designate exits `EXIT_REFUSED` from its probe and the
warden's keeper retries it without counting a crash ([[sub-warden]]). The wire
encoding of `libdriver::Error` gives `Refused` code 11, both ways; the broker
never sends it.

## Clipboard cancellation progress boundary

Trusted input now additionally requires `quiescence::Gate`'s exact-generation
aggregate acknowledgement from the designated compositor's fresh kernel PID
and stripes. Typed opcode 66 is SeatQuiesced; 65 remains Cursor. SeatState and
SeatQuiesced progress even while ordinary GPU requests are parked. A wrong
phase/generation cannot authorize the episode; hardware retirement and released
physical keys must also pass. Missing cancellation reaches the existing bounded
failure/restoration path. With no compositor alive nobody could acknowledge, so
`Gate::absent` counts the cancellation as done when the kernel names no living
compositor (`SEAT_CLIENT`, asked after the generation was observed) and Lictor holds
no connection, served or held (vote M109). It cannot be overtaken: the kernel
designates a compositor only while the seat is normal. A refused or failed
`SEAT_CLIENT` is no word, and a living compositor that is silent still fails the
episode (`ls-graphical-sak-no-compositor`; the host test
`an_absent_compositor_is_the_kernels_word_with_nothing_connected`). No clipboard payload, new kernel role or syscall enters
Lictor. Native healthy/stalled physical F10 probes and graphical regressions
are pinned in HALCYON-INTERACTION-STATUS; no Pi/minimum-mode qualification is
claimed. The test-mode parked-RPC marker is emitted only in QUIESCING, before
the serve thread, the only one that calls the seat endpoint, can ACK into EXCLUSIVE.

## October 1 production-debt recheck

The stable Main/Aux tree retains the open defaults/geometry/lifecycle items
listed below: test features enabled by default, 800x720 minimum, a 10 ms broker
poll interval (gone since 2026-12-25, see Rest) and no supervision/reap after
successful compositor readiness. Tapestry's idle throttle and GPU resource
reaping do not close the latter two findings. Pi 400/500 qualification remains
open. The solid backdrop is the operator-selected presentation; blur is not an
outstanding implementation requirement.


## Walk answers (2026-11-03)

The broker's Twalk answers a miss on its first name with `Rlerror(ENOENT)` and on a later
name with a short Rwalk, neither binding newfid, where it used to treat every miss as a bad
request and drop the connection. A dead ring is a miss. The kernel now reports what a
server says about a walk (ERRORS.md ER-2), and its only client, `proxy/gpu.rs`, treats
every failure alike. `..` from the root is the root.

## Display events, and a trusted screen for any host size (2026-11-11)

Written by aux while this dossier's keeper was away; `docs/handoffs/050` is the
note left for her.

**The device's events are taken.** virtio-gpu sets bit 0 of `events_read`
(device configuration, offset 0) and raises its configuration interrupt when
the host's preferred size or its EDID changes: a window resized, or moved to a
display of another scale. `Controlq::take_events` reads the register. If it is
not zero it writes the same bits to `events_clear` (offset 4), and if the
display bit was among them it adds one to `display_events`, a wrapping `u32`.
`service_completions` calls it when a configuration change may have happened.
On the interrupt line that is when the ISR byte, which it reads to drop the
line, has bit 1. On MSI-X the configuration interrupt has the queues' one
vector (`PciIrq::for_virtio`), nothing tells the two apart, and the register is
read once for each interrupt ticket. At start, pending events are taken and
the count is set to zero just before the first `GET_DISPLAY_INFO`: that
question asks for the state those events announced.

No event is lost. A ticket's vector is masked from its delivery until
`complete`, so the device pends a message raised in between and delivers it at
the unmask as a new ticket; on the line, `complete` finds it asserted and
replays the ticket. An event raised between the read and the clear is cleared
without being counted. It is covered by the count that call makes, because
whoever follows the count asks the device after seeing it.

**The count rides every reply.** `Stats.display_events` sits between
`condemned_lost` and `engine`. `Stats` is decoded in one place, the client in
`rpc_client.rs` that every user of the broker links, so the layout changed for
all of them at once.
The proxy's `Gpu::display_events` reads the count from the last reply its
client had, of any kind. It is not one of the proxy's own fields, because a
`query` does not refresh those and the count would then miss a reply.
[[sub-tapestryd]] asks the broker something on every pass, so it learns of an
event within a pass and needs no wake of its own. What it does then is in its
section "The display follows its host".

**An EDID that is not answered.** `query_edid` answered `Ok(None)` for every
way GET_EDID could fail. It now tells two apart. The device answered with
something other than an EDID, or with a block that is not one: `Ok(None)`,
there is no EDID, and a caller's scale is 100. Or the command was not
answered, because the engine takes no commands or its deadline passed: an
error. It reads which from `submit_and_wait` itself, which gives the device's
response type or nothing. Lictor's own start reads an error as no EDID, as
before. The caller that needs the difference is the compositor when it follows
a display event: a stall at that step must not set the scale to 100
([[sub-tapestryd]]; audit round 2 of that section).

**What the device scans, as the proxy knows it.** A scanout command whose
deadline passes may still be executed, and the broker parks its resource for
that reason (`condemn_if_stalled`). The proxy keeps the other half of the same
fact for its client: `Gpu::scanout_unsettled`, and beside it `Gpu::scanout_off_owed`, that a
command to turn the display off was not accepted and no scanout command has been since. Each of the three scanout
commands (`set_scanout`, `set_scanout_blob`, `set_scanout_blob_then_flush`)
is read against its own request: every reply carries
the broker's stall count as the request began (`Stats::stalls_begun`) beside
the count at its end, and `gpu_api::scanout_unsettled_after` decides (round R4
F4). Accepted, it clears the flag: the device
takes its commands in order, so an accepted scanout command is the last word.
Not accepted, with the count moved inside its request, it sets the flag. Not
accepted otherwise, it leaves the flag as it was: the device answered with a
refusal, or the command was refused before it was sent, or it was sent and the
engine died under it (a corrupt ring, a fence that does not match, the 30 s
bound, an interrupt that failed), which moves no count and from which no
engine returns, so nothing is asked of the flag again. For the probe, accepted
means the device answered OK. A stall the broker met between two of this
client's requests (its owed-free pass's, its own screen's, a test lever's)
staged none of the command, and moves neither count of its reply. Until round
R4 the proxy read the command against the last reply it had, so such a stall
read as the command's own: "not known", which cost the compositor a bind and
what follows one (composed, a repaint, a whole-buffer push and a CONFIGURE to
every client; direct, a CONFIGURE and the bind of the client's present). A
client whose
connection to the broker failed adopts no reply, and its flag stays as it was;
it has no broker to ask anything of. The flag was added after audit round 3 of
the display section, where a compositor-side flag set by hand at each bind had
missed one ([[sub-tapestryd]], "What the device is known to scan").

The broker could instead settle the scanout itself when a stall ends, by
binding again what it last accepted; a client would then need to know only
that a stall happened, to push its content again. That is a change to the
stall design (`docs/GPU-DESIGN.md` 4.5.15) and is not made.

**The trusted screen's size.** `render::fits` is the one test of a size the
trusted scene can be drawn at: 800x720 at least and 4096x2160 pixels at most.
`render()` asks it, and so does `render::geometry_for` (the next section; it
was `Screen::size_for`), which gives the host's size if it fits, else that size
over or times a whole number up to 4, the first that fits ([[sub-libhalcyon]]'s
`display::fit_mode`), else 1024x768; a side is also at most 8192
(`MAX_DISPLAY_DIM`). So Lictor starts for any host: 640x400
gives a screen of 1280x800, 5120x2880 one of 2560x1440. Nothing in the device
scales a screen that is not the host's size: QEMU makes the console's surface
the size of the scanout, and whatever shows it (a window, a VNC viewer, the
Mac app) decides how. The factor is whole so that a frontend scaling by whole
pixels shows the screen sharp, and it is the first that fits, chosen at
Lictor's start and again when its display changes. Before this a host
outside the limits failed `Screen::new`, and with it the probe of the driver
that is also the keyboard and the pointer. The screen says so when its size is
not the host's or its scale is not one:
`lictor: trusted screen WxH at Kx for a display of WxH`.
`tools/interactive/ls-graphical-sak-scale.exp` reads that line, word for word.

**What it did not do, and now does.** When this section was written the
trusted screen was made once and kept the size of the boot whatever the host's
window did afterwards (`docs/handoffs/050`). It follows its display since
2026-11-12: "The trusted screen follows its display", below.

**Tests.** Host: `render::tests::the_sizes_it_fits_are_its_layouts_floor_to_its_rasters_pixels`
(each limit at and past its edge, a pixel count that does not wrap, `render()`
refusing a raster of exactly an unfit size), and the `Stats` record's layout
with the count in it. Guest: `tools/interactive/ls-display-follow.exp`
([[sub-tapestryd]]) takes events through this path. The branch for the
interrupt line is in no gate.

## The trusted screen at its display's scale (2026-11-12)

Written by aux while this dossier's keeper was away; `docs/handoffs/051` is the
note left for her. The decisions are in `docs/GRAPHICAL-SAK-OWNERSHIP.md`, "The
trusted screen's scale".

**One layout, drawn at one or at two.** `render.rs` lays the screen out in
layout pixels: the 48 px rail, the 660 px panel and every position in `draw`
are in them, and nothing in the layout knows the scale. `Canvas` holds the
raster in device pixels and `k`, the device pixels to a layout pixel. `rect`,
`outline`, `text` and `fasces` take layout pixels and multiply; only `fill`
takes device pixels. A rule or a border is `k` device pixels thick. A device
row or column left over at the far edge of a raster with an odd side is the
background's, and the rail is drawn one layout pixel wider than the screen so
that it reaches the last column.

**The type is baked at each scale.** `tools/bake-lictor.py` rasterises every
face once for each scale (`SCALES = (1, 2)`) into `type.bin` (328151 bytes, the
same bytes as before) and `type2.bin` (1310276 bytes). `type_metrics.rs`
carries each set's hash as the baker wrote it (FNV-1a) and a host test
recomputes it, so a set that is not the one its metrics were baked with fails:
a glyph changed in the file, or a set left uncommitted after a bake
(`.gitignore` exempts both from its `*.bin`). The set at two has the
box, the baseline, the bearing room and the advance of the set at one, times
two; only the outline is drawn finer. `typography::glyph(font, k, ch)` gives
the advance and the box in layout pixels and a mask `k` times as wide and as
high, and `width` measures with the advances, which are the same in both sets.
So a word wraps at the same place and a line is on the same row at either
scale, and the layout's host tests (every capability set a grant can hold by nine states
at 800x720) hold for both without being run twice. Nothing is resampled at run
time: `text` reads the mask of the raster's own scale, a mask pixel for a
device pixel. The emblem's two diagonals are the only other thing finer than a
layout pixel: they step once a device row. (The layout's own test draws both as
they are at one, each pixel doubled. Its switch, `coarse` on `Canvas` and on
`draw`, is compiled for tests only; no build of the service has it.)

**Which scale.** `render::scale_at(w, h, pct)` is the nearest whole scale to
`pct` percent, so two from 150, taken only if the screen fits at it (`fits_at`:
`w / k >= 800` and `h / k >= 720`), else one. A 1280x800 screen on a display at
200% is drawn at one, because its layout would not fit at two. `pct` is the
display's scale as the session reads it, by the session's rule
([[sub-libhalcyon]]'s `scale`): the platform's `thylacine.scale` first, which
`backend/screen.rs` `declared_scale` reads from `/hw/chosen/bootargs` at
Lictor's start as the compositor does at its own, then the millimetres of the
EDID, which Lictor reads at its start (`Gpu::edid_mm`) and again each time it
follows its display, else 100. From millimetres
the percent is the session's reading, the pixels to the inch in quarters of the
reference rounded half up, so a display at 1.375 of the reference (132 to the
inch) reads as 150 and is drawn at two: on that path two begins at 137.5
percent. An EDID whose size is 16:9 or 16:10 written where the size goes
says nothing ([[sub-libhalcyon]]'s `parse_edid_mm`: six pairs, and no other
ratio), so such a display is at one unless the platform declares.
`libhalcyon::display::own_pct` carries that to the screen's own pixels: a
screen made at half its display's size is at half its display's scale, and the
frontend that shows it makes up the rest. `render::geometry_for(host, declared,
mm, side, fallback)` is the size and the scale together, a pure function;
`Screen::new` asks it and keeps both, and `paint` hands the scale to `render`.
It is compiled for the backend and for tests, so libhalcyon is a dev-dependency
of the crate as well as the backend's optional one. Nothing a client says is
asked: not the compositor's scale, not a session's setting, not a surface's.

**What it does not do.** A scale between one and two is drawn at the nearer whole
one: at 125% the screen is four fifths of the session's size, at 150% a third
larger than it. There is no scale of three. `declared_scale` says nothing when
the command line is too long or the value is not a scale; the compositor reads
the same line by the same rule and does say.

**Tests.** Host, `render::tests`: `a_scale_is_one_the_screen_still_fits_at`
(the rule and its edges), `at_two_it_is_the_same_screen_drawn_finer` (five
screens: drawn at two with the type and the emblem as coarse as at one, every
pixel of the screen at one is exactly four of its own; drawn at two in full, a
layout pixel's mean is within 48 of 255 of the screen at one where there is
type (measured 46 to 48; a set a device pixel out is about 100) and within 137
in the emblem's rectangle, which the test finds as `draw` does; and neither is
what it is at one, doubled),
`type_at_two_lands_where_type_at_one_does` (each glyph of each face alone: over
a face the ink's middle is within a twentieth of a layout pixel and its amount
within 2%), `a_pixel_left_over_at_the_far_edges_is_drawn`,
`type_past_the_rasters_edge_is_cut_off`,
`a_scale_it_does_not_have_paints_nothing`, and
`a_displays_screen_is_a_size_it_fits_at_the_scale_of_its_own_pixels`
(`geometry_for`: a display it fits, one too small, one with too many pixels, an
8K one whose half the session's rule still reads as 150, the cap on a side,
the fallback, and that every answer is one `render` takes). `typography::tests`:
`the_sets_hold_every_glyph_and_nothing_else` (the lengths, and each set's
hash) and
`a_glyph_at_two_is_the_glyph_at_one_drawn_finer` (the same advance and box;
over a face the ink's middle within three hundredths of a layout pixel).
[[sub-libhalcyon]] has `own_pct`'s. Not pixel for pixel between the two sets:
the set at one is sampled four times a pixel each way, so a thin stem's middle
is up to 0.44 of a pixel from the finer set's; the faces' means are the test.
`backend/screen.rs` is in no host build, so what it does is a guest's to show.
`tools/interactive/ls-graphical-sak-scale.exp` is the test of `declared_scale`,
of the display's size and the declaration reaching `geometry_for`, and of
`paint` handing the scale to `render`: a 2560x1600 display declared at 200, the
line Lictor says of its screen, and the rail's rule read off a dump of the
screen (device rows 94 and 95 at two; row 47 at one; the dump must hold the
whole of each rect read). It does not show the other three values
`Screen::new` hands over: the EDID's millimetres, which a declaration
outranks, the largest side, and the fallback. A wrong one of those passes it. The fallback's size is checked where it is compiled
(`const _` in `screen.rs`). The baker itself is checked by baking again and
finding nothing changed, which needs fontTools and is no gate's step.

## The trusted screen follows its display (2026-11-12)

Written by aux while this dossier's keeper was away; `docs/handoffs/052` is the
note left for her. The rules and the three decisions are in
`docs/GRAPHICAL-SAK-OWNERSHIP.md`, "The trusted screen follows its display".

**When.** `main.rs`'s pass calls `Screen::follow` after `Seat::step`, and only
when the seat's phase is 0: no trusted episode is up, beginning, or owed its
restoration. `follow` also returns at once while the screen is up (`active`).
It has its own `libhalcyon::display::Follow` ([[sub-libhalcyon]]), the one the
compositor uses, over the driver's own count of display events
(`Gpu::display_events`): the count must have moved and then stood for the
quiet time. A stalled engine puts the asking off, and a dead one ends it.
Nothing here is on the way into secure attention: `paint` and `activate` use
the image `follow` left, which is always a whole one.

**What is asked.** `refit` sends GET_DISPLAY_INFO and GET_EDID, the two
commands `Gpu::probe` sends, and hands their answers and the declaration read
at start to `render::refit`. That is `geometry_for` put beside the screen that
stands, and it answers one of three things (`render::Refit`). `Stands`:
nothing is done and nothing said. `Scale(k)`: the same size at another scale,
so `scale` is set and the next `paint` draws at it. `Size(size, k)`: a new
image, made by `remake`. A device that shows no display (`Ok(None)`) gives
nothing to follow to. A command that was not answered is a failure and is not
read as "no EDID".

**A new image.** `remake` makes the new image beside the one that stands and
swaps only when the device has answered for it whole:

1. The workspace (`Raster`) is replaced by a larger one if the new size needs
   more. The old one is erased and unmapped by its `Drop`, after the new one
   is had.
2. `back(bytes)` adds backing until there is enough. The backing is whole
   1 MiB chunks, chunk `i` mapped at `BASE` plus `i` MiB, so the image is one
   run of memory at any size. A chunk is zeroed when it is mapped and is not
   given back. `MOST` (34) is the chunks of the largest screen and `END` the
   address past them: `back` refuses more, and `backend/gpu/cursor.rs` asserts
   at compile time that its own window begins at or after `END`.
3. The image is in one of two reserved resources (`objects::TRUSTED_IMAGES`;
   `image` says which). The other, the spare, is created at the new size and
   the first chunks of the backing are attached to it. Both resources then
   name the same private memory. Only the image is transferred to, and only
   the image is put on the scanout.
4. When both commands were answered, `image`, `width`, `height`, `scale` and
   `pixels` change together, and the resource that was the image is detached
   and unreferenced.

**A spare whose state is not known.** `spare_owed` is set before the spare's
first command, and only `release_spare` clears it. That detaches and
unreferences the reserved resource that is not the image, and clears the flag
when both commands were answered: the engine live afterwards and no stall
across them (`Gpu::stalls` unchanged). A refusal is an answer: the device has
no such resource, which is what is wanted. It is called in four places. A
making ends with it, for the image that was. The next making begins with it
while the flag is set, and gives up if it is not answered. `follow` calls
it after any asking that succeeded with the flag still set, so that an image
the device kept is not its memory until the display next changes (round R1
F5). Not answered there, `follow` says
`lictor: trusted screen WxH at Kx: the image before it was not let go of`,
with `, to be tried again` while `Follow::retry` has tries left. Those tries
are counted from the making that left the image (`Follow::renew`, called when
the pass made a new image and kept its old one), not from the making's own: a
making that succeeded on its last asking used to leave the release none
(round R2 F2). And `follow` calls it once more when a following is given up
on with the flag set and the engine live, after its `stays` line, because no
making is to come that would. What is still owed after that stays owed until
the display next changes. It is not asked for without end: an asking the
device does not answer is a stall, and a stall holds every client's commands.

The unreference is `Gpu::unref_own`, not `Gpu::resource_unref`. That one
answers Ok for a release it has put off (`condemn`: a resource the display may
still name, or any resource while its list has overflowed), which would clear
the flag over a resource the device still holds. The display names no trusted
resource while the seat is normal: every return to it from a trusted bind is an
accepted restore bind queued behind that bind (the device takes its commands in
order), or a dead engine. Main's restore binds without draining the list
(`set_scanout_restore`), so a late trusted bind parks nothing
(`objects::parks_on_late_bind`, round R4 F2): parked, the id would only hold a
client's slot and its count (`CondemnedCount`, which tapestryd's presentable
self-test reads) until the next drain. So `unref_own` always sends the command.
It is no client's command:
it moves neither the command ticks a reply carries (`cmd_seq`,
`last_unref_seq`, which [[sub-tapestryd]]'s presentable self-test orders by;
round R1 F3) nor the journal of retirements clients wait for.

**The stall lever is a client's.** `test_stall_next` arms a shot for the next
synchronous command, and `follow` runs before the pass serves its
connections. It takes an armed shot off the lever while its own commands go
and puts it back after (`test_stall_set_aside`, `test_stall_put_back`; test
builds only), so the shot rides the command its client armed it for (round R1
F2). The seat's commands on entry and the cursor plane's are not set aside.

**A failure** leaves `image`, the size and the scale as they were, so the
screen secure attention enters is the one that stood. `follow` says
`lictor: trusted screen stays WxH at Kx: <why>`, and `, to be tried again`
while `Follow::retry` has tries left (six, at the waits the compositor's
following uses). The next display event asks again in any case. A success
says the line the start says:
`lictor: trusted screen WxH at Kx for a display of WxH`.

**The reserved IDs.** `objects.rs` holds all three: `TRUSTED_IMAGES`
(`TRUSTED_ID_START` plus 1 and plus 3) and `TRUSTED_CURSOR` (plus 2, the
normal cursor's plane, as before), with a compile-time check that they
differ. The first version of this code (f282857b0, never run) took plus 2 for
the second image. The first making would have been refused, and the try after
it would have released the cursor's resource and made the trusted image under
the cursor's ID. It was found by reading, before any guest ran it.

**What it does not do.** It does not follow while a trusted episode is up: a
display that changes then is followed when the seat is normal again, and until
the episode ends the screen is shown as the frontend shows a scanout of
another size. Memory grown for a large display is kept for the rest of the
boot. The backing handed to the device is whole chunks, so up to 1 MiB longer
than the image. The commands block the service's pass as a client's do: a
display that changes delays other work by eight commands at most.

**Tests.** Host:
`render::tests::a_display_that_changed_asks_for_the_screen_it_would_have_had_from_the_start`
(`refit`: the three answers, and that each is `geometry_for`'s). Guest:
`tools/interactive/ls-graphical-sak-follow.exp`, one boot of the session image
on a 2560x1600 display declared at 200, told new sizes as a VNC viewer's
resize tells them. It reads Lictor's line and a dump of the scanout under
secure attention: 1600x1000 at one (the rule on device row 47); a change to
3456x2160 while that screen is up, after which the picture is read again and
the rule and the background must be where they were; and after the episode
3456x2160 at two (the rule on rows 94 and 95), which needs 29 chunks of
backing where the boot made 16. The picture is what the middle leg can read:
`backend::diagnostic` prints nothing in the exclusive phase, so a line of
Lictor's would not be seen there, and a scanout whose image is let go of
shows QEMU's placeholder at the size it had, so the dump's size would not
change. The leg's first version read only those two, and a Lictor made to
follow while its screen is up passed it. The leg as it is
fails that Lictor in a guest (2026-11-13): no line in the 4 s, a dump still
1600x1000, and the rule's row black across. The dump is taken as it is, with
no wait for a picture, which a scanout with no image nearly lacks.
`tools/interactive/ls-graphical-sak-unmade.exp` is the making that fails, and
it is the device that fails it: one boot of the session image at 1280x800 on a
device given a cap on what its images may take (QEMU's `max_hostmem`), set
between what the session holds and what it holds with the largest trusted
image. The display grows to 2048x1080 and both follow. It then becomes
4096x2160, which leaves the session's mode as it is, and the device answers
the making of the 35.4 MB image "out of memory" seven times: the first, and
six more after waits that double. The scenario reads all 21 lines in their
order (from the second making on, the spare let go of: its detach refused as a
resource the device has not, and its free answered the same, which
`gpu_api::unref_frees` reads as a free done and says nothing of; the making
refused; the screen said to stay
2048x1080 at one, six times to be tried again and the seventh not; then the
spare let go of once more, since no making follows to do it), requires
the 18.9 s of waits, then reads the 2048x1080 picture under secure attention,
waits out 21 s with no eighth making, and has a display of 1280x800 made,
with no release before it, and shown. The cap is a measured number: a session that takes more of the device
moves it, and the scenario says so where a refusal comes out of its place.
In a guest on 2026-11-13 (QEMU 10.0.2, HVF, 12d96aa0d) it is green as it
is, each refusal `resp_type=0x1201` and both dumps pixel for pixel the host
renderer's pictures, and three faults are each red at the check that knows
it: a give-up that keeps its spare (no 27th line); a give-up that lets go of
the standing image (seen only by the picture leg, as a refused transfer and
a seat that fails and recovers); a seventh asking again. As it was at
74c60e75a, with 26 lines, it was green too, and red for no cap, for a
release that names the standing image, and for a screen that takes the new
size before it is made.
Not shown by any test: a release of the spare that is not answered for (a
stall), after which it stays owed and is asked for again; a making the device
accepts and does not back; the lever's shot set aside; memory that cannot be
had; a display that changes during entry or restoration; and the EDID's
millimetres on this path. `backend/screen.rs` is in no host build, and no lever stalls one of
Lictor's own commands.

## Rest (2026-12-25)

Both threads sleep in poll until something happens. NOT YET RUN IN A GUEST: the code compiles for the
guest with and without the test feature, and the parts that build on the host are tested there.

**The input thread** polls the interrupt endpoint of each virtio-input function and a pipe of its own.
It takes the ticket, reads the ISR on a shared line, drains the ring and completes the ticket, in that
order. What a device posts meanwhile raises the source again at COMPLETE, so no report waits for the
next one. An endpoint that fails is dropped (`InputDev::deafen`) and that device's ring is read every
4 ms from then on: the keyboard is the way to the trusted screen, so a failed interrupt must not cost
it. The serve thread says so once (`lost its interrupt`).

**The serve loop** polls its listener, its connections, the input thread's pipe, `/dev/seat` and the
GPU's endpoint. The pump takes the GPU's ticket (`service_completions`), as it did, so a fenced chain
is news as soon as the device says so and not at the next millisecond. A dead engine's endpoint is not
polled, since nothing takes its tickets.

**The timeout** is `rest::Left::sleep_ms`. `Left` has a field for everything a pass can leave that no
poll entry reports, and no default, so a new field has to be filled in where the loop builds it.
Nothing left is -1. An episode, a gap, a parked request, a display event that has not stood, owed
frees, a stalled lane and a declared lever are 10 ms; one step a pass (a retire, a parked chain) is
1 ms; chains on the device are 100 ms, for the bound on one that never retires. Host rings that
programs still map are looked at once a second, because nothing tells when a program lets go of one.

**The answer another caller took.** The kernel counts a change as told once any SEAT_STATUS or
SEAT_CLIENT has answered with it, and `diagnostic` asks for the status before it prints. A phase that
moved between `Seat::step` and a printed line would be told to the line and never reported. So the pass
ends with both questions: SEAT_CLIENT, and `Seat::moved_unseen`, which compares the status with what
`step` adopted and has the loop go round again if they differ. Whatever moves after them is news.

## Purpose

Lictor owns the graphical seat's physical input and display transport. It is
part of the trusted computing base together with the kernel and [[sub-corvus]].
[[sub-tapestryd]], Halcyon, Beacon, application surfaces and ordinary composition
remain outside that boundary. The first backend is virtio GPU/input on QEMU;
Pi 400 and Pi 500 require their own controller and DMA isolation qualification.

## Contract

### Boot authority

[[sub-warden]] starts Lictor and Tapestry as separate sandboxed leaves. Lictor
receives the graphics/input PCI functions and the non-inherited seat-service
role. Tapestry receives only a DMA allowance and the normal seat-client role.
The kernel binds actual process incarnations, never a claimed name or PID alone.
The general prohibition on narrowed hardware drivers spawning children remains.

`SEAT_CLIENT` lets only the bound hardware service obtain the currently designated
compositor's PID and stripes. Each accepted `/srv/lictor` connection compares
both with `SYS_SRV_PEER`'s live kernel snapshot. Other processes cannot acquire
broker authority by opening the service or by holding `CAP_HW_CREATE`.
The normal designation itself confers no trusted endpoint operations.

## Mechanism

### Normal broker

The bounded 9P tree contains `ctl`, `news` and `rings/<resource>`. Control messages carry
strictly increasing connection sequences and bounded, completely decoded typed
requests. Unsupported 9P extensions return ENOSYS so the kernel can negotiate its
normal fallback. Filesystem mode bits permit operations inside an already
authenticated connection; the process-incarnation gate controls admission.

The service resolves normal resource/context IDs through its owner ledger.
Trusted IDs occupy a separate reserved range, and `objects.rs` names each one
in it: two for the trusted screen's image and one for the cursor's plane.
Imported backing names a one-shot
share and logical byte range, never caller-supplied physical addresses.
`SYS_SEAT_IMPORT` claims only a share registered by the accepted connection's
actual peer, pins a weave/GPU-BO and returns kernel-derived scatter segments.
Pins survive ambiguous device completion and deferred retirement. Context links
must be gone and device retirement acknowledged before IDs or backing are freed.

A host object (a ring, or a Vulkan device-memory blob) is mapped by Lictor for its
whole life and by the compositor only while it clears it, through `rings/<id>`
(`proxy/hostmem.rs`; GPU-DESIGN 6.2.1). A Lictor that warden restarted (its second
argument, `RESTARTED_ARG`) uses none of the window and offers no Venus capset, so Vulkan
is off until the machine restarts: the one before it may have left memory mapped, which a
device reset does not take out of QEMU's window, and the next mapping of the same id ends
the VM (vote M118). `ShareHost3dRing` answers with a share of
Lictor's own mapping, for the compositor to pass on in the `Rweft` of the client that
maps the object. The kernel claims a share only for the Proc that made it, and allows
this one relay by name: the seat's compositor may offer what the seat service made
([[sub-kernel-weft]]). `Device::rings` keeps the share beside the mapping. The ring's retire
disarms it first and then reads the reference count: an unclaimed share holds the
object as a mapping does, and none may be claimed once the count is read. One object
may be as large as `limits::CTX_HOSTMEM_MAX`, the compositor's budget for a context.

A retirement (detach or unref of a resource, destroy of a context, detach of a
context's resource, retire or drop of a host ring) runs only once every chain that
can reach its object has really retired (GPU-DESIGN 4.5.15, vote 49). Each pending
request asks `Device::retirement_hold`. For a resource the answer reads every stream
on a context holding it (`Objects::holds`: attached, or a host blob minted under
that context until its destroy completes, so a context given the id later holds
none) and every fenced transfer naming it. For a context, or a detach from
one, it reads that context's chains, transfers included. Each slot's `fslot_reach`
records what its chain can reach and survives abandonment, because an abandoned
chain still can. Device-wide synchronous work holds every retirement, and a dead
engine refuses every one. The cursor queue holds none: its chains touch only a
cursor plane. The hold has three values (`gpu_api::Hold`): `Clear` runs, `Parks`
waits, `Refused` is admitted at once. A park must end: an episode ends, in-flight
chains retire or are abandoned, and a stalled engine revives or dies (below). A
poisoned chain may never end, so what only it holds is `Refused`, and any retirement
parked `PARK_BOUND_MS` (30 s, asserted equal to the fenced abandonment bound) is
admitted whatever the cause. Either way `Device::execute`
refuses it before any ledger change, says so (at the 1st, 2nd, 4th, ... refusal, with
the cause: a non-quiescent engine, or a poisoned chain that can reach the object),
and the compositor degrades instead of blocking on a reply that never comes. A
resource's free (`Device::take_unref`) and a host object's retire (`take_ring`, above)
are the exceptions: on a live engine the free is
taken as a debt, its ledger entry retired and its free owed unsent, and the owed-free
pass below detaches its context links and frees it once no chain can reach it. A free
taken from behind a poisoned chain is still answered as a refusal. A refused free used
to be final, and no client asks again, so the entry and its pins stayed for the boot
while tapestryd's vindication uncharged the context (vote 81 audit r6 F1). A resource
on the display, a dead engine or a debt at its bound is refused as before.

Neither parks (vote M115, 2026-12-22): where `Device::takes` says that the debt can be
recorded, `gpu_api::admit` admits the free under `Parks` too, and the debt barrier
(`OwedReach`) keeps the context's new chains back until it is paid. While they parked,
one program that freed a buffer under its own long job held the compositor's request,
and with it every program's display, for the job's length. The park was also the only
brake on a program that allocates and frees in a loop under one job, so the brake is
now a charge: `Objects::host_room` counts a context's host objects by bytes (up to
`limits::CTX_HOSTMEM_MAX`) and by number (`CTX_HOST_OBJECTS`) from the mint until the
ledger entry is gone, those given back included. The answer is a `Room`: `Later` when the
mint fits once what the context gave back is gone, which the client asks again for by the
clock, and `No` (`TooManyResources`) when it does not. Nothing is made either way. A
context that owes nothing is judged by the compositor's own budget alone. Only a free that
is still to come counts as one: `Gpu::frees_coming` names them (a debt, a ring that waits to be
reaped or for the display, and what was freed since the ledger last heard), and it
is asked only where the answer would be `Later`. An entry whose free was given up stays in
the ledger for the life of the service, and nobody is told to wait for it. Nor for one that a
poisoned chain can reach (`gpu_api::frees_that_come`): its free is not tried while the poison lasts,
which is until the lost chain comes back after all. An entry that the device freed and
whose context links are still owed counts as that debt does.

`Error::Later` has a second source, `gpu_api::create_waits`: a blob create that names a
client's memory object, while a chain of its context is parked. The client's driver sent the
wait for the allocation as such a chain, and the create, a synchronous command, would pass
it. Both answers say that nothing was sent; [[sub-tapestryd]] makes them `E_AGAIN`.

A place in the device's host-visible window is charged to a program as well (S29-702,
2026-12-28). `host_room` forgets an object with its context, and a ring that a program still
maps keeps its extent after that: the kernel's bound on others' memory in one address space
was all that stopped a program from collecting the whole window that way. `CtxCreateVenus`
names the `payer` as `ResourceCreate3d` does, the context's entry keeps it, and
`Objects::reserve_window` (`MintHost3dRing` alone takes an extent) puts it and the page-rounded
size on the object. `Objects::window_room` adds up what the payer has, live or given back, in
any context and under any compositor, and refuses past `limits::window_share`, 192 MiB and of a small
window three quarters, with the same `Room`. A parked ring that the program still maps is no reason to wait
(S29-708): nobody else can let go of it, and Mesa's client would ask for 35 seconds in the thread
that has to unmap it. One that only lictor maps is (`ParkedRing::let_go`), and the request reaps it.
The share is of bytes. Where they lie is `window.rs`'s: one list of places by offset, the lowest that fits, and each place with its
resource and its payer. A program that leaves small places wherever it can spoils 1056 MiB with its 192 in the worst order
found, so the Vulkan runs have a window of 4 GiB; one of 256 MiB is spoilt whole, and there it can leave the others no long run
(S29-711). Two rules were tried and taken back: three quarters of a small window for each program (454ce7334; another's first
places fell into the holes that the first had left, and it was then bound to them), and a part of the large one for each
(830f63148; the size alone does as much).
A program for which the window has no place is told
the same two things (S29-715): `Later` while a place that it gave back itself is on its way
and the request would fit with it (`Window::worth_waiting`, S29-742), and else `TooManyResources`, with
nothing made. It was `Hardware`, which the client reads as an object that may be there. The compositor's own `E_AGAIN` for a context
that retires (`warp_ids::window_comes_back`) knows no extents, so there a program may still wait for a place that will not do.
`warp-prove window` asks a Venus host for the difference that the size makes: with 4 GiB another program has 120 MiB beside eight
scattered places, with 256 MiB it has not. At the share's door the question is another one, `Window::would_fit`:
a ring's place is free at once and its bytes only at the next look, so the place may be back while the ledger still counts it, and
a program was told that it is out of memory then (S29-779). The calls of the two in `device.rs` have no test of their own.
`warp-prove ring-xproc` has the share on a Venus host, asked by the program that has it, beside what it
still maps of a context that is gone (no room) and beside a context that `warp-keep` holds on its way out
(ask again), and by another; the asker of its owed and busy retires is that other program, since the holder's own share
would refuse it whatever the window has free. The
compositor's own contexts have payer 0 and are not refused.

A virgl texture or buffer is charged too, to the program that asked for it (vote M117,
2026-12-22). `ResourceCreate3d` names the `payer`: the peer process of the client's
connection, or 0 for the compositor's own. `texture::host_bytes` computes what the host
keeps from the shape, since the backing a client declares may be one page, and
`Objects::texture_room` refuses a create past `limits::PROGRAM_TEXTURE_MAX` for one
program or `TEXTURE_MAX` for all, with `TooManyResources` and nothing made, or with
`Later` when only what the program itself gave back, and is still to go, is in the way.
`TextureRoom` asks that question alone, with the shape and the payer and nothing to make,
for a client that was told `Later` before. The
compositor's textures count in the whole and are never refused. The charge ends with the
ledger entry. `TextureUse` answers what all have now, and the most that one program and
that all have had. Not counted: what a command stream makes by itself, and a freed
texture that a stream's view still holds, because Lictor reads no stream. A process that a
program starts pays for itself (GPU-DESIGN 4.5.15).

The ledger (`objects.rs`) has `MAX_OBJECTS` places, in two parts. `limits::PROGRAM_OBJECTS`
is the sum of what the compositor admits for its clients: 8 contexts, each with 1024
textures and buffers (`CTX_BUFFERS`) and 336 host objects. `COMPOSITOR_OBJECTS` (2048) is
for the compositor's own, and `Objects::enter` refuses a program's object before it takes
one of those. An object is a program's when it has a payer or was made in a context
(`reserve_texture`, `reserve_in`); a context, a surface's slot and a ring in guest memory
are the compositor's. A refusal for want of a place is `TooManyResources`, as the shares
are; a wrong request is still `BadField`. A host test compares the size with the number of
handles that the kernel allows a system service, since a backing keeps one open
(`handles` in `tools/warp-host.sh` fills four contexts on a device).

Another client's poison reaches nothing of this one's, so it refuses and parks nothing
here (`tools/warp/warp-poison-retire.exp`). Scoping relies on the host resolving a
stream's ids through its context's table (I-45's trusted half).
The pins themselves stay because nothing frees one without a device
completion: a refused detach keeps its backing, and `reap` releases an unref's
pin only once the device journal reports it, which a dead engine never does.
`execute`'s refusal keeps the ledger consistent, never leaving a `retiring`
entry that `reap` could not finish. The bound is phase 0's only: an episode's
own deadlines end its park, and ordinary admission stays closed for the whole
trusted span. Until 2026-10-29 a retirement on a dead engine parked: one
command that missed the synchronous deadline took the display away for the
rest of the boot, measured twice on thyla-pi (a boot-time blit probe, and a
runtime console transfer).

The synchronous deadline is a two-stage latch (GPU-DESIGN 4.5.15, operator
vote 29). A chain that sees 500 ms of stale wakes STALLS the engine:
- the command fails with an unknown outcome;
- its chain stays outstanding and nothing is abandoned;
- every new submission is refused (synchronous ones would reuse the
  outstanding chain's buffers; fenced ones get the retryable `Again`;
  cursor commands too). For a synchronous command the refusal comes before
  it is staged: every builder takes the request region from `Gpu::req`,
  which refuses while a synchronous chain is outstanding, because the device
  reads a chain's request only when it processes the chain and would
  otherwise run the staged bytes as the published command;
- the serve loop stays live, and a retirement parks. What the display missed
  meanwhile the compositor keeps and sends again ([[sub-tapestryd]], What a
  stall keeps from the display).

The completion pump settles a stall (`settle_stall`, decided by the
host-tested `gpu_api::stall_verdict`). A late retirement, drained by the
ordinary path, revives the engine, and the parked retirement then runs. A chain
still outstanding after 30 s latches the engine dead, permanently, and so does one
still outstanding `TAKEOVER_BOUND_MS` (33 s) after a chord whose takeover waits on it
(vote 80, below), whatever the stall's own age; Lictor says which bound fired. The stall
counter tells a caller whether its command stalled, and a stalled bind
condemns its resource, because the display may name it once the device
catches up. Every reply carries the engine state (live, stalled, dead), the
stall count and the count as its request began (`stalls_begun`, sampled by the
serve loop), and the count of restores that ended on a blank output
(`restores_blank`, in the restore paragraph below) in its `Stats`, an error reply included, so a one-request span
reads on its own reply, untouched by a stall met between two requests. The client keeps the last
one (`rpc_client::Client::stats`), and the GPU proxy adopts it on every reply,
so a caller reads a failed step against the state it left. The client itself
latches: a lost transport or a reply that does not decode sets `failed`, and every
later `call` answers `Err(Hardware)` without asking the broker. The GPU proxy reads
it as `Gpu::client_failed`, which tapestryd's serve loop checks at its head
(operator vote M74, 2026-12-10; [[sub-tapestryd]]). tapestryd's test lever
`thylacine.test-gpu-sever` latches it through `Client::test_sever`, which forgets
the descriptor without closing it, so the broker sees no hang-up. The host-tested
`gpu_api::failure_cause` decides what such a failure says: a stall begun inside
the span, or one still standing, leaves some outcome unknown; a dead engine
outranks every stall; otherwise the device answered. tapestryd's composition
health tick takes no verdict from a stall that way ([[sub-tapestryd]]).
Bring-up (`Gpu::probe`, `Screen::new`, before
`Gpu::begin_serving`) waits out the full 30 s instead: there is no loop to
keep live.

The GPU command machinery remains in the trusted service. Its synchronous and
asynchronous commands share one monotone fence sequence. Synchronous responses
must return the requested fence; queue acceptance alone is insufficient for
trusted takeover. Legacy Virgl callbacks bound the sequence to 32 bits; exhaustion
fails closed rather than wrapping or using an incompatible high-bit namespace.

One synchronous command asks for no fence: a blob's unmap (`fence::asked`,
`Controlq::stamp_sync`), and its answer must carry none (`fence::Echo`). QEMU
suspends an unmap until nothing references the mapping, and it never finishes a
suspended command that has a fence (GPU-DESIGN 6.2). Fenced, the bring-up probe's
unmap was not answered, and Lictor did not start on a Venus device. Only
`warp-host.sh venus` boots one; no scenario on the Mac does.

The synchronous deadline reports its own margin. Each new slowest synchronous
command past 50 ms is said. A stall is said when it begins, and so is its end:
a revival, with how long after the deadline the serve loop saw the chain retire
(an upper bound, since the loop looks once a pass), or a death. A chain the
device retires after a death is also said once. Together these tell a late
device from one that never completes.

A test-mode lever reproduces both ends of a stall on demand.
`thylacine.test-latch-dead` on the kernel command line
(`THYLACINE_TEST_LATCH_DEAD=1` to `tools/run-vm.sh`) makes tapestryd arm the
broker with `TestArmLatch` once it serves, and its global ctl says
`test-latch-dead armed` once the broker has taken it. Lictor does not take the
compositor's word for the boot: it reads `/hw/chosen/bootargs` itself, once, at its
start (`backend::bootargs`, read to the file's end; a line that cannot be read or
that fills the 1024-byte buffer reads as none), and `TestArmLatch` is `BadField`
unless the whole word is on that line (`gpu_api::bootarg_declared`,
`TEST_LEVERS_WORD`). `TestArmChained` is refused the same way without
`thylacine.test-latch-chained` (`TEST_CHAINED_WORD`), and `TestArmRestore` without
`thylacine.test-latch-restore` (`TEST_RESTORE_WORD`). tapestryd asks only on a boot
it reads as declared, through the same matcher, so a stock image asks nothing and
prints nothing. A refusal therefore marks a compositor that asked undeclared, or
two readings that disagree: tapestryd says `arm REFUSED by the broker`, and Lictor
says `test lever arming refused: this boot's command line does not declare` and
the word, once per lever for the boot. `Device` then marks each
resource created at 97 by 89. At a retirement of one, it stalls the engine
through a harmless display query whose wait reports its deadline passed,
exactly the state a slow command leaves. The lever has two shots, and each one
forgets the marks made before it:
- on the first shot the chain retires, so the engine revives and the retirement
  completes, said with its pins released;
- on the second shot the chain's retirement is withheld, so the engine dies at
  30 s and the retirement is refused.
A stall of a chosen length is `Request::TestStallFor` (opcode 76): the same withheld
chain, let through after `ms` by the serve loop's `reap`, at most
`TEST_STALL_FOR_MAX_MS`, which is under the 30 s that end an engine, and one at a time.
It stops the display for everyone, so only the boot can allow it
(`thylacine.test-stall-for`, `TEST_STALL_FOR_WORD`); tapestryd passes it on from the warp
ctl's `warp-stall-for MS`, which `warp-prove stall MS` writes. It is what
`tools/interactive/ls-gpu-stall.exp` stands on: a console whose presents are all refused
for 8 s lives, and a border drawn during a stall is on the glass after it.

The compositor aims stall shots of its own (`Request::TestStallShot`, opcode
70). Each makes the next synchronous
command retire, then report its deadline missed (`Gpu::test_stall_next`),
said as `INJECTED stall shot of test-latch-dead`, a token distinct from the
retirement shots' so a scenario waiting on one cannot match the other. The pump
at the end of that same request (`Device::execute`'s trailing reap) revives the
engine, so the reply already reads `Engine::Live` with the stall count moved: a
stall of known length, with no race against the device, carried to the
compositor by the count alone. A shot needs no arming and is bound to the
connection that asked: it rides that connection's next request, whatever it is, and the serve
loop spends it at that request's end if no synchronous command took it
(`Device::test_stall_ride`, `test_stall_settle`; forgotten with the
connection), so neither a seat takeover nor another client can take it.
tapestryd's test-mode `warp-stall-create`, `warp-stall-destroy`,
`warp-stall-free`, `warp-stall-mint` and `warp-stall-release` verbs aim it at a client's
own next device-context create, its own ctx's destroy, the free of the next BO it
destroys, the device create of the next BO it builds, or the detach of the next import it
withdraws, and bound it to thirty-two per boot. Within a request a shot rides exactly the next synchronous
submission (`Controlq::stall_shot_bound`): one refused, unfenced, or ended
before its chain retired spends it and says `stall shot LOST`, rather than
leaving it armed for whoever sends next. So does a command refused at staging
(`Gpu::req`, while the engine takes no commands). A request the broker
refuses by its own checks before any command is staged is no submission, and
leaves the shot for the next one: a scanout command that names a resource
which is not an ordinary one is such a request (`Device::execute`). The
compositor's display half aims only at binds of a screen it has just made or
of a client's slot, which are not refused there.
Bound to a connection's request, a shot cannot be taken by a seat takeover or the
owed-free pass landing between the compositor's aim and its command. A shot that
any synchronous command could take had that hazard (round R4, F1), and the
request for it is gone. tapestryd sends each shot just before its step's first
request: the display's three (`ls-display-stall`, `ls-display-follow-edid`), the
compositor ctx's create, a blit-convention attempt's context create, and a
composition health step's first upload. A takeover needs test-mode, the bootarg and the
operator's chord, and vote 30 recovers the seat. The bootarg is Lictor's own
reading, not the compositor's: the latch and seat shots fire only from
counts `TestArmLatch` sets, the chained shots only from `TestArmChained`'s, and the
restore shot only from `TestArmRestore`'s.
In a guest (2026-11-13, 12d96aa0d, aux-3-mac before it merged main): the lever
scenarios arm on boots that declare the word; a compositor made to ask on a boot
that declares nothing says `test-latch-dead arm REFUSED by the broker`; and with
the refusal taken out of Lictor the same compositor arms, and the first secure
attention fails at an injected stall and recovers with nothing conferred.

The unbind drill is the compositor's alone. `ArmScanoutDisableRefusal` makes
the client's own next display disable (`SetScanout` naming resource 0, which
`Device` sends through `Gpu::set_scanout_client`) report the device's refusal
without the command being issued, so `warp_img_selftest` drives its condemn,
defer and drain chain with a real refusal, and `TakeInjectedRefusal` says
whether the last refusal was the drill's. The drill needs no word on the boot
line, because what it refuses is the caller's own request. The broker's own
binds never read it: the trusted screen's (`Gpu::set_scanout`) and the seat's
restore (`Gpu::set_scanout_restore`). Until 2026-11-13 it was read by every
`Gpu::set_scanout`, which `Device::restore` called to put the display back after
an episode: a compositor that left the presentation at none with the drill
armed failed the restoration, and the seat's failure cancelled the grant the
user had just made, in every image. Round R3 F1 on aux-3-mac and corona's round
24 found it apart, and this is corona's form of the fix. In a guest
(2026-11-13, ce4243c64, aux-3-mac's form, the drill read in `Device`'s
`SetScanout` arm) a compositor made to disable the display and arm the drill on
every pass failed no seat across an episode, and with the drill read in
`restore` again the same compositor failed it: `lictor: seat failed: normal
scanout restoration`.
`CtxAttachResource` links the attachment in the ledger before the device
answers, and a failure that left nothing (`left_nothing`) unlinks it, so the
resource can still retire. `CtxDestroy` retires the context in the ledger before the
device answers, and any failure but a dead engine un-retires it
(`Objects::unretire`): a destroy a stall refused before staging, or one a stall
met, can be sent again. The id stays named either way, and a repeat of a destroy
that ran is harmless, since QEMU's CTX_DESTROY has no error path and
virglrenderer only drops the handle from its table (QEMU v10.0
`virgl_cmd_context_destroy`, virglrenderer 1.1.0 `virgl_context_remove`).
On a virgl device `transfer_then_flush` and the blob bind with its flush are two
commands, each sent after the last one's answer (2026-12-22). They were published as a
pair, and a flush published beside an upload is decoded with a client's jobs still
queued: a display backend that reads the scanout back then waits for them inside QEMU
(GPU-DESIGN 4.5.13). Without virgl they stay a pair. The client's answer to the blob form
is the bind's; the seat's restore waits for the flush too.

A free the device has not acknowledged is owed (`Gpu::unref_or_owe`,
`free_mapped_or_owe`): a stalled `RESOURCE_UNREF`, one refused before staging,
or one the device refused may leave the resource on the device, so its id
stays retiring and its pins held. A taken free (above) is owed unsent
(`Gpu::owe_unsent_free`, never for a resource the display may still scan).
The serve loop repeats owed frees after the seat's step, on a NORMAL seat,
while the engine takes commands and the pass is not standing down (below)
(`Device::pay_owed_frees`), and never inside a request, where a stall it met
would read as that request's. Each waits until
no chain on the device can reach it (`Gpu::owed_free_hold`: `retirement_hold`
less the parked chains; see Parked readbacks, owed frees) and goes whole
(`gpu_api::OwedFree::next`): a `CTX_DETACH_RESOURCE` for each context link
the ledger still records (`Objects::links`; each acknowledged one is dropped
from the ledger, since `Objects::retired` refuses a linked id), the unmap a
mapped blob needs, then the unref. A pass looks at `OWED_FREES_EXAMINED` (16)
owed frees at most for a parked context's turn and as many rotating through
them, and stops at
`OWED_COMMANDS_PER_PASS` (8) commands or `SUBMIT_DEADLINE_MS` spent, so a pass
adds at most about a second before the seat's next look at the chord. An unref
answered "no such resource" reads as gone, a first free's as a repeat's (QEMU
v10.0 `virgl_cmd_resource_unref`; `gpu_api::unref_frees`, host-tested to read
no other answer so). QEMU refuses an existing resource's free only when its
host unmap fails, which clears the mapping, so three answered refusals give a
free up, its id, pins and extent kept; a stall or a death is never an answer
(`gpu_api::Answer`). A mapped HOST3D blob's unmap is owed with its free, and
its extent returns once both are acknowledged (a repeat of an unmap that ran is
answered OK); a create whose unwind left a free owed retires its id when the
free is paid. A free the device ran while the ledger still has a context link of the
resource's is followed by an owed free of the same id (`Device::reap`, once per
retirement: `Retiring::unlinking`): the pass detaches the links and repeats the free,
which the device answers as no such resource, and the id retires. The compositor asks
for a detach once, and one whose own answer missed the deadline would otherwise keep the
entry for as long as that context lived. (A detach behind another command's stall is not
lost: it parks until the engine lives.) Only frees made while serving are owed, so a bring-up probe
keeps its own posture, and a ring teardown at bring-up says its extent is
leaked rather than owed. `Request::FreesOwed` (opcode 71) reports `Frees`:
owed now, then monotone incurred, paid and given up, then `retiring`, the
resources whose retirement has not finished. The readback leg's FREE arm
witnesses a guest-backed free a stall met, its TAKEN arm a taken free, the
hold on its repeat and the link detach, its LINK arm a link that outlived the free, and
its BUSY arm the owed-free barrier; `ring-xproc` witnesses the HOST3D extent; the state
machine's other paths (a create's unwind, the display drain, the give-up) are
host-tested in `gpu_api` and witnessed by no leg. tapestryd aims connection-bound shots
(`TestStallShot`) at the compositor context's create, at one blit-convention attempt,
and at a composition health step once GPU composition runs, and three at binds of the
display's, chosen by the height of the host a display event tells
([[sub-tapestryd]], `ls-display-stall`).
Only the designated compositor reaches the broker, and only the booting
operator sets the token. `tools/interactive/ls-gpu-dead.exp` is the gate for
the retirement shots, `tools/warp-host.sh composed-stall` (the GL host) for
the first three stall shots, and `tools/interactive/ls-display-stall.exp` for
the display's.

### Private card reader and trusted strip (votes 48–50, 2026-12-29)

On the test branch [[sub-warden]] passes Lictor a dedicated reader on
the initial launch and on restart. Validate the argument order and FIFO
before device discovery. Only hang-up alone followed by a zero-byte
result on a one-byte read means loss. Retire the poll slot after the
first event, including a fault. Never consume a byte on readable HUP.
The console helper and a later Lictor can still see the same evidence.

The screen remembers loss across resizes and seat changes. A private
frame gets the fixed words from card-notice in layout rows 48 through
67, with a slice limiting all raster writes. When the current prompt
was already visible, only phase 2 may repaint it from the acknowledged
private model and mask count. This sends no VISIBLE acknowledgement.
A new semantic frame follows its original path and includes the strip.
The GPU stall guard preserves the debt until a successful paint.
A refusal without a stall fails the current generation. The host
test in `tools/test-lictor-card.py` runs the exclusive arm and screen
paint with scripted transfer and flush results, raster markers and a
record of episode calls. It checks deferral, retry, failure and a
superseding prompt. It does not measure real device progress.
Neither the broker's clients nor text from the pipe can supply pixels.
With test-mode alone, a single boot word and no actual card reader can
arm a local empty pipe for the display guest. Close its writer once
after 1 to 300 seconds from READY. The ordinary poll, confirmation and
retirement logic applies. Suppress the test diagnostic as usual in
phase 2 to avoid blocking on the console. Both builds linked on ARM64.
Only the test binary contained the marker and the boot word. The 216
host library tests include the reader and trusted strip. The guest
on c1c3b6564 showed an injected loss on an open prompt at 200 per
cent. The four exclusive repaint tests caught eight planted faults
on the host. A real storage loss with a blocked console and a stalled
upload, and interrupted-read recovery, still need guest evidence.

### News (operator votes 147 and 50)

The compositor asks the broker only when an answer has changed. `news` (path 3,
read-only) answers a Tread whose offset is an interest mask -- SEAT 1, INPUT 2,
GPU 4 and CARD 8. Zero, an unknown bit or a count under 4 is refused. When a class in
it has news, return a u32 LE of the classes. Until then the read parks. One read
parks per connection; Tflush of its tag and Tclunk of its fid drop it.
`Conn::notify` answers at the end of every serve pass, after that pass's requests,
from `news::Facts`: the seat pair, the engine's state and stall count, the
display's event count and the restores that ended blank (`Facts::display`,
operator vote M37, 2026-11-19: the compositor follows the host's display and
rebinds after a blank restore by those two `Stats`, which no idle pass would
otherwise ask), and per
queue (input devices 0..2, fence completions, fence vindications) whether a take
would return something and how many takes it has served. The rule
(`src/news.rs`, host-tested, seven mutants killed) keeps per reader what it was
told: the seat, the engine and the display's counts are news when they differ
from it (the last two as GPU); a queue is news
when it is ready and a take has run since the reader was told while it was
ready, so the take, not the reply, rearms it -- an undrained device is told once
and never spins a reader -- and only a reported queue is marked. Takes are counted
where they execute: InputDrain in its arm, TakeCompletions and TakeVindications
when `Device::execute` returns Ok. No queue is news while the seat is not normal,
only one in a normal seat being reported (`reportable`): the fence takes are parked
then, and a fence retired mid-episode would say when; the input takes are admitted,
but the seat queues nothing while the phase is not 0. It is news after. Each of the original three bits is a function of state an admitted request
already answers at the same point, so news tells the compositor nothing a
request could not, and nothing about input pressed at a trusted screen, which the
seat removes from the queue within the pass (I-27). Counting arrivals instead
would have leaked that timing.

The client half is `proxy::news::Watch`: a connection of its own, a raw thread
parked in `t_pread(news, interest)` that ORs the classes into an atomic and writes
one byte to a nonblocking pipe; the consumer polls the pipe and `take()` empties
it before swapping the bits, so a byte left always stands for bits a later take
finds. Only queryable classes are pending at start and on read failure.
CARD is the one irreversible fact common to everyone. No input can cause
it or be read from it. Only a complete reply can set it, once per interested
connection, in phase zero. A late subscription still gets it. The watcher
publishes a sticky flag before waking the consumer. EINTR might consume
the one reply before receipt, so the sole thread closes and renews the
connection if interested and still uninformed. A failed renewal or other
read failure sets `failed()` and ends the thread.
A pollable (QTPOLL) file was not used: the poll core samples a remote file with
a synchronous round trip on every pass of every poll, which would cost the
compositor one per serve pass. `rpc_client` reads a reply that fits one read in
one (two round trips per call, not three).

In a guest, M37's half is shown by `ls-display-follow`'s last leg ([[sub-tapestryd]]):
it follows a host change with nothing presenting, so the display's count reaches
the compositor only as GPU news. With `Facts::display` left out of the pass-end
facts, it fails at the taking up while the legs before it, which the console's
blinking cursor keeps asking, still pass (2026-11-20, on QEMU 11.1.3).

### Episode

Physical Ctrl-Alt-F10 (with Ctrl-Alt-Delete retained for compatibility)
starts a kernel generation (the kernel scans the chord; [[abi-trusted-seat]]). Normal hardware requests
park while the service waits out the synchronous work and the cursor queue, excludes every advertised
scanout and selects private, non-shareable trusted backing. Held keys and buttons
must be released before Corvus can receive input, and the kernel refuses RESTORED
while its own table shows a key down. Both read the device's reports, and a device
with no room for a report drops it whole and tells nobody, so a release can go
missing behind an input thread that stopped draining. The device cannot be asked
what is down. So the eventq is as deep as QEMU offers and one page holds (`eventq.rs`,
64 against 16 before), and when a drain finds less than a report's worth free, every
key this side holds is released through the normal path, to the kernel and the
compositor alike. That count is taken after the recycle is published, against what
was offered before it: the device moves it, it never goes back, and a drop at any
moment before the read leaves it at least that close, so it can overstate a drop and
never miss one. A key still down loses one press, and reads as released to both gates,
so after an overrun the chord can be physically down when ACK goes out; Delete and F10
have no rune, so nothing reaches Corvus from them. A release that
never came would park the seat on every chord until that key was pressed again. This
recovers the seat, not the keystrokes: a report the device dropped is gone
(`ls-graphical-keys-overrun`, and `ls-graphical-keys-behind` for a real client's
queue). The same release runs where an entry found the input queue full (see
Concurrency). Whatever the devices had placed as the seat returns was pressed at a trusted
screen, and the input thread may not have moved it yet. The seat asks for a sweep
(`intake::ask`), and until one begun after that has been taken (`intake::answered`,
`Seat::tail_until`), what the thread
hands over reaches the kernel and `held`, not the compositor, and the seat says how
much it kept back (`ls-graphical-sak-dead` leg H, whose lever stops the input thread
through the held restore). A paint in phase 2 retries after a
stall and fails the episode on an answer, and in neither case does VISIBLE go out for
it (legs F and G). The takeover line reports how many fenced chains stood on the device
when the takeover reached it and how long it took. Operation 65 admits only
standard normal pointer shapes, scale and position from the authenticated
compositor. Private cursor DMA never enters the normal object ledger. Before
trusted scanout every cursor plane receives a transparent image followed by a
hide, with each queue retirement checked. The transparent replacement also
clears display listeners that ignore visibility updates. A cursor chain that
misses its deadline stalls the lane, exactly as the controlq stalls:
- the queue is not idle, so cursor commands are refused and quiescence waits;
- the completion pump retires the chain late (`cursor_settle`), with the same
  validation an on-time chain gets;
- a malformed entry fails the queue, and a chain outstanding for 30 s abandons it
  until that chain retires.
A controlq step on the plane that stalled (the image upload, the plane's
one-time create and attach) is not the lane's failure, since the controlq's own
stall holds quiescence. A stalled create or attach is taken as done, because
repeating it would collide with what it made. A failed or abandoned cursor queue
prevents trusted acknowledgement, and a failed one retains its backing until GPU
reset. The two queues share the device loop, so a host-synchronous step (an
egl-headless flush, an upload into a busy resource) can delay a cursor chain, which
stalls at its ordinary bound rather than hold the serve loop. A readback no longer
can: it is parked until its work is done (vote 81, below).
Input latency under that load remains a runtime gate.
See `docs/HALCYON-INTERACTION.md` section 14.

Corvus sends bounded semantic frames containing identity, exact capabilities,
term and verdict. Lictor uses baked fonts and colors. Its panels say "Press
Enter to return": Corvus closes them only on Enter or Esc
([[dec-2026-11-05-panels-enter-or-esc]]). Corvus receives key bytes
only after Lictor acknowledges the current frame's actual presentation. The
ordinary compositor receives neither those bytes nor the trusted framebuffer.
The current backend uses the approved neutral backdrop when a completed private
workspace snapshot is unavailable.

END requires restoration and release drainage before normal admission resumes.
Tapestry observes the changed generation, releases previously held keys to their
original owners and schedules a full repaint. Failure leaves authorization closed;
owner death, stale generation, timeout or failed device completion cannot become
a successful graphical grant.

A press of a key that is down already is handed on as a repeat, the value 2
(`keymap::key_value`, which `Seat::deliver` asks with what `held` says, for a keyboard).
`keymap::is_modifier` names the eight keys that `Mods::update` folds in, and a test holds
the two to each other for every code. The compositor asks it where it hands a key out: a
modifier by itself is no sign that somebody uses the program (S29-785).
QEMU's keyboard has no word for a repeat: each one of the host's came as a press. The
kernel takes the text of a press alone, so an Enter that is held gives the trusted screen
one Enter, and does not close the panel that comes after it (`ls-graphical-sak`, and the
kernel's `cons.graphical_seat_gate` for a value 2 that has text); a Backspace held at a
passphrase takes back one letter. The compositor acts on a chord's press alone, so
Super+Shift+Q held closes one tile ([[sub-tapestryd]]; `ls-halcyon-login-close`). A
program has the repeats as such, and a letter that is held types with each (`ls-gfx`).
After an overrun `held` says up for a key that is down, and its next repeat is a press.

A key becomes a letter in one place, `Mods::press`, for the compositor and for the
trusted screen, by the layout in force (`layout.rs`): what the key types alone, with
Shift, with the right Option key and with both. A key that the layout has no line for is
a US one (`keymap::resolve`), with `<` and `>` on the key that an ISO keyboard has beside
its left Shift. The number pad types numbers, with Shift too: nothing here knows a Num
Lock. An accent is kept until the next sign of the same place (`Mods::dead`, `Mods::at`: a
surface for the compositor, a question here), and `release`, a new layout and a chord that no
program sees (`drop_accent`) drop it. `layout::parse` takes no control character, no line for Enter, Escape, Tab,
Backspace or the pad's digits, at most 64 KiB and 1,024 pairs, so no layout can make a key
answer the trusted screen that does not say so on a US keyboard.

Which layout that is, each owner finds itself (`choice.rs`, `follow.rs`; TAPESTRY.md 18.4):
the machine's (the last `thylacine.keymap=` of the kernel's command line), the Mac's or a file
of the boot image. `/srv/mac` is asked only where one of those words is `mac` (`Kept::of_mac`).
Elsewhere no driver holds the name, and tapestryd, netd and every other service that may post
could: its text would type at the trusted screen under a name of its choice. On a Mac the name
is the driver's; between a crash of that and its restart the registry would give it to another
service of the system, as it would any name there. The compositor
sends a choice as a word (`Request::Keymap`; with ` both` when the left Option key is to
type letters too), never a text, so a session's program cannot
have the trusted screen type other letters than the printed ones. The card shows the layout's short
name at the right of the label `Imperium key` while a key is typed (`render`, `keymap`). The
request is ordinary work and waits while an episode is on, but the Mac's own change comes
through: whoever answers the question may just have made it, and types by what they see there.
So it stands in `Seat::next_layout` until a frame that names it has been painted, and only then
do the keys go by it (`layout_is_shown`); with a stalled device both wait. The thread
that waits for the Mac holds no lock while it does, and a Mac that never answers keeps no
key waiting: the layout before it stands. The line is up some seconds after its two readers, so
it is looked for four times a second for two minutes, then every four seconds
(`choice::look_again`), and a text is taken at most ten times a second.

Caps Lock is kept in one place, the seat's `Mods::caps`, which a press of the key turns, at
a trusted screen too. `Mods::press` makes a small letter a capital by it, so that Shift gives
a capital as well (Plan 9's rule, and the Mac's), and leaves a letter with Alt or Super
alone: the lock is no bit of the mask and no part of a shortcut. The capital is the one that
the letter's key has with Shift, where that is one of it (a Turkish i has its own), and
otherwise Unicode's of one character. The micro sign stays as it is: its capital
is a Greek letter that looks like an M. `Mods::release`, which the
seat's return and a loss of events call, lets go of the keys and not of the lock or the layout. The
compositor folds the held keys itself and cannot fold this one, for the press may have been
made at a trusted screen or its event lost. So `batch.rs` puts the lock's state, as the
event EV_LED/LED_CAPSL, before the first key of each batch and again where it changes, and
the compositor takes it from there. A batch takes no EV_LED from a device: a keyboard may
send its lamps back as events, and those are not the lock's word.

The state goes to the keyboard as its lamp. `intake::lamp` leaves it for the input thread,
which owns the devices, and a sweep tells each device that has lamps (`InputDev::lamp`), at
the first sweep too: a lamp that the last Lictor lit goes out. Once Caps Lock's has been told
Num Lock's is lit, and stays so, for the number pad always types numbers. The statusq has one
descriptor in use, in the eventq's page. The next state waits until the device has read the
last, and the thread then sweeps on its clock, after 4 ms and each time twice as long, up to
about a second. A device without that queue types as before.
Whoever has a lock of their own outside goes by the lamp: the Mac's app presses the key when
the two differ, and knows by Num Lock's that this system says so at all ([[sub-macrunner-app]]).

A failed seat is recoverable. The kernel has already cancelled the grant and
scrubbed the key queue, so Lictor shows the failure notice for 1.5 s, waits
for every key to come up, restores scanout 0 as the ordinary return does
(`Device::restore`, below: the last normal presentation bound again, or the
output blank when the device refuses it) and reports RESTORED; the kernel
returns the seat to normal and releases nothing. A dead engine restores nothing,
so the seat returns without its display and its input withheld. Normal
broker requests park through a failure exactly as through an episode, so the
compositor never sees an error for a display that is about to return.
Restoration is owed from the moment a takeover begins (`Seat.displaced`, set
before `exclude_all_outputs`), not only once it completes: a takeover that
fails part-way may already have disabled outputs or bound the trusted image.
`Device::restore` needs only an engine that takes a synchronous command
(`Gpu::takes_commands`: alive, no stall standing, no synchronous chain
outstanding), so neither a cursor queue poisoned on a live engine
nor a client's poisoned chain costs the display. Takeover itself asks that and an
idle cursor queue (`Gpu::takeover_clear`, vote 50): a fenced chain, in flight or
poisoned, cannot reach the trusted image, whose id `Objects::valid_id` refuses on
every named route and which is never attached to a context, so a client's poison
does not deny the SAK. Its backlog can: the paint is fenced, so it retires behind
what the host has queued. A takeover that meets a stall starts over when the engine
revives (`Gpu::stall_pending`), under the kernel's five-second deadline, and says so; a
device's answer fails it at once. While the engine is alive and the device holds the
takeover up (`Gpu::takeover_waiting`: the cursor lane stalled behind its chain, or, with
the lane idle, the control queue stalled behind a chain or with a command not yet
retired), the takeover renews that deadline at once when first seen and then at most
once a second (`gpu_api::renew_due`; `SEAT_RENEW`, up to 35 s from the chord: vote 71), so a backlog delays the SAK rather than failing
it. One chain that runs for seconds retires nothing and is renewed all the same; one
that never retires kills the engine at `FENCE_ABANDON_MS`, inside the 35 s. A cursor
chain waits on the host loop whatever holds it, so the lane's stall renews too
(vote 79); its abandonment at the same bound ends the wait and the kernel's deadline
fails the chord, and the lane comes back on the late retirement. An abandoned or failed
lane holds the takeover past anything the control queue does, so it renews nothing, and
Lictor says once per chord that the lane holds it. The two waits can run in series (the
paint and the activation each wait for an idle lane), each bounded 30 s from its own
stall, so the second could still stand at the kernel's limit with the engine alive and
nothing on the glass. Every wait is therefore bounded from the chord too (vote 80,
[[dec-2026-11-09-takeover-bound-from-chord]]): the seat stamps a generation's first
sight in QUIESCING, which is the reply to the key that made the chord, and hands that
instant to the device only across the phase-1 reap, the one pump after a STATUS that read
the takeover still waiting (`Gpu::bound_takeover` set before it and cleared after it, round
5; round 4 had cleared it at the end of each step). Every other pump runs without it: the
kernel fails an expired chord lazily, at a call, and a later pump could otherwise kill a
stall only the restore waits on (round 4 F1). At `TAKEOVER_BOUND_MS` from it a control stall
still standing kills the engine (`settle_stall`) and a cursor stall abandons the lane
(`cursor_settle`), both through `gpu_api::stall_verdict`, whose host test reads
`SEAT_QUIESCE_LIMIT_NS` out of `seat.h` and asserts the bound plus one renewal interval
falls inside it (and that a renewal a pass late still lands inside `SEAT_QUIESCE_NS`).
No renewal follows either end, so the kernel's limit fails the chord by 35 s unless an
abandoned chain retires first and the takeover goes through: every chord ends in the
trusted screen, a dead engine, or a logged failure. The cost falls on a takeover still
waiting at 33 s: a second wait in series dies younger than 30 s, and a takeover's own
command stalling after 33 s dies at the next seat step's reap if the chord is still live,
otherwise the restore waits on it. The phase term of `waiting_chord` is redundant (the
reap it bounds is phase 1's); the activation term keeps a stall in phase 1 after
activation clear, which no witness constructs (it needs the chord held past 33 s after
the trusted screen is up). Witnesses:
`ls-graphical-sak-dead` leg 1 (a stall withheld 8 s, no retirement in between), leg C
(a cursor chain held 8 s: the takeover completes), leg X (one held past the abandonment:
no renewal follows it, Lictor names the lane, the chord fails, then the lane revives),
`ls-graphical-sak-chained` (its own lever, `Request::TestArmChained`: a control stall
held 8 s and then a cursor stall held past every bound, which the takeover's bound
abandons before the kernel closes the seat, after which, at 34 s, a control stall is
withheld and the seat failed behind it, and that stall must survive to its release and
the restore; then a cursor stall held 8 s and a control stall withheld for good, which
the bound kills, last because the engine stays dead) and
`ls-graphical-sak-backlog` (a client's deep queue, on a virgl device). Every lever raises
its hold within milliseconds of the chord, so renewal at first sight rests on
`gpu_api`'s host test alone, which fails on the old rule of arming first. A frame paint that meets a stall stays owed and the
next pass paints it again. Once serving, no synchronous command waits past
`SUBMIT_DEADLINE_MS`, a client's readback ahead of it or not (operator vote 72): one
transfer cannot stop this loop for as long as its client queued; the command stalls
the engine, which revives when the chain retires, and what a client sent meanwhile is
refused. A serving `cursor_command` stalls the same way. A chain past
`FENCE_ABANDON_MS` is abandoned rather than poisoned: a well-formed late retirement
frees the lane (`cursor_queue::Queue::abandon`). A restore says one of four things (`Device::restore`, `Restored`,
`Unrestored`). `Rebound`: the compositor's last frame is bound again. `Blank`:
scanout 0 is disabled, because the compositor had bound nothing or because its
frame could not be bound again -- the ledger no longer holds the resource, or
the device answered the bind, or an image frame's flush, with an error (a blob
frame's bind and flush go as one chain, and a flush error there is only logged,
so that frame counts as rebound). Such a frame is given
up (`presentation` becomes `None`; lictor says `the compositor's frame
(resource N) was refused at the restore`), so a client that spoils its own
frame, by detaching its backing on a device that wants one, loses the picture
until it binds a frame again and costs the episode nothing. The compositor is
told (audit R4-F3; operator vote 2026-11-13, [[dec-2026-11-13-mac-interop]]): every
restore that ends `Blank`, a frame given up or none presented, moves
`Stats::restores_blank`, a wrapping count that every reply carries. The GPU proxy
adopts it on every reply; when it moved, `gpu_api::scanout_unsettled_by_restore`
(host-tested) marks the scanout unknown, and `Gpu::restore_blanked` names the cause
until a scanout command is accepted. tapestryd's fence pump makes a call every pass,
so on its first pass after the seat returns its `bind_pump` binds the screen again
and says the seat returned to a blank output ([[sub-tapestryd]]). Before, its repaint
left the output blank until its next mode change, because it binds its screen only
when it enters composed mode. A restore that rebinds the frame leaves the count
alone. The witness is `ls-graphical-sak-blank`, with its own lever,
`Request::TestArmRestore` (opcode 74). Its shot, `SeatShot::RefuseRestore`, is taken
before any other, so the 14 of `TestArmLatch` keep their order. It has the restore's
rebind answered refused before it is sent (`Device::test_restore_refusal`), which
`gpu_api::met` reads as `Met::Refused`; a second episode, the shot spent, rebinds its
frame and nothing is bound. `Waiting`: the device has not
answered, because the engine takes no synchronous command or a stall began
across the restore's commands (`gpu_api::met`); nothing is concluded from a
stall, so RESTORING (the seat's phase 3) returns and asks again on the next
pass, inside the five seconds the kernel gives it at END, and says `restore met
a stall, waiting for the device` once a generation. Nothing of a client's joins
the device's timeline meanwhile: from the STATUS that first reads the chord
until the seat is NORMAL again, Lictor publishes no chain a client parked
(`Gpu::hold_parked`, set by `Seat::step` from each STATUS before any pump; round
27 F1). The takeover's synchronous chains are fenced on that timeline
(`fence_sync`), so what a client put there before the chord has retired once the
takeover is up. Before round 27 a client could park a readback behind a
ring-timeline chain (a `ring_idx` above 0, which the takeover does not wait for)
and so choose when the chains behind it reached the device; published inside the
episode, they put the restore's fenced commands behind fresh client work until
the kernel's five seconds ran out. Not yet shown on any host: whether a display
path can make a restore bind wait behind ring-timeline work that writes the
displayed resource (OPEN-BUGS, 2026-11-13). `Lost`: the engine is dead, or the
device refused the disable, which names nothing of a client's; only then does
Lictor fail the episode. The kernel fails it itself when its five seconds run out
first, at Lictor's next call: RESTORED then finds the seat FAILED, takes it,
retires the generation and returns NORMAL with the grant cancelled. FAILED
(phase 4) restores the same way and asks again every pass while the restore
waits, or is lost on a live engine; with the engine dead it returns the seat
without its display. The restore's binds drain no parked free
(`Gpu::set_scanout_restore`, `Gpu::set_scanout_blob_restore`): those frees are a
client's and wait for a later bind that drains them -- a client's accepted image
or blob bind, or the next takeover's trusted bind (a client's blob probe drains
nothing) -- so one the device is slow to take cannot stand between an ended
episode and its return. An episode that closes through its restore says
`episode closed: frame rebound` or `episode closed: output blank`; one whose
generation moved at RESTORED says `seat failed: the kernel's deadline passed
before the restore was acknowledged` instead (round 27 F3), so a check counting
failures sees the grant the kernel cancelled. Restoration
stays owed until the
kernel acknowledges RESTORED: when the kernel refuses it (a grantee that
exited before the commit), the seat fails and rebinds again before it
returns. `Seat.active` names the generation whose trusted scanout is up, so
state an episode left behind can never stand in for a later takeover's
exclusion and bind.

A dead engine can restore nothing, so the seat goes back without its display
(TRUSTED-PATH section 7, operator vote 30):
- an episode that reached restoration fails first, so the grant is cancelled;
- RESTORED from FAILED then returns the seat to normal, so the serial SAK works
  again and the compositor's requests are refused at once instead of parking;
- if the takeover had begun, a frozen trusted frame may stay on the glass, so
  `Seat.withheld` keeps every later keyboard and pointer event from the
  compositor for the rest of the boot. The first such event says
  `input withheld from the compositor`.

A refused INPUT loses its batch. A refused chord moves no generation, so nothing else
tells the compositor a release it was owed is gone: `Seat::input` clears every device's
batch and pushes one reset (SYN_DROPPED), unless input is withheld. The reset carries no
key content. The witness is `tools/interactive/ls-graphical-sak-refused.exp`.

A drain is answered with the seat it is of. `InputDrain`'s reply is `gpu_api::Drained`: the
seat's generation and phase, and the device's events, put together in `main.rs` by the thread
that gathers them. `Seat::input` gathers nothing for the compositor while the phase is not 0
and lets go of what was not drained when an episode begins, and it lets go of all of it at
the end of every call made at such a phase (`Seat::step`'s beginning and restoring arms clear
as well; its exclusive arm does not). So the events of a reply at phase 0 are all of
that reply's generation, and a client that deals with the pair before it hands the events on
has no episode between its reading and its events. Until 2026-11-13 the reply was the events
alone and the compositor asked `SeatState` beside it: two requests, neither ever parked, and
a whole episode fits between two requests of a client kept off the processor. A reply at a
phase that is not 0 can carry the `SYN_DROPPED` that `Seat::input` leaves after a chord
the kernel refused: the restore's tail (`drain_episode_tail`, after the RESTORED or FAILED
adopt) gathers input with no status read after it in that turn, and a chord refused there
(the kernel refuses one at NORMAL when Corvus is gone, when a serial episode has opened, or
for a key value above 2) sets phase 4 locally, so that turn's replies carry
`(generation, 4, [SYN_DROPPED])`; outside the tail a status read of that turn writes over
the phase before any request is served. The compositor drops
what such a reply carries and puts its state down at the next reading of phase 0, so it
does not depend on that turn's order ([[sub-tapestryd]]).
`proxy::input::InputDev::drain` returns the pair, is `must_use`, and returns `None` for a
drain the broker did not answer. An event is of the seat that stood when the broker read it
from the device, not when the hand made it: the device stamps nothing, so a position made in
an episode's last milliseconds and read after RESTORED is the next seat's first. The witness
is `tools/interactive/ls-graphical-sak-pointer.exp` (the pointer moved over the trusted
screen makes no program's motion, and the Enter that ends the episode reaches no program).
Its first form ran green in a guest on 2026-11-13, and so did, later that day (ce4243c64),
the form that tells that Enter from the one the scenario presses after it ([[sub-tapestryd]]
has both).

Until 2026-10-29 the restore was retried forever: every compositor request
parked for good and the kernel refused the serial BREAK into the failed
episode.
Before 2026-09-21 a failure was terminal and reachable by benign timing: a
chord held past the 5 s quiesce deadline left the display dark until both seat
processes died.

When the compositor unrefs the resource it is presenting, the broker forgets
that presentation, and a takeover that ends before a successor is bound
restores to a blank output for the compositor to repaint. A failed episode cancels its still-unredeemed
pending grant by exact target incarnation and session. Grants are held against early redemption until the RESTORED commit.
Redeemed grants then use the existing legate lifecycle.

### Trusted visual layout

`render.rs` follows the approved HTML's dark green-black palette, 48 px rail,
660 px bordered panel, left fasces, 29 px proportional heading, separate
principal/PID columns, amber-edged capability area, lifetime explanation,
outlined key field and footer actions. An axe and explicit termination wording
accompany CAP_KILL. Every requested capability retains its exact kernel name.
`model::CAPS` is what a frame may name; any other bit refuses the frame. The renderer does not compile
unless it has words for exactly that set.
The PID is authenticated model data; no executable label is fabricated from the
HTML's sample request. Numeric UID and eligibility level remain visible.

`typography.rs` consumes committed alpha masks and generated metrics from
`tools/bake-lictor.py`: repository-owned IBM Plex Sans and Cornucopia, 97
glyphs in each of eight fixed faces, baked once for each scale the screen is
drawn at: 328151 bytes at one, 1310276 at two. No TTF parsing, theme read,
user atlas or GPU text renderer enters the trusted path. The host example
`render-preview` uses the same rasterizer. `card-1280x720` draws a fixture
with the warning and a pending prompt. It grants no authority.
Normal OS builds require no Python font tooling.

Layout measures the actual baked glyph advances before painting. It chooses a
compact spacing/type variant if the ordinary layout will not fit; long names
and notices wrap rather than being ellipsized. Invalid semantics, mask counts,
geometry or backdrop length are rejected before any destination pixel changes.
The minimum remains 800x720, in layout pixels. Host tests cover every capability set that a grant can
hold (the 127 of the clearances, and those of an imperium with CAP_POWER)
across nine verdict states with maximum-length principal, level,
notice and lifetime values. This is bounded-layout evidence, separate from
real display/input qualification.

The trusted scene uses a solid neutral background, accepted by the operator
on September 24. Capture and blur are not required. The broker holds a normal
resource, not a private completed-frame snapshot; no live compositor memory is
sampled. `docs/LICTOR-BACKDROP-REVIEW.md` retains the closed, unimplemented
capture proposal and its architectural findings.

## Data structures

The service owns the GPU transport, private Screen DMA and bounded normal object
ledger. Its CPU raster workspace is a separate private anonymous mapping,
committed at startup, replaced by a larger one if a display that changes needs
it, and reused for every frame. It never competes with normal
broker allocations in the general heap; restoration erases both raster and DMA
pixels. Geometry bounds cap each buffer at 4096 by 2160 pixels. Broker connections carry one sequenced transaction, a bounded fid table
and partial input/output buffers. Kernel seat state holds process incarnations,
generation, phase, semantic frame/visibility sequence, held keys and secret FIFO.

## Concurrency

Lictor runs two threads. The input thread (`backend/intake.rs`, operator vote 72,
2026-11-05) owns the virtio-input devices from the end of probe. When one interrupts, or
the serve loop asks, it drains
each eventq into one queue of 4096 entries behind a futex `Mutex`, so a serve loop held
in a synchronous GPU wait (up to `SUBMIT_DEADLINE_MS` behind a stall) leaves no ring
undrained. It never calls the seat endpoint and never prints: a console write parks in
the exclusive phase, and the thread that drains the rings must not park there. The
ring's own notes (the test-mode low-water line, a malformed used element) travel in the
queue, and the serve thread prints them. The serve thread swaps the whole queue out
each pass and keeps every seat decision: what a key means, the kernel INPUT call, the
compositor batches, the held-key table. An eventq overrun travels as an entry at its
place in the order. An entry that finds the queue full is dropped and marks its device;
the mark is set only while the queue is full and is taken with the entries, so the loss
follows everything taken with it, and the serve thread releases that device's held keys
there (`lictor: input queue overran`). A lost diagnostic note marks nothing. InputInfo
answers from values read at probe, since the device belongs to the input thread.
Nothing joins the thread: `t_exit_group` ends it with the process, and no input DMA is
released before then. Under the armed test latch, F8 stops the input thread at the pass
that read it, before that batch is queued, and the serve loop resumes it after its own
five-second stop, so `ls-graphical-keys-overrun` still overruns the ring.

The input thread writes one byte to a nonblocking pipe the serve loop polls each
time it queues a batch, after the push, and once more when a sweep has answered an ask,
and the loop empties the pipe before its next take. How long each thread sleeps is
under Rest.

The event loop polls physical input independently of broker reply progress.
Accepted endpoints are nonblocking, so a stalled normal reader cannot park the
trusted pump. Kernel transitions serialize under the process-table lock;
grant commit/cancellation nests the grant lock in that order. Imported backing
pins and host-memory extents survive uncertain device retirement. A host-memory
address returns to its allocator only after acknowledged unmap/unref and absence
of external mapping or claim references.

## Invariants enforced

Boot roles and peer-incarnation checks enforce [[inv-i2]] and [[inv-i34]].
Generation, physical input, visibility and held grants enforce [[inv-i27]].
Ownership ledgers, actual fence retirement and backing pins preserve [[inv-i40]]
and [[inv-i45]]. See the linked ABI contracts for bounded native messages.

## Error paths

Bad peers, reserved IDs, malformed sequences, oversized frames and unsupported
operations are refused. Transport EAGAIN retains partial progress. GPU ambiguity
retains reservations instead of freeing potentially live backing. Failed takeover
and stale or expired generations cancel the episode and recover as above. Owner
death is different: nothing restarts a dead service (warden leaves a persistent
service unsupervised once it is READY), so the kernel fails the seat and then
returns it to normal at a new generation, releasing nothing. A live service's
recovery moves it too, and every reply is taken whole through `adopt`, so `SeatState`
never serves a new phase with the old generation. On a boot with
`thylacine.serial-sak=1` the serial BREAK works again, the display stays dark for
the boot, and no ordinary client inherits the seat. Either
way a seat can reach normal after a SAK's note and before Corvus asks, so Corvus
reads the episode's medium from QUERY's `code` and not from the phase
([[dec-2026-11-02-seat-episode-medium]]); `endpoint.rs` reads the reply and its
host tests pin that the phase plays no part. The ledger validates a request before it reserves an id, so
a refused request leaves no reservation behind. A dead engine refuses every
retirement (its pins stay) and fails every command that would reach the ring;
queries the broker answers from its own state still answer, and seat traffic
still flows. An episode it interrupts returns the seat without its display
and withholds input for the rest of the boot (see the recovery above).

## Performance

Normal rendering adds a bounded broker round trip. At idle the compositor makes
none per pass: q-eb1 (2026-11-18, the ci image, HVF) counted ~3 calls/s after
boot OK, all present traffic, against ~372/s before `news` (30 serve passes/s x 8
calls + a seat query every 10 ms, three 9P round trips each), and the strict idle
gate read 8.4% and 9.5% against 15-36% before. Trusted scenes use CPU
rasterization into private DMA; the backend uploads complete frames on semantic
or mask changes. The neutral background avoids unqualified capture operations.

## Prosecution

QEMU graphical regression passes empty, confer, actual DAC elevation, abdicate,
wrong-key and Escape paths, all entered with the primary Ctrl-Alt-F10 chord; `ls-graphical-sak-states`
adds real expiry and the five-failure lockout at the 800x720 minimum; and
`ls-graphical-sak-recover` holds the chord past the quiesce deadline, requires
the failure notice, the recovery with nothing conferred, a live workspace and
then a full conferral on the recovered seat. `ls-graphical-sak-soak` cycles the
seat's return with no lever: each cycle ends one episode the clean way and one
past the quiesce deadline, and after each the link must rejoin, typing must reach
the shell and the next chord must take (8 cycles by default, `LS_SOAK_CYCLES` for
a hunt). `ls-graphical-sak-dead` fires the
`test-latch-dead` lever's seat half, one shot per trusted takeover
(`Device::test_latch_seat_shot`, `SeatShot`: fourteen, in firing order; the
scenario's header describes each leg). A stall between disabling the outputs and
binding the trusted image (leg S) or on the takeover's first paint (leg P) is no
answer, so the takeover starts over once the engine revives and the trusted
scanout comes up. A refused trusted bind (leg A) or a refused first frame (leg G)
is an answer, so the takeover or the episode fails at once, and lictor must say
`normal scanout restored` before the seat recovers and typing reaches the shell.
A cursor stall held 8 s inside exclusion (leg C) is waited out; one held past the
abandonment bound (leg X) ends the wait, and the restore goes through on the
control queue alone (`Gpu::test_cursor_stall_next`). Leg R has the kernel's
RESTORED refused after a completed restore: lictor must rebind again before the
seat returns, and the next takeover must exclude and bind afresh. A stall standing
as an ended episode's restore begins (`SeatShot::StallInRestore`, leg T) and one
begun by the restore's own first command (`SeatShot::StallInsideRestore`, leg B,
round 27 F2) must each make lictor say the restore waits; the seat must not fail,
and the episode must close with the frame rebound. Leg T's stall stops the
restore at its entry check (`Gpu::takes_commands`); only leg B reaches the stall
count the restore reads before staging (`gpu_api::met`), which is what tells a
stall from a refusal there. The last shot (leg 2) stalls the engine under the
trusted scanout with the retirement withheld, so the engine dies at 30 s. The seat
must recover with its display lost, and a key typed afterwards must draw lictor's
`input withheld` line, while the shell stays silent. `ls-graphical-sak` reads its
whole transcript at the end and requires that no seat failed and that each of its
four episodes closed with the frame rebound: a seat that fails at the restore
recovers by itself, so nothing else in it would notice an episode whose grant was
cancelled there. Ordinary test descendants are refused trusted-seat
operations and GPU claims at every stage. The run disables serial authorization.
Broader accelerated/backend and SMP verification remains in progress. Host tests exercise framing,
semantic validation, ownership/retirement, keymaps and rendering rejection.
Kernel tests exercise seat role gates, physical-input admission, generation,
visibility acknowledgement, held-key restoration and pending-grant cancellation;
`cons.graphical_seat_grant_and_failure` drives the grant through the seat
operation, its commit at RESTORED, its cancellation by a failure and the
recovery that releases nothing, and pins that a seat failure leaves a serial
episode open (sabotage-verified: without the ownership check exactly that
assertion fails, 1572 of 1573). `cons.graphical_seat_deadline_and_death`
expires each of the three deadlines through a test seam (they are 5 s / 90 s
of wall clock) -- a quiesce never acknowledged, a prompt left open whose queued
secret must not survive into the next episode, a restore never reported -- and
kills the CLIENT mid-episode through the real ZOMBIE chokepoint (failed,
episode closed, no dangling client, no bind to a failed seat, a replacement
binds once it is NORMAL). `cons.graphical_seat_service_death` does the same to
the SERVICE, with a positive control one variable away so the "serial cannot
take over a failed seat" refusal cannot be satisfied by a disabled serial
posture. `devsrv.seat_import_gates` drives every refusal arm of
`SYS_SEAT_IMPORT` and asserts its errno: not the designated service and no
`CAP_HW_CREATE` (EACCES), not a connection (EBADF), the CONFUSED DEPUTY (a
share is importable only through its owner's connection), an unregistered
share, a dead peer and a second import (one ENOENT), ANON and plain DMA
(EINVAL), over the service's I-34 DMA allowance and a revoke that wins the
race to the commit (EACCES); that an identity refusal consumes nothing; and the import as a
pin -- the peer tears its whole side down and the chunk lives exactly as long
as the service holds the handle. `sys_spawn_with_perms.seat_roles` pins who
may confer the three seat roles and the ordered first-come bind.
These tests are blind to actual scanout/input timing and backend DMA isolation;
QEMU end-to-end qualification and real screenshots are separate evidence. No
Pi hardware qualification is claimed.

### September 24 verification

On main base `5ed51ff5` plus the fresh-checkout vendor repair and visual changes:
25 pure host tests pass; the QEMU HVF `ls-graphical-sak` gate passes (90 s),
`ls-graphical-sak-states` passes at 800x720 (185 s), and
`ls-graphical-sak-recover` passes (66 s). A fresh kernel build followed by
`tools/test.sh` reaches the boot banner with 1667/1667 kernel tests passing.
External Alpine and Clade fixture gates are explicitly skipped, not coverage.
The author inspected actual request, masked, denied, lockout and restored
screenshots. This is a single-agent self-review under the operator's standing
instruction, not a new independent adversarial audit. Main's queued B-1c/aux
landings still need integration verification before this branch is merged.

## Seams

[[sub-warden]] supplies boot grants, [[sub-tapestryd]] supplies normal rendering,
[[sub-corvus]] supplies policy and semantic frames. [[abi-trusted-seat]] and
[[abi-native-nonblock]] pin the native boundaries. `caps-probe --seat-*` is an
ordinary guest test client, never a source of trusted authority. Its DAC witness
is two legs, because a create alone cannot tell the gates apart: elevation
overrides rwx and is not a session end (IDENTITY-DESIGN 9.7 M7), so the probe's
create on system's mount is refused at every stage, and only its open of
`/thylacine-version` for write changes with the grant.

## Caveats

During a stall every request other than a retirement fails at once, so the
present path skips frames. A retirement parks, and the compositor blocks on its
reply for the stall, up to the 30 s bound. A stall that meets the synchronous
health copy of a surface import costs that generation its GPU path, because the
import is not retried (OPEN-BUGS 2026-10-29T10:39Z). A stall ends by itself
within 30 s; a dead engine does not, and a seat episode on it returns without
its display (above).

The current backend is QEMU virtio GPU/input with a neutral backdrop. Pi DMA,
controller ownership and display conformance require separate qualification.
The physical hypervisor and host GPU renderer remain trusted for a VM. The
author's review was single-agent self-review by operator direction. A second
review by a different agent followed on 2026-09-21, also in-session by operator
direction (memory/audit_lictor_closed_list.md); it is context-independent of
the author but it is not a separate prosecutor run.

Closed after that review, before the merge: the fence exhaustion. One monotone
32-bit sequence latched the engine dead at 2^32 commands -- weeks of uptime.
The id was doing two jobs, so it is now two sequences (`usr/lictor/src/fence.rs`,
`backend/gpu.rs`). The WIRE id is what the device echoes: legacy virgl
callbacks carry 32 bits and the device retires a legacy-fenced command when
`its id <= the signalled id`, so the only rule is monotonicity AMONG COMMANDS IN
FLIGHT -- and the sequence rewinds to 1 once it has passed 2^31 and the device
holds no chain at all (no tagged fence, no abandoned chain still to retire, no
synchronous chain in its window). The OWNER id is what a fenced command's
submitter is told and what its completion carries back: a u64 that is never
reused, so nothing that matches a completion to a request (the compositor's
readback record does, by equality) can alias across a rewind. The batched pair
samples idleness ONCE: its second id is taken as busy, because the first is
about to be in flight beside it and no flag shows that yet. Clients are
unaffected either way -- their ledgers count completions, they never compare
ids. Test builds start the wire sequence 64 short of the rewind point, so
every gate that reaches the desktop has crossed a real rewind on the real
device; `ls-graphical-sak` asserts the witness line. A device that is never
once idle across the last 2^31 ids still fails closed.

**Parked readbacks (operator vote 81, GPU-DESIGN 4.5.13).** On thyla-pi, QEMU
decoding a client's readback of a busy BO sat in V3D's wait-BO ioctl for the
BO's whole queue holding QEMU's big lock, so no vCPU completed an emulated MMIO
write, and this loop's queue notify froze before any timed wait began. The
fenced lane therefore parks a `TRANSFER_FROM_HOST_3D` while its context has a
chain the device may still run (in flight, or abandoned and not yet retired),
and parks every later chain of that context behind it (`gpu_api::must_park`).
The completion pump publishes a parked readback once its context is clear, with
the chains behind it, up to that context's next readback (`gpu_api::unpark_plan`);
a chain that can reach an owed free stays until the free is paid (Owed frees,
below).
- **Ids.** The owner id is minted at submission; the wire id is taken at
  publication (`Controlq::publish_staged`), so the device sees wire ids in
  publication order.
- **What the lane counts.** A parked chain holds its slot (`fslot_parked`) and
  counts for its context (`ctx_fences_in_flight`), and for the compositor's pump
  (`fenced_outstanding`). It is not on the device: `fenced_in_flight`, which the
  seat's takeover lines count, `device_idle` and the abandonment clock leave it
  out. The test build's stall census (`fenced_held`, `Request::FencedHeld`)
  returns parked chains as well, flagged (`gpu_api::HeldRow`; the wire carries
  an 8-tuple), so a slot a parked chain holds is named, not missing.
- **Retirements.** A retirement that a parked chain can reach parks
  (`retirement_hold` counts parked reaches as in flight), so no detach or unref
  runs under a chain that has yet to publish. An owed free's repeat is the
  exception (next).
- **Owed frees.** A chain that can reach an owed free parks, and the pump keeps
  it, with its context's later chains, until the free is paid
  (`gpu_api::OwedReach`, an argument to `must_park` and `unpark_plan`). Without
  it, a context live again after its vindication and kept rendering held its
  taken free off for good (vote 81 audit r7 F1). `Device::refresh_owed_reach`
  builds it before every completion pump, the only place a parked chain
  publishes, from the owed ids no poisoned chain reaches (`OwedReach::of`: one
  that is reached waits for the vindication anyway, and a chain parked behind
  it would have no clock) and the contexts that hold one (`Objects::held_by`,
  `Objects::holders`). Every serve pass begins with a pump, so a chain commits
  against a reach at most a pass old; a stale reach only lets a chain go to the
  device, where the free waits for it as for any, or keeps one parked until the
  next pump. A stall one of the pass's own commands meets stands the pass down
  (`Gpu::owed_stood_down`, `gpu_api::owed_stands_down`) until another stall
  begins or the engine has run `OWED_QUIET_MS` (a synchronous deadline) since
  that stall revived (`Controlq::revived_at`), so that revival's window goes to
  the requests (vote 81 audit r8 F4 and a self-found twin: the pass ran before
  the requests in each serve pass and re-stalled the engine at every revival).
  The same stall stands down the barrier of the free whose command met it, and
  no other (`OwedFree::stood_down`, `gpu_api::owed_barrier`), and every context
  that holds that free goes to the device for the window, whatever other owed
  free it holds (`OwedReach::of`; audit r11 F1: a context holding two owed frees
  never went, the two standing down in turn); a transfer naming another owed free
  still parks. A free is tried only while no chain on the device can reach it,
  so the work of the contexts its stand-down lets go cannot have caused its
  stall. Each pass first tries one free a parked chain waits on, taking the
  contexts with parked chains in turn (`gpu_api::OwedPass`, `Gpu::owed_turn`),
  then the rest in rotation: under a load that stalls every repeat a pass tries
  one free a window, and in plain rotation a context would wait once per owed
  free, which another client can make hundreds (audit r11 F1 addendum); in turn,
  once per context with a parked chain. The turn has its own looks and the
  rotation its own, set once the turn's pick is out (audit r12 F1: a shared
  budget let one context whose frees all waited on chains spend the whole
  pass, every pass). A turn out of looks inside a context that had them all
  moves the cursor past it; inside one the contexts before it cut short, the
  next turn starts at it (audit r13 F1: a context cut short went last again in
  the next pass). A turn looks only at frees that hold a parked chain back
  (`OwedReach::bars`), never one a poisoned chain reaches. Any other stall leaves the
  pass and every barrier up: at its revival the chains a barrier holds stay
  parked, and the pass takes its turn ahead of the requests after whatever else
  that pump published, a readback's run say (audit r9 F1: standing down after
  every stall, a workload with one slow command per revival kept every owed free
  unpaid and the barrier lifted for good; audit r10 F1: one stand-down lowering
  every barrier, a context busy enough to stall the pass's repeat of another
  client's free had its chains let past its own free at every such revival).
  `Gpu::owed_barrier` (the owed ids the barrier holds chains back for, and apart
  from them each free standing down) is empty once the engine is dead.
  `FreesOwed` counts the pass's stand-downs (`Frees::stood_down`) and the frees
  it tried as a parked context's turn (`Frees::parked_first`), both monotone.
  The pay pass's hold leaves parked chains out (`Controlq::owed_free_hold`): none
  is on the device or publishes
  during the pass, and one that can reach the free waits for it. The test-mode
  `Request::TestOwedDefer` (opcode 72; a context of the caller's,
  `TEST_OWED_DEFERS` (16) arms a boot of `TEST_OWED_DEFER_MS` (2 s) at most, one
  context at a time, ended early only by its own, cleared at that context's
  destroy) has the pass skip the frees a context can reach, for the readback
  leg's BUSY, APART and LIFT arms. The test-mode `Request::TestOwedStall`
  (opcode 73; a live resource of the caller's, `TEST_OWED_STALLS` (12) shots a
  boot, one at a time, gone unspent after `TEST_OWED_DEFER_MS`) rides one stall
  shot on the pass's next command for that resource's owed free, for the YIELD,
  APART and LIFT arms.
- **Stall and death.** Nothing publishes while the engine refuses. A dead
  engine releases every parked chain as refused (`ok = false`, not abandoned):
  the device never saw it.
- **Abandoned prefix.** When a context has an abandoned chain not yet retired
  (`ctx_poisoned`), the pump releases every parked chain of that context as
  refused (`gpu_api::Unpark::Release`). The abandoned chain may never retire and
  a parked chain has no abandonment clock, so a chain left parked would keep
  `fenced_outstanding` above zero, and tapestryd's poll at 1 ms, until the
  context died. For the compositor's readback the release also frees the one
  reserved slot for every other surface. A released tag carries `released`, so
  the seam can tell it from a chain the device answered with an error.
- **Released context.** `gpu_api::release_tag` builds the released tag and
  records a client chain's context in `Controlq::released`
  (`gpu_api::Released`, one entry per device context). From then on
  `must_park` parks every chain of that context and `unpark_plan` releases it,
  until a `ctx_destroy` of the device context the released chain rode completes
  and forgets it (a destroy whose outcome is unknown keeps the record). The
  entry is held by pub, because a seam context's chains ride two device
  contexts (GL and venus), and tapestryd reissues no pub while an entry may
  still name it. tapestryd latches the stream only when its next pump takes the
  released tag, and Lictor runs the pump's release in the reap that trails a
  request, so tapestryd can admit one more chain from its older view.
  Published, that chain would run after a readback that never ran and its
  completion would count past it. A compositor readback's release records
  nothing, the same as tapestryd.
- **The harness hold.** A chain whose retirement the test hold swallowed
  (`held_retires`) has finished on the device, so nothing waits for it.

Each tag carries `parked_ms` and `exec_ms` (publication to retirement), and a
test build says a readback that parked or ran 20 ms or more when its park or its
run at least doubles the last one said (`Controlq::rb_said`), so the say is
bounded per boot. The C-6 gate's
DEADLINE arm judges both.

Open after that review:

- `test-mode` is still a default cargo feature of `lictor` and `tapestryd`, so
  every image but production carries the levers; the production build
  (`TEST_LEVERS=n`, vote 136) compiles them out, and build.sh fails it if
  `lictor: test levers compiled in` -- which a test-mode Lictor says after
  `broker posted` -- is still in the binary. The lictor LIBRARY that corvus
  and caps-probe link is covered too: under `n` the workspace build leaves the
  lever crates out, and build.sh fails unless Cargo's resolver reports
  `test-mode` on for no crate ([[sub-substrate-build]]). Of the
  armings a compositor can send, `TestArmLatch`, `TestArmChained` and
  `TestArmRestore` need their word on the kernel's command line, read by Lictor.
  `ArmScanoutDisableRefusal`,
  the compositor's self-test lever, is in every build and needs none; it is
  scoped instead: only a client's own disable spends it
  (`Gpu::set_scanout_client`), never a bind the broker issues for itself, so it
  cannot refuse the seat's restore. The others need no word and cannot reach a
  takeover, each for its own reason. A `TestStallShot` arms one slot, the latest
  sender's: it rides that connection's next runnable request and is spent there, and
  a later shot from any connection silently replaces an unspent one. Only a phase-0
  request can stage a command, and that request's reap revives the stall; nothing
  bounds how often it is sent. `TestOwedDefer` and `TestOwedStall` act only in the
  phase-0 owed-free pass and are counted per boot. The context hold and abandon
  verbs touch only fenced chains, which a takeover does not wait for
  (`takeover_clear`, vote 50); Lictor takes any context id for them, and it is
  tapestryd's ctl that keeps a session client to its own (#178). The
  production compile is now VERIFIED (2026-09-21): `cargo check --release -p
  lictor --no-default-features --features backend`, and `-p tapestryd` /
  `-p halcyond` with `--features guest`. It did not build before that: the
  broker ran `Gpu::pair_protocol_selftest` -- a `cfg(test-mode)` method -- on
  request in every build. The verb is now refused (`BadField`) without the
  feature, like the four `Test*` verbs beside it; nothing in the tree sends it
  (the backend runs the selftest itself at init).
- The restore's answer to a refused frame and to a stall (the paragraph on
  restoration above) is BUILT AND RUN GREEN IN A GUEST, ITS WITNESSES NOT YET
  SEEN RED (aux's run 3, a4810d031: sak-dead, -chained, -soak, -states and
  keys-overrun; corona's q-procs5 at b272c3c54: every ls-graphical-* scenario on
  the session image, 16 of 20 passed and 4 skipped for a missing optional host
  artifact; no scenario on main yet makes the device refuse). It answers
  audit round 25: before it, `DetachBacking` of the resource on the display left
  the restore rebinding a resource the 2D device refuses (by QEMU's source; not
  yet run in a guest), RESTORING failed the episode after authentication and
  FAILED asked the same refused rebind every pass with no bound, so the seat
  never returned for the boot; and RESTORING failed on a stall where the other
  phases wait. `DetachBacking` itself is still not refused: tapestryd calls it at
  nine sites that were not read for this change, and the restore no longer
  depends on what a client detaches. Owed before this item goes: a
  compositor that detaches the displayed resource's backing in a guest, leg T,
  and the plain scenario's closing check, each seen red without its fix. Not
  witnessed and not planned to be: that the restore drains no free (read the
  two `_restore` binds). What the design holds: a client may delay a
  command the broker issues for itself -- the exclusion, the trusted bind, the
  restore -- within the kernel's deadline, and may make a takeover fail before
  anything is granted (votes 30, 71, 72, 79); it must not make an authenticated
  episode fail, cancel its grant, keep the seat from returning, or make a broker
  command be skipped or act on another object.
- The compositor told of a blank restore (R4-F3, the restore paragraph above) is
  host-tested: seven mutants of `gpu_api` turn its tests red. `ls-graphical-sak-blank`
  is green in a guest (2026-11-13, at bcad0f8d0), and red without the proxy's marking
  (the output stays blank) and without the cause (the rebind says `bound, late`). It is
  not yet audited (round R5).
- There is no layout under 800x720 layout pixels. A display smaller than that
  is given a screen of twice or more its size (since 2026-11-11; before that it
  refused the whole seat at startup), which the frontend shows scaled down.
- What the machine idles at with both threads asleep is not measured yet. Before,
  with the main loop at 100 Hz, the input thread at 250 Hz and the compositor quiet
  (see News), the ci image idled at 8-10% CPU under HVF.
- A boot that declares a test lever keeps the 10 ms pace, since the levers' shots end on
  clocks of their own. So no lever scenario shows that the loop wakes from a rest;
  `ls-graphical-rest` and `ls-graphical-keys-deaf` do.
- Warden starts the compositor after the service signals READY and never reaps
  it.

## Provenance

Architecture and portability decisions are recorded in
[[dec-2026-09-18-graphical-sak-portability]]. Runtime evidence is tracked by the
integration verification record when the change lands.

HI-0 runtime checkpoint (2026-09-24): `ls-halcyon-pointer` passes on QEMU/KVM
with the 2D and VirGL/EGL backends at 1280x800, scale 100. Actual VNC cursor
planes show five shapes, edge clipping, divider selection and owner retirement;
the SAK plane is fully transparent and the cursor returns after restoration.
Raw fixture interiors remain byte-exact before and after pointer changes.
This qualifies those composed paths, not bare-metal Pi or direct scanout.

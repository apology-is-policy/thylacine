---
id: sub-halcyond
type: sub
title: "halcyond — the Halcyon environment client: the transcript renderer and the per-user session compositor"
parent: moc-userspace-shell-tui
code:
  - tools/interactive/ls-halcyon-modes.exp
  - tools/interactive/ls-halcyon-wheel.exp
  - tools/interactive/ls-halcyon-menu-click.exp
  - tools/interactive/ls-halcyon-hidden-storage.exp
  - tools/interactive/ls-halcyon-storage-output.exp
  - usr/halcyond/src/spare.rs
  - usr/halcyond/src/aside.rs
  - usr/halcyond/src/ballast.rs
  - usr/halcyond/src/short.rs
  - usr/halcyond/src/hostbindings.rs
  - tools/test-host-bindings.py
  - tools/fixtures/interaction-protocol.rs
  - tools/test-pane-routes.py
  - usr/halcyond/src/interaction.rs
  - usr/halcyond/src/controllers.rs
  - usr/halcyond/src/session_seat.rs
  - usr/halcyond/src/relink.rs
  - usr/halcyond/src/relayout.rs
  - tools/interactive/ls-halcyon-relief.exp
  - tools/interactive/ls-halcyon-under-pressure.exp
  - tools/interactive/ls-halcyon-footprint.exp
  - tools/interactive/ls-halcyon-ballast.exp
  - tools/interactive/under-limit.tcl
  - usr/halcyond/src/rebinds.rs
  - usr/halcyond/src/lib.rs
  - usr/halcyond/src/clipboard.rs
  - usr/halcyond/src/clipbroker.rs
  - usr/halcyond/src/main.rs
  - usr/halcyond/src/transcript.rs
  - usr/halcyond/src/layout.rs
  - usr/halcyond/src/raster.rs
  - usr/halcyond/src/input.rs
  - usr/halcyond/src/inspect.rs
  - usr/halcyond/src/extent.rs
  - usr/halcyond/src/find.rs
  - usr/halcyond/src/mouse.rs
  - usr/halcyond/src/conview.rs
  - usr/halcyond/src/keymap.rs
  - usr/halcyond/src/chrome.rs
  - usr/halcyond/src/chromeset.rs
  - usr/halcyond/src/menu.rs
  - usr/halcyond/src/menuset.rs
  - usr/halcyond/src/modeview.rs
  - usr/halcyond/src/status.rs
  - usr/halcyond/src/statusset.rs
  - usr/halcyond/src/session.rs
  - usr/halcyond/src/session_init.rs
  - usr/halcyond/src/tile.rs
  - usr/halcyond/src/tiles.rs
  - usr/halcyond/src/turns.rs
  - usr/halcyond/src/grid.rs
  - usr/halcyond/src/downq.rs
  - usr/halcyond/src/picker.rs
  - usr/halcyond/src/dialog.rs
  - usr/halcyond/src/help.rs
  - usr/halcyond/src/rail.rs
  - usr/halcyond/src/railset.rs
  - usr/halcyond/src/outline.rs
  - usr/halcyond/src/indicator.rs
  - usr/halcyond/src/inks.rs
  - usr/halcyond/src/placesrv.rs
  - usr/halcyond/src/paneplace.rs
  - usr/halcyond/src/inlinecache.rs
  - usr/halcyond/src/paneroute.rs
  - usr/halcyond/src/inlineaccum.rs
  - usr/halcyond/Cargo.toml
  - usr/halcyond/src/viewtest.rs
  - usr/halcyond/src/latency.rs
  - tools/interactive/ls-halcyon-paste-latency.exp
audit: hard
guarded-by: []
validated-by: [prose, gate-interactive]
locks: []
hazards: [haz-budget-stored-not-derived]
abis: [abi-halcyon-palette]
design: ["docs/HALCYON.md", "docs/BEACON.md", "docs/KAUA-TERM.md", "docs/HALCYON-INSTRUMENT.md", "docs/HALCYON-INTERACTION-TRANSCRIPT.md"]
created: 2026-09-05
updated: 2026-12-31
---
## The session re-attaches after a compositor restart (December 15, votes M99 and M100, M86 d2)

`SessionTile.surf` is an `Option`. A `TapError::Gone` from a tile's event
stream, from its answer to a CONFIGURE or a STORAGE offer, or from a present
makes `session_gone` drop every surface at once -- each tile's, and the chrome,
menu, status and rail sets' (re-made empty on the dead ring) -- and tell the
lane (`compositor_gone`). The tiles' programs run on. While detached the
loop's attached block (the menu through the chrome) is skipped; the wait
covers each live tile's up pipe, each pending down queue and the place
service, and ends at the next try of libtapestry's `Reattach` pace. Records
are taken in, input queued before the gap is delivered, and a program that
ends is retained, frozen or reaped as when attached (a legacy clean exit
writes no `close`: its pane is not rebuilt). An empty wait set (every tile
retained, no media service) sleeps to the next try, since the native poll
refuses `nfds == 0`. Past the keeper's horizon (159 s) the session ends with
status 1.

The copy (vote M99) is `relayout::Copies`: the `layout` dump each reconcile
reads, kept per workspace number and dropped once the header no longer lists
it. A try (`reattach_session`) makes a new SQPOLL ring, declares `session on`
again and creates the session's first surface there, one pixel in size. Before
anything is laid out, `restate` says the theme, the scale and the motion again;
a scale chosen while the session ran (Super+=) was the dead compositor's, so the
same display coming back at another one is given the sheet's.

`rebuild` folds each copy against the tiles alive (`relayout::fold`: each leaf's
tag carries its old pane id; a pane with no live tile, the console's included,
is pruned as `layout restore` prunes the environment's; under Instrument a
stack's container members are laid flat) and grows it (`grow`) with
`skeleton::plan` and `libhalcyon::dump::build`, the restore tool's executor: the
workspace the compositor opened on out of the first surface's own pane, which
the tile planned there takes over, each other one out of the root that
`workspace <n>` mints for the session. A build whose tree moved under it
(`BuildError::Diverged`, another client's window arriving) is undone and grown
once more. Each other planned leaf is claimed for its tile (`claim_pane`, the
tile's tag written back), the panes are read back, since another client may have
moved or closed one, and the plan's focus is replayed before the next workspace,
so the vanish rule never takes one half built; a build that stops closes the
empty leaves it left.

A tile no copy places, or whose pane could not be made, is created plainly on
the workspace that was on screen, restored last, where the compositor puts any
new window; refused there, on the workspaces of `relayout::spill_order`, unused
ones first. The focus then goes back to the tile that had it on the workspace shown
(`relayout::focused_tile`: a plan's other focus steps only bring a stack's own tile to its
front), because a pane made for such a tile takes it. If the one that had it is such a
tile, its new pane gets the focus. When no tile has a pane yet and the
session's first surface is on another workspace than the one shown, that surface stays
until a tile has one: a session that hosts nothing may not switch workspaces. One that no workspace takes keeps its program and its route under a
key no pane has (`relayout::waiting_key`), and `place_waiting` offers it again
every second. Nothing in a rebuild ends a program.

A tile comes to wait in one more way. The compositor retires a single surface
when too many events stand unread in it (128 keys or presses while this program
reads nothing), and its pane goes with it. The tile's stream then ends with
`Closed`, where the compositor's own death is `Gone`. `surface_lost` drops the
surface, puts tile and route under the first free waiting key and has
`place_waiting` run in the same pass, before the reconcile could open a shell in
an empty pane that was left. Until 2026-12-28 this ended the session and hung up
every tile's program.

Every surface a rebuild makes is minted at `UNSIZED`, one pixel. The session's
account pays for the pixels of every tile and may have a limit, and a 1920x1080
tile takes three slots of 8 MiB, so six at their full size can be more than it
has, while a session at rest holds only the pixels it shows. `SessionTile.sized` is
false until the first CONFIGURE or Resume gives the tile its size, and until
then nothing is fitted, painted or typed into it. The tiles off screen at the
end give their pixels back first (`give_back_pixels`, at most 500 ms), so that a
size offered while their workspace was being rebuilt maps nothing. A resize
refused later says so and leaves the tile and its program standing.

The rebuild is kept
only on a living compositor's answer (`EventRing::alive`, [[sub-libtapestry]]):
one that died part way fails it whole, every tile runs on for the next try, and
the copies stay as they were, since the ones it read back may be short. With
that answer the tiles take the new pane ids, `PanePlaceServer::rekey` moves every
route (same token, new incarnation: `Routes::rekeyed`; a waiting tile's moves
alone when it finds its pane, `Routes::rehomed`) and drops every
terminal host's binding, the lane re-joins (`rejoin`, before the first
present), each tile's host is asked to bind afresh in turn (vote M101, below),
and each tile's last status is said again. `closed` and `opened` are cleared: the old pane ids mean nothing to the
new compositor. Last, `mount_tapestry` mounts `/srv/tapestry` at
`/dev/tapestry` again in halcyond's own namespace (vote M106, COMPOSITOR-SUPERVISION section
10 item 7), which every terminal spawned from then on copies; the mount [[sub-newns]] made at
login names the dead compositor, and terminals already running keep it. It says `halcyond:
/dev/tapestry mounted again`, or why not, and a failure ends nothing. halcyond holds no key state (`map_key` drops a release), so no
key is held across the gap. An undeclared session cannot switch workspaces and
rebuilds only the one it lands on. Two readings of the votes, flagged for the
audit: a pane holding no tile is not rebuilt, and a tile moved to a workspace
not shown since comes back on the one shown.

The kernel takes a dead compositor's mappings back after 2 s, so no wait of the
session's own may stand between the death and `session_gone`. The loop asks
`EventRing::gone`, which makes no round trip, before it paints; `session_gone`
runs before any tile of the same pass is torn down; and a teardown does not
wait. `SessionTile::hang_up` closes the terminal's down channel and hands the
child to a list that `reap_dying` polls every 25 ms, killing past
`TEARDOWN_GRACE_MS`. Only Restart still waits in place (`into_parts`), and the
loop asks the ring again after it.

Host tests: `each_workspace_keeps_the_dump_it_last_showed`,
`the_fold_keeps_the_tiles_their_order_weights_and_focus`,
`one_tile_of_a_copy_has_the_focus_whatever_a_stack_beside_it_shows`,
`a_tile_that_ended_off_screen_is_not_rebuilt`,
`under_instrument_a_stacks_container_member_is_laid_flat`,
`a_rekey_keeps_each_token_on_its_new_pane_with_a_new_lifetime`,
`a_tile_without_room_goes_to_a_free_workspace_first_and_never_to_the_one_shown`,
`a_waiting_tiles_key_is_no_panes`,
`a_tile_that_found_its_pane_late_takes_its_route_along_and_no_other`, with
libhalcyon's six executor tests; twelve mutants, each red. The loop and the rebuild against a live compositor are
guest code with two runtime witnesses. `ls-halcyon-session-restart` kills
the compositor under two tiles, at a scale chosen in the session, and then two
compositors in a row under three. `ls-halcyon-session-rebuild` kills it at
1920x1080 under a weighted split on one workspace and six stacked full-screen
terminals on another, and compares `halcyon layout save` before and after: the
stack's to the byte, and on the first workspace the session's own tiles, since
the console's pane takes its place again by itself. A second restart, after a terminal
was sent to a workspace nobody visited, places that one anew and must leave the focus
where it was: the scenario reads the focused terminal's own variable before and after, and
counts workspace 1's tiles both times. That terminal is one opened since the first restart,
since only such a one can ask the next compositor for the second. A tile that waits for a pane is reached by
`ls-halcyon-tile-lost` only, after the loss of one surface and not after a rebuild. No scenario reaches
a first surface that stays on another workspace, nor a focused tile that is itself placed
anew.

## The seat lane outlives a compositor restart (December 15, vote M100)

The seat lane (the seat control channel, the admission channel and the
reservation, owned by `session_seat::Link`) belongs to the compositor it was
set up on, named by an epoch. `PanePlaceServer::compositor_gone`, which the
session calls when its ring says `Gone`, moves the epoch and voids a setup
the owner has not taken; `rejoin(&ring)`, called after a re-attach and before
the session's first present there, reserves the new compositor's seat and
preopens its admission channel, and hands the owner the setup with the epoch
it was reserved on (a posting made by `post`, with no lane, skips it). The
owner (`serve_owner`) keeps the rules in the host-tested `relink::Relink`. A
live lane ends when it is of an older epoch or when its pump fails.
`Link::abandon` retires every application connection first and returns the
lane's `Remains`: its reservation and its two channels, which
the owner listens on (`listen`, their descriptors in its wait) for one thing,
the kernel's device-gone (I-29, vote M107). The control channel keeps a State
request outstanding so that there is a read for the kernel to end. The lane owes
until its control connection has said it and the session's connection has too, by
the lane's admission channel or by the session's own ring (the epoch moved). One
connection alone does not say that the coordinator died: a compositor may drop
one and live, and then holds the member's debt until the process dies. Without
both within `VERDICT_GRACE_NS` (2 s) `serve_owner` fails and `run_owner` exits
the process, as every lane failure did before. The lane's own two channels are
enough, so a session thread busy for longer than the grace costs nothing. A
setup goes in only when no lane is live, none awaits a
verdict and it was reserved on the current epoch; one that arrives during a
verdict waits for it, and one from an older epoch is dropped: the coordinator
forgets a member with no control lane when its connection goes. A fresh `Link`
joins; until joined it admits nothing. One that cannot be made hands back what
it opened and waits for the same verdict; a control channel that never opened
counts as closed, for the same reason. **What was copied goes from lane to lane**
(S29-799): `Link::abandon` leaves the clipboard's value and its count in `serve_owner`'s
`clipboard::Kept`, the next `Link::new` takes them from there (`Interaction::resume`),
and a link that cannot be made gives them back. A transfer ends with its lane. Until
December 29 each lane began with an empty clipboard. Host test
`what_was_copied_outlives_the_lane_and_a_transfer_does_not`; in a guest
`ls-halcyon-clipboard-restart`. kaua-term-probe compiles `relink.rs`
by path beside `paneplace.rs`. Host tests
`a_lane_that_heard_both_ends_close_owes_nothing_whatever_the_session_knows`,
`the_sessions_own_ring_answers_for_the_sessions_connection`,
`a_coordinator_that_lives_is_answered_by_process_death`,
`nothing_goes_in_while_a_verdict_is_owed_or_for_a_dead_compositor` and
`an_end_with_no_live_lane_owes_no_verdict`; six mutants, each red. The
owner's wiring is guest code with no host test.

## A size there is no memory for (2026-12-25)

A resize that the program's account or the compositor refuses for want of memory (`TapError::NoRoom`,
[[sub-libtapestry]]) changes nothing: the console, the chrome bars, the menu, the status line and the
rail keep the size they have and paint it again, and the compositor fits it into the pane. A session's tile does too,
and is asked for again. A menu that cannot be made is tried once more after `drop_caches`.

**The session answers a refusal** (`relief.rs` of [[sub-libtapestry]], SHARED-MEMORY-ACCOUNTING section 19). `Relief` keeps what was refused
for each pane (`Ask`: an offer, a resume or a size, or a terminal to open), and says what to do: drop the caches once for each
pane that begins to wait (`drop_caches`: `GlyphSource::give_back`, then the heap's `trim` if there is room to touch it anew), read the
account at 0, 10, 30, 70 ... 1270 ms (`EventRing::figures`), and ask again when there is room. After a first try it asks only when the account
has taken less than at the last one or has more room, and once in a look. The looks begin again when the session's tiles, chrome and menus hold fewer pixels than before (`holds`,
summed before the looks and before each wait, so no path that frees them has to say so), and when the account's level falls. After the eighth
there is one in two seconds while a tile waits; what may be given up, a terminal to open, is given up when the quick ones are over (`Relief::soon`). The user is told
once, after 70 ms: "No memory for this tile's display; it returns when memory is free". The layout is read first, since
nothing tells a tile without pixels that it was hidden.

`Keep` is what the session keeps of its account's room: for its heap what a frame takes (`fund::frame_bytes`, the
ballast's own figure: three bytes for two pixels of the display, at least 2 MiB), and the pixels of the dialog that closes a tile, at the display's scale. `new_ring` gives it to each ring (`keep_free`), and so does each layout pass. The heap is
charged to the same account, as it grows; what it does when that is refused is the next section. A tile and a placard leave room for
the dialog that closes it, a dialog a quarter of the heap's part, the bars and headers nothing (`Leaves`, [[sub-libhalcyon]]). `ChromeSet::pump` only notes the size a chrome surface is offered; `reconcile` takes it
(`Tile::take_size`), since the layout says whether the pane shows a placard or a header now, and tries one there was no memory for again each time.
`drop_caches` trims the heap only while the account has left what the surface it is called for leaves.

**A warning comes first.** The session polls a watch on its account (`relief::Watch`) beside its other descriptors, behind the places' and before the
undelivered input's. `News::Short` drops the caches with nobody refused yet, and `News::Eased` begins the quick looks of the tiles and of the chrome. A watch that
cannot be read is dropped, since one that is polled and never read would spin the loop. A session that could not have one says so once and goes on.

The chrome waits in a `Relief` of its own (`ChromeSet::waits`), beside the tiles': a pane's header and its tile can both be short. `ChromeSet::look`
reads the account when it is time and says that the chrome is to be reconciled; `Relief::tried` then keeps apart a surface refused again at a look, which waits for more news, and one
refused by a pass that the layout asked for. Without it an empty pane stood without its placard, and so without `Open shell`, until something else moved the layout (audit round 7).
`RailBar::ensure` has the bottom rail say `NO MEMORY FOR THE TOP BAR` when that is why there is none, since without it Super+Shift+Q asks nobody.

`offers::answer` says what a tile's answer to an offer comes to (`Answer`), and `Relief::came` and `asked` what follows,
for an event and for a look. An offer outlives its refusal after `NoRoom`, and after `Map` for a size, which was accepted
and only not mapped (a page of room is asked for then). `Map` after a resume ends it, as the compositor did. A size
that a tile without pixels takes note of does not settle it: its resume is still on offer, the compositor makes no
other, and `needs` has it asked for at the new size. `Busy` on an event settles nothing for the same reason: it may be a size that
another overtook, and what the tile waits for its pixels. `Busy` in a look does, since there it was the offer itself.

A new terminal waits as `Ask::Open`, with nothing started and its pane empty. `open_tile` is called by `reconcile` the
first time and by the looks after that; `reconcile` only corrects the size, and drops the ask when the pane is gone,
filled or hidden. So the looks come behind it in the loop. `open_tile` reads the room before it mints the claim, which would
reserve the pane and keep its workspace from vanishing. `ChromeSet::reconcile` makes no placard for such a pane (`opening`). When no look is left
`refuse_tile` tells the user, closes the pane and puts it in `closed`, if the pane still gives a claim: it may have been
filled, or be another program's. Such a pane goes into `not_ours`, and has to give a claim before it is waited for again; one of another
principal (`may_be_ours`, by `pane/<id>/owner`) is never waited for. The session does not end with its last tile while `opening` names a pane (below), and with no tile left `open_tile`
makes the surface at `UNSIZED`: the console's surface has come forward beside the pane, and the size follows when the display is the session's again (`sized`). The same is done when the program cannot be
started: there the pane goes with its surface, and the user was not told (S29-511).

**The end of the session** is `tiles::when_none_is_left`. With no tile left and none waiting, the layout is read once more before the
loop ends (`Seen::Before`): a pane may have been split beside the last terminal since it was read, and `reconcile` opens it.
Only a pass that has just reconciled and still has nothing ends (`Seen::Now`), or one without a compositor to ask (`Seen::Nobody`). The same
holds when the last pane that waited for memory was given up. A pane that its splitter still holds gives no claim, and the session ends without it.
`ls-gfx-session.exp` splits a pane and exits the last shell in one line, until the exit was first once (not run yet).

`leaf_size` is the size a terminal is made at: `geometry`, or for a pane that shows its placard `body_of_placard` of
its `tagbar`, since the compositor carves no body there.

Host tests: `offers::tests` and `relief::tests`, one of them over random histories of an account that several programs share. In a guest
`ls-halcyon-relief.exp` runs a session in an account that `capacity-probe under` narrows, and `ls-halcyon-under-pressure.exp`
restarts the compositor under such a limit: every surface of the dead one is dropped before the first is asked for on the new one
(`session_gone`), so with room for no tile the session comes back whole and none waits. It also presses F10 while a tile waits, and
with 24 MiB left in the machine. `ls-halcyon-footprint.exp` sets no limit: it uses the session for 30 rounds and leaves it alone for
two minutes, and holds what the session has at rest, what it took at most and what the machine has free in the first five rounds
against the last five. At rest that is without the free room in this program's heap, which it says half a second after the trim behind a
closed tile, in the test build alone (`heap at rest with N tiles`): a small block that lives on at the heap's end keeps the room below it (S29-842). The three share `under-limit.tcl`, whose `room` leaves in the buffer all that the session says once the limit is there. On the Pi, on whole boots (2026-12-26), the first two passed; the last leg of the second,
F10 with 24 MiB left, needs a kernel whose pool is what is free (S29-543, corona/pool-free). All three passed there with that kernel,
with the first's leg `placard` and the second's leg `dark`, which are red with the programs from before their cures. The third's 30 rounds left the session
0 and 16 KiB more at rest in two runs, and what the kernel holds for it was the same to the KiB.
The first's legs `short` (the caches go at a warning) and `given` (a tile has its pixels once another program ended), and the second's `dark`,
where the picture comes by itself, passed on the Pi on 2026-12-26 (27722b6a2, joey without its probes). The slow look alone kept `given` green, so
nothing held the watch's half (audit round 10 A, F4). A tile that a slow look relieved is now said to be, `given` refuses that, and `little` has it: 6 MiB
come back of about 100, which changes no level. Not run yet: `given` as it is now, and `little`. The second's leg `pool` wants an image with joey's boot
probes, one of which gives michael the level imperium.

## A refusal the session lives through (2026-12-26, S29-518)

What the session leaves itself keeps its own heap going against its own pixels, and not against what others in the account
take. So it lays a ballast at the start (`ballast::parts_for` the display: `frame`, which is `bytes_for`, what a frame takes, a byte and a half a pixel and at least 2 MiB, S29-635 and S29-643, and `reader`, as much again and 2 MiB; [[sub-thyla-heap]] lives on it when the kernel refuses the heap, and no surface or program of the account can have it first, S29-636; a display of another size has it laid to that)
and looks at it once a pass, behind `evict_if_full`, where nothing is borrowed. `halcyond::ballast::Ballast` is the
state, without a clock or a system call of its own:

- *Used*: the caches go, the user is told, and each tile stops growing. `Tile::stop_growing` makes the bound of the history
  what it has, at least 64 KiB, and that of the images what they have; the oldest go as new ones come, and nothing goes when
  it begins (`Transcript::stand_still`: the open block keeps its cap until its next line). That bound is for the history alone; what a reader
  holds beside it counts against its share, and costs it nothing here (S29-821). It is taken anew (`stand_here`) when something went for a forget or a smaller share, so
  that does not come back while memory is short, and the blocks behind the one that was open have the cap of a history of that size (S29-822). No image is taken: the place
  service answers `ENOMEM`, in the middle of one too. It is said again in
  every pass while there is no ballast, for the tiles that came meanwhile.
- *Asked for again* in the next pass and after 10, 20, 40 ms and so on up to two seconds, or at once when the account's level
  falls, as soon as there is room for what it lacks (S29-647), or for what a frame's part lacks. It is *back* only when it is whole and the account has a frame's part left (`Ballast::beside`). The heap's own trims fill it too, and a whole one without
  that room is not back: the histories would grow at once by what the caches gave up.
- *Back*: the tiles have their share of the budget again.
- The user is told once of a shortage that comes and goes: not of a ballast that had been back for under ten seconds.

Who may have how much of it `aside` decides, for the session's loop too (`aside::lay`, `aside::is_whole`): whole or else a frame's part, and nothing asked for that
the account says it has not, since each refusal wakes whoever watches it; before a refusal the heap puts what it has free into it, for a reader who has just left had some of it. The decisions are
methods of `Parts` over a trait, `Heap`, and tested against a heap that is four numbers.

Its second part is for one reader of a history (S29-819, 2026-12-30). `Tile::freeze` asks `aside::for_reader` for `reader_cost`, at least twice what the
still copy takes. The answer is an `aside::Room` when the ballast holds that beyond a frame's part, or was given what it lacks; it is held until the
copy is made and then gives the ballast its size again, so no other program has the bytes in between. Without room for all of
that `inspect::Rows::for_reader` takes the list of the rows, the longest of the copy, of what the heap has free (`aside::at_hand`), a hole that the last reader left, and asks for the rest. Without a room the tile stays in INS with
`NO MEMORY TO READ THE HISTORY`. The console's reader (`conview::Reader::new`) asks in the same way, and a late row whose block a reader shares
with `aside::for_row`, which leaves the whole ballast alone and gives nothing up. Text, what `ls` colours and a history at its cap of rows with one letter each fit (`a_reader_of_a_whole_display_fits_beyond_the_frame`);
a colour for each letter does not, nor a second reader when the first has taken too much.

The wait ends at once when the heap has used the ballast in the pass before it, so the session does not sleep
over it.

Three touches are not the heap's. Once the first tile is up, `memory::have_own` ([[sub-libthyla-rs]]) commits the next MiB of the stack and the variables, and reads each page
of the program's code and constants (`libthyla_rs::memory`, [[sub-libthyla-rs]]), if the account has room for that and for a frame's part more (`Ballast::beside`);
if not, it is asked for again when there is a ballast again or the level falls.

An image is held to `inlineaccum::ImageLimits`, worked out in every pass. `new` is for one whose header comes: the pane's share of the
working budget, at least 64 Kpx, but no more than its image cache keeps and than the account has room for with a frame's part left over; if
that is not 64 Kpx, none, and the program hears `ENOMEM`. `kept`, what every pane keeps, is for one that is finished. An image's own bytes
take of the room while they come, so held to `new` again the largest that fits was refused at its last byte (audit round 14).
Without a ballast both are 0, and one that is half here ends too. Both of an image's
allocations may be refused, the transfer's and the raster's, and that is `ENOMEM` as well.

What ends the session still: two refusals in one pass that want more than the ballast has. SHARED-MEMORY-ACCOUNTING 21
has the rest of what this does not cover. `ls-halcyon-ballast` is the scenario; on 2026-12-26 it ran on the Pi.
The host tests have a heap of their own, `short`: it refuses a thread its large blocks or its spare
memory when a test asks for that, and counts what a thread holds. It is a file, since the checkers in
`tools/` build these modules one by one, each `mod` with its path: a module that names a new
sibling has to be given it in every checker that builds it (`tools/test-host-checkers.sh` runs them).
Images with little memory left are asked for by `ls-halcyon-session-short`, in a session that login starts.

## Which tile the header's x leaves (2026-12-29)

`x` and the tile menu's Close act on every tile but the session's last
(HALCYON-INSTRUMENT 6.5; the operator's vote: a pane goes with its only tile
while others are open). `tiles::ends_the_session`, asked by `is_the_last`, says
which that is: the one terminal in the session's own map, the same map that
`when_none_is_left` ends the session by. It is asked at the press, when the
menu opens, and again when the running-close dialog resolves.

A tile leaves the map only when its surface's `TEV_CLOSE` is read, in a later
pass, and one pass works off every press that waits. So `close_pane` marks the
tile when the compositor takes the verb (`SessionTile::goes`), and a marked one
is not counted: of two presses on the x of the last two tiles the second is
refused. `surface_lost` takes the mark back, for that tile waits for a pane.

The layout file cannot answer it. The console's leaf stays hosted behind the
session, so the first workspace is listed with no tile of the session on it,
and a rule "another workspace is live" let the x of the last tile on workspace 2
log the person out. A program's own pane beside the last terminal is no
reason to close that terminal either: it would go with the session. A program's
own pane is not in the map, so its x always closes it.

`count` (a tile's place in its stack) is still what the header shows, and what
the console renderer goes by for its OWN tile, which leaves only out of a stack
(`main.rs`, by the layout as it is at the press, `session::tile_count`; other
panes on the console close by their x).
Super+Shift+Q asks nothing of this: `pending_close`'s third field is false for
it.

Witnesses: `tiles::only_the_sessions_one_terminal_is_protected`, the menu's
`the_tile_menu_offers_restart_and_close_by_state_and_skips_the_disabled`, and
`ls-halcyon-manual` 8b (a pane's only tile closes) and 17c (the last tile on
workspace 2, with workspace 1 listed, does not).

## Compositor gone: the console renderer re-attaches (December 15, M86 d)

In renderer mode (main.rs) a `TapError::Gone` from the console surface's event
stream, a reweave or a present drops every surface at once, the console's and
the chrome, menu, status and rail sets' (each set is re-made empty on the dead
ring), before the kernel's orphan reaper takes their mappings 2 s later. While
no compositor is attached the loop waits on the console drain and the place
channel until the next try is due, drains the console into the transcript and
serves the place channel (`serve_places`, the step both paths share), and
tries on libtapestry's `Reattach` pace, bounded by the keeper's horizon (159
s): a new SQPOLL ring and the fullscreen console surface. On success the sets
are made on the new ring, the theme is pushed again, the size is adopted (the
layout cache dropped, the window size written) and a relayout and a repaint
are due. Past the horizon it exits 1; any other stream error exits as before.
The session's own re-attach is the section above. Both renderers end on presents that
fail without a break for 60 s (libtapestry's `PresentWatch`; in a session the watch is one
for all its tiles, and its end is a logout). No host test reaches the loop, and no
scenario runs this renderer across a restart: `ls-gpu-sever`'s console is aurora
([[sub-aurora]]), which shares the pace but not the code. The boot's first connect
is the same step (`connect_console`) on libtapestry's `FirstConnect`, which waits
out an absence to the same horizon, because joey may start the renderer while the
keeper brings a compositor back.

## No tick re-runs a pass: the pre-block check (November 18, vote 144, round 48)

FRAME is opt-in (TAPESTRY 18.4) and halcyond arms none, so nothing wakes it
15-60 times a second any more. Two things that tick had been covering for
now get a pass of their own, in both loops, just before the unified poll
blocks. (1) A stranded event: every surface's `poll_event` pumps the one
shared ring, so a later pump in the pass (the chrome, the bar, the rail, or
the console poll at the top of the console loop) can file an event for a
surface the pass already drained, and the ring fd no longer shows it --
`EventRing::take_stranded` ([[sub-libtapestry]]) reports it. (2) An owed
notice: a rail action or a menu choice can `notify` after the bar's
`refresh` ran; `StatusBar::notice_owed` compares a sequence `notify` bumps
with the value `refresh` last saw. The session loop `continue`s; the console
loop polls with timeout 0. Both are gated on the bar being announced (before
that `refresh` never runs, and the check would spin), and both clear on the
pass they cause, so neither can spin. Found by round 48 (F1 P2, F2 P3).

## Modal status presentation

`modeview` supplies five labels and opaque Nora-compatible palette roles for
both legacy and Instrument status painters. Each painter reserves the maximum
label width across all five modes so mode transitions do not move adjacent
slots. Context gives way to the chip: long legacy notices are truncated to
half the bar, Instrument host labels to one third. Labels use contrasting
black/white ink; this brightness rule is not a measured accessibility guarantee.

The session derives its transcript states from the focused leaf: Normal without
an anchor is NOR, Normal with an anchor is VIS. Otherwise the chip shows what
the program in the pane's foreground reports, and APP without a report. The
service's owner thread keeps the reports (`controllers`); at the end of each pass
it puts `Controllers::modes` into the shared mailbox and notifies the session
when the table is another than before. `PanePlaceServer::reported(leaf)` reads it
by the pane's present incarnation. The words "read only" stand left of the chip,
whose width does not change; the painters drop them where they have no room. A
program with tiles of its own has no pane in the table. The compositor says which leaf
has the focus and whose it is (FocusGained); `Controllers::own_focus` keeps that one
pair and `modes` adds the report of the program it names (`Modes::of_own`).
`reported(leaf)` asks there for a leaf that no route of the session's has, so the chip
follows the layout as well as the notice, whichever comes first.
No application identity/title or alternate-screen guess produces INS/CMD.
The report's label is kept and not shown: a pane's program is named beside it
already. Menus preserve the transcript base mode. The existing
fullscreen and SAK chrome policies are unchanged. Status diagnostics include
mode/slot coordinates, keyed on actual mode transitions rather than every paint.
Validation:558 host tests, native CI build/CPU1 boot1830/1830, and
`ls-halcyon-modes` plus the Lantern graphical regression at1280x800. Host
painter cases cover both profiles at100/200percent and800/1280pixel widths;
this is not native800x720 or Pi qualification.

## Hidden terminal pixel residency (October 4)

Terminal content uses the opt-in TAPESTRY-STORAGE lifecycle. Dormant tiles keep
jobs/transcripts and dirty state, consume output, and skip pixel, caret and
held-frame wake work. Resume maps fresh pixels and fully repaints before input
is forwarded. A refused reveal preserves the job and displays a bounded notice;
switch away/back retries. New-terminal admission failure also displays a notice.
No private heap or shared-map quota increase. Full-width16PTY/14controllerF10
and hidden-output/resize witnesses pass at1280x800; broader qualification and
actual failed-reveal notice capture remain open. See interaction status.

## Prepared application transaction integration

[[sub-halcyond-interaction-record]] owns fragmented HIN1 records and replay
lifetimes. [[sub-halcyond-service-wire]] exposes transport capacity and remaining
budget hooks. Their application dispatcher and HSC output barrier are not yet
active. Host Bindings retains foreground snapshots received on the ordered
compositor channel, including snapshots before the Bind decision. Lookup needs
remote success, a live exact route and the current desired host; retirement and
failed Bind discard observations. SAK retires controller contexts while keeping
the kernel terminal observer. Interaction::publish_on uses the observed binding
and foreground with freshly supplied Peer metadata and app context names. It
cannot infer app ownership from a path token or unacknowledged subject zero.

## Trusted terminal host handoff

The UI receives the one-shot binding locator from its sealed kaua-term child.
`PanePlaceServer::bind_host` captures the child PID and exact live Route under
the mailbox lock; it performs no compositor I/O. Missing routes refuse only
interaction registration, preserving the pane's terminal. Host metadata is a
fixed 32-entry desired table, pruned with route removal. It is not an application
registration endpoint and does not make a path token an authority credential.

The seat can move under any request `session_seat::Link` has in flight, so a refusal
re-samples and restores no authority (`seat_control::Participant`); a seat recovery
moves the generation ([[dec-2026-11-02-seat-failure-retires-generation]]), and a Join
refused for that reason must not end the session. A chord can also land during
session start, which is a wait and not a failure: a first Join it refuses samples
until the seat is normal and joins at the new generation
(`tools/interactive/ls-graphical-sak-start.exp`). Any other seat link error ends the
service. `paneplace` then exits the whole process if the member may owe a cancellation
(`Participant::may_owe`) or the service was published, because only process death
answers for a member the table holds (`tools/interactive/ls-graphical-sak-unread.exp`).
A member the table refused owes nothing, so its failure leaves the session running
without the service. So does a name that is refused after the Join, which every session gets that
`login` did not start (no `MAY_POST_SERVICE`): `leave_seat` retires the member, bounded at 4 s,
and only then says that there is no service. Until 2026-12-25 such a session ended there with
status 1 and no word (S29-530).
`session_seat::Link` dispatches Bind/Unbind through the already-preopened ordered
HIA channel on the dedicated service executor. Interaction supplies the shared
request sequence and transport slot. `hostbindings::Bindings` separately tracks
remote observer obligations: raw successful Bind requires cleanup even if the
local receipt became unusable. Cleanup precedes replacement on the same leaf;
ordered Retired before a late Decision cannot resurrect an observer. A refusal
is attempted at most once per normal seat generation. ENOENT confirms absence;
EPERM does not. Full tables retain old cleanup obligations and wait for room.

Seat suspension clears local controller authority while the compositor retains
its terminal observer. An enabled NORMAL snapshot restores Interaction's seat
generation. The independent HSC pump runs first; no console diagnostic is printed
by the service executor. Test counters cross the mailbox and print from the UI.
All-flight expiry closes the ordered channel before notifying terminal closure:
Channel field order drops/joins the ring before releasing its registered buffer.
A posted executor failure keeps the existing process-exit policy. A deliberately
stalled-lane runtime teardown experiment remains an activation requirement.

The desired table is bounded at 4096 bytes and the remote-obligation table at
4096 bytes by compile-time assertions; exact route storage remains bounded at
2048 bytes. No new connections, threads, syscalls or dynamic payload storage.
Focused host fixtures cover coalescing, exact metadata, full-table draining,
late success, retirement, refusal and suspension, including intended mutations.
Current measured native evidence and limits are in HALCYON-INTERACTION-STATUS
and work/oct3-hi-bindings. Public clipboard dispatch remains disabled.

## Pane route lifetimes

The fixed desired route table in paneroute allocates nonzero monotone local
incarnations. Re-registering a live pair is idempotent; live token retargeting
and duplicate leaves refuse. Coalescing remove/recreate cannot hide retirement,
even with identical token and leaf. Removal remains possible at capacity and
allocator exhaustion. The table has a 2048-byte compile-time metadata ceiling.

Media fids pin their route on the first walk into a token directory. Every
subsequent walk/clone, open, read, write and stat requires that exact lifetime;
stale operations return ENOENT and release a matching partial accumulator.
Clunk still works. Completions carry the incarnation and are rechecked at both
mailbox publication and UI drain. The service compares desired snapshots and
retires missing broker routes before consuming the next admission record.
No new authority, endpoint, connection capacity or dynamic payload allocation
is added. Public clipboard dispatch remains gated; see work/oct2-hi-routes and
HALCYON-INTERACTION-STATUS for measured verification and remaining adapters.

## Deferred output retirement

The common stream pump accepts explicit parked replies and exact-ticket resumption.
Media adapters continue to return immediate replies; publication still precedes
Rwrite. Stream cancellation discards unsent output/input, while partial output
permanently closes the connection. The interaction adapter must also retire its
own semantic/cache state before HSC acknowledgement. That adapter remains gated.

Interaction exposes drain_required even when a cancelled CHECK's expiry returns
no second app result. The transport owner must drain or close/join before reuse.
Current focused results are in HALCYON-INTERACTION-STATUS and
work/oct2-hi-replies; public clipboard dispatch remains disabled.

## Initial seat and control deadlines

Some(0) is the initial normal seat; only None removes membership. Both the
controller table and shared owner preserve that distinction. Seat revocation
retires scopes even when a later join carries the same generation.

While the seat is away from normal the compositor answers nothing, so neither kind of
deadline below runs out against it. `Interaction::age` gives an unreported flight its
full time back while the Link reads the seat parked and once more at the first pass
that reads it not parked, however long after the last parked pass that comes (the
owner runs on the seat's replies, never on a clock of the seat's), and `paneplace`'s bring-up loop
refreshes its 4 s and tells the thread waiting in `ServiceWorker::new` that it is
alive. Both stop at `seat_control::PARKED_CEILING_MS`, so a session that cannot start
still reaches login's console fallback. A stopping owner's flight keeps aging. No
guest witness drives a flight through an episode: nothing in the tree starts one
there, and the host test covers `age`.

Every shared-owner request carries the existing 30-second admission allowance.
Expiry of host control or publication returns one failure without freeing its
transport slot. Provisional publication is retired, and exact late completion
only drains. Completion checks time independently of the timer pass. Clock
regression fails closed; deadline overflow is refused before mutation. Confirmed
channel closure retires modes/transfers and permanently disables that owner.
The runtime adapter must close/join the real channel before notifying closure;
these pure transitions alone do not implement I/O teardown or public dispatch.

507 host tests, 63 owner cases with 15 intended counterexamples and 37 controller
cases with eight counterexamples pass; guest Halcyon/probe compile. Native results
and limits are recorded in the interaction status. No clipboard activation is
claimed. Review is single-agent and the October 2 gate waiver still applies.

## Local ordered-stream progress

The ordered exchange exposes runnable local work: a deliverable retained record
or a read/write needing submission. The service folds this into its poll timeout,
so consuming a record rearms the channel without waiting for an unrelated seat
State timeout. Pending I/O and decisions awaiting their write CQE do not spin.
HSC remains first in the executor pass; no extra timer or authority is introduced.

## Ordered ownership consumption

The session service owns an HIO1 channel alongside independent HSC cancellation.
HSC pumps first. Ordered terminal/focus/retirement records resolve leaf plus
binding to an exact local controller route; stale bindings cannot retire a
replacement. Reset retires payload/controller state without adding seat membership.
Stream faults take the existing posted-service fatal exit. Public application
registration and decision dispatch remain disabled pending reply retirement,
control deadlines and the complete resource ledger. See the interaction status
for native evidence and the remaining modal/clipboard work.

## Shared interaction execution owner (October 2)

The session's HSC Link now holds `Interaction`: the existing controller table
and Broker with one request sequence and one in-flight transport slot. Local
cancellation does not permit reuse until the exact completion drains. Bind
tracks route incarnation before an entry exists; host Unbind retires local
transfers before sending. CHECK refuses zero focus epochs. Seat transitions
retire both subsystems before HSC acknowledgement; a late reply cannot recreate
authority even after restoration. Focus loss alone retains the mode record and
the earliest Get/Commit boundary. Combined inline metadata is at most 18 KiB;
the guarded service stack is 128 KiB, with peak usage not measured here.

499 host tests, 49 actual-source schedules, nine owner mutants and no_std guest
binary check pass; the existing 37-test/eight-mutant controller gate also passes.
The native probe includes the same owner modules; its initial missing-import
build failure is retained. The corrected full image passes CPU1 1830/1830 and
physical F10 SAK in 89.07s, with inspected 1280x800 screenshots. Its controller
table is empty while app dispatch is off: populated cancellation remains host
evidence. Limits and artifacts are in the phase status and `work/oct2-hi-owner/`.
Single-agent review only.

HIA application dispatch stays idle, and the public endpoint stays disabled.
Ordered authenticated event delivery, control/publication timeout teardown,
partial application replies, total resource accounting and clients remain owed.

## Controller lifecycle core (October 2)

`controllers` is a pure terminal adapter core, now held by the
service executor through Interaction. It reserves 32 entries and at most one pending publication,
with no heap allocation and a compile-time 16 KiB metadata ceiling. A host
Terminal record carries exact local route incarnation, leaf, observer binding,
foreground epoch, context and epoch. Peer carries a freshly sampled connection
incarnation, live process stripes and principal; neither is decoded authority.

Prepare burns a monotone controller generation and emits HIA Publish. Exact
successful receipt, normal seat/foreground and fresh matching peer are required
before authority lookup succeeds. Refusal retires that provisional entry;
wrong/old requests cannot consume another entry. The eventual channel owner
must serialize all HIA operations with one sequence and retain borrowed storage
through cancellation. This core neither opens descriptors nor performs kernel
checks. Each clipboard admission still uses the existing compositor CHECK.

A program with a tile of its own comes in by `own/interaction` (`paneroute::Door`:
a pane's route or `Own`, pinned to the connection by its first open). `prepare_own`
emits BindOwner in Publish's place, with no host binding before it and nothing to
unbind after. Its entry's route key is leaf 0 with the binding for incarnation, and
the binding is made from the controller generation, so neither returns. A process is
registered so once at a time; whether it has a tile is the compositor's to say, at
BindOwner and at each CHECK. No pane's end touches it: Retired does.

Mode records contain a 64-byte inline UTF-8 label, readonly bit, mode and strictly
increasing sequence. Invalid reports preserve prior state. Presentation selects
an exact focused route; unknown/pending owners return no report. Retirement
invokes a synchronous callback with the old broker Owner. Both foreground epoch
and nominated subject are checked, because an ACK can replace a nomination at
the same epoch. Seat restoration never resurrects old scopes. Focus-only changes
retain registration and use the broker's separate ordered admission boundary.

Verification: 487 host tests; 37 combined actual-source schedules including 11
controller cases; eight named mutants; no_std guest library compile. Evidence
and self-review: `work/oct2-hi-controllers/`. Runtime event delivery, dispatch,
reply retirement, clients and the aggregate resource ledger remain activation
prerequisites; no new graphical result is claimed. The operator-approved visual
direction is now accent-filled chips and proportional NOR/VIS background blocks
with contrasting text, plus an INS bar; native implementation is still owed.

## Clipboard seat-ordering seam

The session media service now runs on one dedicated `ServiceWorker`, replacing
its readiness-only worker. It owns the two protocol connections, Broker, idle
HIA channel and independent HSC cancellation lane. UI commands are a fixed
32-route desired-state table plus budgets; results are two moved raster slots.
No mutable transport/graphics buffer is lent between owners. Exact routing
tokens survive to publication, which precedes the client's successful Rwrite.
A leaf reused under a new token cannot consume an old completion.

The HSC link applies local cancellation before exact-generation/revision ACK.
The broker is empty because the public application clipboard adapter is still
disabled. Future application reply queues must be cancelled/retired before ACK;
the current empty-owner test is not proof for that unfinished adapter.
Independent progress, physical F10 while GPU/present are parked, bounded refusal,
media delivery without UI service, posted-process failure/repost and graphical
regressions are recorded in HALCYON-INTERACTION-STATUS. Lictor still owns all
trusted display/input. No new kernel role or syscall is introduced.

## Pending clipboard admission (October 1)

`clipbroker` owns the Clipboard and one pending compositor decision. Routing
supplies authenticated Authority and an exact connection/fid-incarnation/request
Target; these are not peer-decoded credentials. Get pins bytes and Commit
validates the upload and generation before CHECK. A matching reply consumes
that pending action once. Wrong/late/duplicate replies cannot authorize a new
action. The 30-second deadline joins the payload store's next deadline.

Ordered focus-loss epochs cancel Begin and unprepared writes. Get/Commit keep
the earliest loss boundary and may finish only with a receipt that precedes it;
later returned focus cannot revive them. A read already admitted can finish
after focus changes. Controller loss, peer disconnect, exact cancellation and
trusted-seat generation changes release pending tickets; SAK cancels all
transfers, retaining only the committed clipboard value. Public service
activation still requires peer/controller binding and delivery of ordered
revocation/seat notifications to this owner. Native probe success does not
mean an application clipboard endpoint is enabled.

## Terminal observer registration (October 1)

The session accepts one binding announcement from its sealed Kaua child (and
one more per `Rebind`, below) and
registers it with the actual child PID, leaf and owning Tapestry connection.
Duplicate announcements retire the terminal.

A compositor's death retires every binding it observed (kernel/pts.c), so
after a re-attach no tile's binding is live (vote M101,
COMPOSITOR-SUPERVISION section 10 item 4). The rekey drops every host
binding, and each tile's host is sent a `Rebind` down record
(`DownQueue::push_rebind`: never dropped, ahead of keys, a waiting one absorbs
a second). The host binds afresh against the new compositor and announces as
at spawn. Each opens its own connection to `/srv/tapestry` to do it, and
[[sub-tapestryd]] refuses a ninth, so `rebinds::Rebinds` asks one terminal at a time: the next on the
announcement, or after 1 s, a silent one again after the rest, three asks in all
(host tests `one_terminal_is_asked_at_a_time_and_an_answer_brings_the_next`,
`a_silent_terminal_is_asked_three_times_and_then_said` and
`a_late_answer_counts_and_a_terminal_gone_is_not_asked`; five mutants, each red). `hostbindings::Announces` counts what a host may still announce:
one at spawn and one per `Rebind` queued. The newest of a route's own host stands
(`Desired::announce`), because a second compositor death can come before the answer to
the first `Rebind`; the lane unbinds the one it replaces first. Another process never
replaces it, and any other announcement retires the
terminal. Host tests `a_rebind_waits_once_and_goes_ahead_of_later_keys` and
`a_host_announces_once_at_spawn_and_once_per_rebind`, the latter also a
`tools/test-host-bindings.py` counterexample (`unowed-announcement`). Refusal leaves ordinary input
alive without interaction authority. This one-time synchronous setup does not
nominate an app. The pure asynchronous broker and native channel are implemented; application
nomination, session notification wiring, clipboard activation and the mode
widget remain unfinished.


## October 1 integration verification

Qualified Main/Aux are composed with the owned PollWorker/Stream service:
nonblocking acceptance and principal admission precede connection publication;
watch retirement precedes reuse; buffered work remains runnable; failed service
publication still ends the poster. Aux's limit read and Quiet counters preserve
that ownership path. Tokens route same-principal media; they do not authorize
foreground clipboard access. No live clipboard endpoint is enabled.

The combined tree passes the full 2275-test Mac host gate, 1830-test boot,
native observer/readiness/service-wire, graphical media/Lantern/manual, three
F10 SAK scenarios at 1280x800, and all 50 default/UBSan SMP boots with no failure
classifications. One ignored Haul and 69 stranded libutopia host tests remain;
no new Pi hardware, Linux host or minimum-display qualification is claimed.
The review is single-agent. Evidence: `work/oct1-reconciliation/` and
`docs/HALCYON-INTERACTION-STATUS.md`.


## Purpose

`halcyond` is the rich-transcript console renderer -- the first inhabitant of
the HALCYON.md process architecture, "the only place that thinks". It owns the
transcript state, the Beacon parse ([[sub-beacon]]), the SGR subset, layout,
the fontdue rasterizer + atlas cache, the paper-light stylesheet, and the
per-frame **cartoon** display list ([[sub-cartoon]]) that an in-process CPU
executor weaves into a [[sub-libtapestry]] surface. It is the format-fuzz
frontier for the display: every byte it renders is untrusted app output.

## Native integration update (October 3)

The nondefault interaction-qualification build dispatches HIN1 operations through
Link/Interaction; see HALCYON-INTERACTION-STATUS for current qualification.
It samples peers per frame and receipt, retires application connections before
HSC ACK, and enforces the 32/2/4 pool. The image residual reserves protocol,
clipboard and native metadata separately from media. Deadline polling uses the
earliest transfer/admission/handshake expiry. Full pressure/activation remains
HI1-R24; modal/editor clients are not delivered by this adapter alone.

## Qualification allocation accounting (October 4)

The opt-in interaction build logs native Conn/Link/Shared/Pool sizes and slot
count when its protocol owner starts. Link exposes its fixed size separately
from retained payloads. The startup heap number is process-wide and precedes
Link construction; it is not a worker peak. These diagnostics support HI1-R24's
still-open complete ledger. They do not change quotas or activate interaction
in normal builds. Existing full-size pressure reaches the shared-map ceiling;
see the unratified HALCYON-HIDDEN-WEAVE-REVIEW scope proposal.

## Saturated listener progress (October 4)

The service continues polling and accepting its listener while all native slots
are occupied. One excess endpoint per pass is closed before Conn or buffer
allocation; it cannot wait indefinitely for an admitted peer to disconnect.
Existing peers keep their allocations and rotating work budget. HSC is still
processed first. The listener is omitted only while the service is stopping.
The native service-capacity fixture proves the old blocked attach, prompt
refusal with two media peers retained, and three waves of close/reuse.

## Contract

**Two roles, selected at startup by a `--session` operand.**

- **The joey-spawned console renderer** (the default; the G-4 slot,
  `T_SPAWN_PERM_CONSOLE_RENDERER`) is chosen when `/lib/halcyon/renderer` reads
  `halcyond` -- anything else (absent, short read, unknown token) fail-safes to
  [[sub-aurora]]. It opens the `/dev/cons` drain/feed/consctl trio, holds the
  console-renderer role, advertises `beacon rich` on consctl, and weaves the
  `/dev/cons` transcript.
- **The login-spawned per-user session compositor** (`--session`, KT-1.5d-1a)
  is spawned AS the authenticated user (identity only -- no `CAP_SET_IDENTITY`,
  no renderer perm; login's is the only identity stamp), selected by
  `/lib/halcyon/session` reading `on`. It holds NO console-renderer role,
  connects to the system tapestryd as an ordinary-user `Actor::Session`,
  presents a fullscreen surface, and hosts the session's terminals as
  [[sub-kaua-term]] processes it spawns as itself.

The public data surface is the file-walk bias (no custom read verb): the
console trio; on `/srv/tapestry` the `layout` file (visible leaves), `pane/<id>/
{tagbar,tag,status,geometry,claim}`, and `ctl` (`display W H`). Levers:
`/lib/halcyon/renderer` (joey's system-renderer choice) and
`/lib/halcyon/session` (login's per-user choice) -- both one-token, fail-safe.

## Prepared connection admission

The pure library exports `servicepool`, owned by [[sub-halcyond-service-wire]].
It reserves controller/media/handshake capacity and retains retiring quotas until
watch reclamation. No production adapter calls it yet: session media keeps two
connections and clipboard remains unavailable. Capacity checks cannot replace
kernel host ownership or ordered Tapestry focus admission.

## Mechanism

### Session clipboard storage (HI-1b; no live endpoint yet)

`clipboard::Clipboard` is the pure storage half. Its nonzero session generation
must be freshly chosen by the future session broker. `Owner` combines the
broker's authenticated connection identity with the issued controller/context
scope; it is not taken on trust from request bytes. Exact owner equality gates
chunks, cancellation and admission completion. One transfer per controller is
shared across its contexts, and each session has two write slots and two read
slots. The current value plus these four slots conservatively reserve at most
5 MiB payload. Capacity, not written length, is counted; shared read buffers may
be counted twice. This is the storage ledger only: connection buffers and the
complete 7.375 MiB service ledger remain an adapter obligation.

BeginCopy follows a successful broker focus check. It reserves the full declared
capacity before returning a transfer. Contiguous nonempty chunks cannot exceed
16 KiB or the declared extent. `prepare_commit` requires full canonical UTF-8,
compares the expected generation and serializes all pending commits. Its ticket
freezes staging before the broker asks for authoritative focus admission.
`publish` consumes that ticket, checks its lifetime and moves the preallocated
immutable buffer into the current value without allocation or text scanning.
Generation exhaustion refuses rather than wrapping. Cancellation cannot undo an
already published value. Source exit retains the current value.

Get pins the current `Rc<Vec<u8>>` before the focus request; the pending read is
unreadable until its matching ticket is admitted. Later copies cannot mix its
bytes or alter its generation. Admitted reads can finish after focus loss;
unfinished writes are cancelled by the ordered focus-loss callback. Peer/context
loss and trusted-seat takeover cancel pending and admitted transfers, making
late tickets stale. The future adapter must serialize those callbacks with
Tapestry replies; these pure methods neither authenticate focus nor prove that
integration. They are not connected to the pane service yet.

Thirty-second idle and 120-second absolute deadlines use monotonic milliseconds.
`next_deadline` integrates with an event-loop timeout without a polling timer.
An operation that observes expiry returns Timeout and retires its slot; an ID
already reaped by `expire` is Gone. Wrong owner is Denied, generation mismatch
Conflict, pool/identifier exhaustion Busy, malformed offsets/text Invalid,
oversize input TooLarge, and refused payload reservation NoMemory. Chunk and
read failures leave contents untouched and do not refresh deadlines. The fixed
slot arrays, transfer metadata and bounded Rc control blocks do not grow with
traffic; the final adapter must include their sizes in its metadata ledger.

### lib is the brain, bin is the body

lib+bin from birth (the H-2a lesson: a no_std bin's tests are dormant). The
LIB is pure logic over injected bytes -- zero syscalls, host-tested
(`cargo test -p halcyond --lib --no-default-features`); the BIN
(`required-features = ["guest"]`) owns the syscalls, the Surface, and the event
loop. The `test-mode` feature (default on) gates the renderer's test levers
(the `#wedge` internal verb -- THE GATE's wedged-owner proof). The production
build (`TEST_LEVERS=n`, vote 136) compiles it out; a test-mode halcyond says
`halcyond: test levers compiled in` at startup, ahead of the session branch so
both renderer paths say it, and build.sh's verdict keys on that text in the
binary ([[sub-substrate-build]]). Each bin module
(`chromeset` / `menuset` / `statusset` / `session` / `main`) is the syscalling
twin of a lib module and nothing else (the H-3b-4 split: both halves in the lib
broke the host-test build).

### The latency record (test builds)

`test-mode` also feeds `latency.rs` (lib; compiled only for host tests and
test-mode builds, `#[cfg(any(test, feature = "test-mode"))]`; host-tested with
its own mutants) from the session loop, so a test build records rendering and
input latency instead of a still image being called smooth (HALCYON-INTERACTION
12; AS-4f). A BURST opens at the first key a tile's input queue accepts
(`queue_key` returns whether it took the key; a refused key counts `dropped`; the
menu's command text is not a key) and nothing else opens one, so the record adds
no wake to an idle session. The burst ends once no key or answer has come for
600 ms AND no tile that took one of its keys (`lat_took`) has presented new
program output for 2 s, with no first unanswered key still owed and no taken key
still in halcyond's down queue; 5 s after the last of those events whatever is
owed or queued; or 30 s after it opened (`cut=1`, only when it had not already
quieted). Per tile the first unanswered key is stamped (the record counts open
stamps itself, so a tile that leaves mid-burst still counts as owed); the
program's next output (`Ingested::Live`) marks it echoed and the tile's next
successful present answers it: `first-output`, from the key entering the queue to
that present. That output may answer an OLDER key, so under a backlog
first-output is a lower bound, not input latency. `settle` is the burst's last key
to the present after the last program output on a tile that took its keys: when
the screen caught up with everything typed, backlog included, as long as the
program never paused longer than 2 s mid-backlog -- a longer pause ends the burst,
later output is outside the record, and settle is then a lower bound. Output on a
tile that took no key neither extends a burst nor counts. Every tile render +
present while a burst is open is a frame sample (chrome, status and rail presents
are not); busy is the wait's return to the next wait; wakes count the wait's
returns. `owed-tiles` counts open stamps and `queued-tiles` the tiles still
holding a taken key; a key riding behind an answered one is not checked one by
one. The line:
`halcyond: latency: keys= dropped= answered= owed-tiles= queued-tiles= first-output-us p50= p99= max= settle-us= frames= frame-us p50= p99= max= busy-max-us= wakes= span-ms= cut= over=`.
Before it, in the same console write, stands the split: every frame's render
(pixels) and present (the compositor's write) apart, and the legs of the slowest
first output and of the slowest frame. An output's legs are `queue` (until halcyond's
queue to the program emptied), `echo` (until the program's next output was read),
`wait` (until the answering frame began), `render` and `present`; a leg whose marks
are missing or out of order reads `-` (an older key's output can come before the
queue empties). The line:
`halcyond: latency split: render-us p50= p99= max= present-us p50= p99= max= slowest-output us= nth= at-ms= queue= echo= wait= render= present= slowest-frame us= at-ms= render= present=`.
While a burst is open its end is folded into the loop's wait, the only change the
record makes to the loop. The segment measured starts when halcyond queues the
key: tapestryd's routing from the device is outside it, and an event can sit
unread across the tail of one busy stretch and the head of the next (at most
twice busy-max). A device-side stamp would need a timestamp in the tevent, whose
`tick` is the display clock on a version-pinned wire (TAPESTRY 18.4).

Two wake tallies say why halcyond's threads woke, counting only wakes that came
anyway (neither adds a deadline). The session loop's (`IdleTally`, the UI thread,
while no burst is open): iterations, how long each wait was armed for (`long` 1 s
or more or unbounded -- the minute clock is always folded in, so a wait is never
unbounded today -- `short` under 50 ms), poll returns by cause (timeout, the ring,
an up-pipe, anything else), `bare` ring wakes after which no tile event was drained
(the chrome, status and rail surfaces share the ring and are not counted by kind),
the tile surface events drained (`events`, `kinds` naming the first four with
counts) and tile presents: `halcyond: idle wakes: polls= ms= ... said=`, said after
1000 polls (`said=polls`), at the first poll 5 s into a stretch (`said=time`), and
when a burst ends the stretch (`said=burst`, said after that burst's own line, so its
console write is not inside the burst it describes). The
service worker's (`OwnerTally`, the place service's owner thread in
`paneplace.rs`, always): waits armed zero (something runnable) / short / long,
timeouts, and which entries were ready (control, seat, admission, listener, a
connection): `halcyond: owner wakes: polls= ms= ...`, on the same cadence. The
other idle half is outside halcyond: `kaua-term-probe --paste-latency wakes` reads
`/proc/<pid>/sched` in one read (the kernel renders it afresh per read and commits
whole rows only, so the probe drops a file whose rows do not match its `threads:`
count, and a pid whose `name:` changed) around a silent window and says each
process's and each waking thread's dispatches -- only for processes the session
user may read (owner or CAP_HOSTOWNER: halcyond and the panes' programs, not
tapestryd or the system services, which it counts as `skipped`).
`ls-halcyon-paste-latency` runs both on the paste image and on a control image
without the interaction work (checked against halcyond's own interaction line),
says every number as an `LS-CI RECORD:` line in the transcript (lc_step reaches
only the steps file), gives every wait one deadline fixed when it starts, and
fails only on a record that is missing or does not add up (a burst without its split,
or a split naming another maximum than the burst's line, included). A command typed just
before a judged burst has its own burst line seen through first, so the two cannot
merge (they did under a 150 ms per-key stall: one 114-key burst). Its ut paste checks the
content end to end: the probe's `mark` line is typed first, the 4,000-capital
paste and forty keys follow in one burst, and Enter runs `mark`, which requires
every typed key in order plus the whole paste and says after how many keys the
paste landed. Its runs (2026-11-17: 8fe41cb57, 6a2dda6d6, 550564b07, e6e723cf9)
measured typing at a first output p50 of 2.4-3.5 ms in both images, 10.2 ms under the
4,000-byte ut paste (settle 84.5 ms), and an idle halcyond at 88-141 dispatches a
second over its two threads in both images: the
UI thread ~70 polls a second, ~60 of them a TEV_FRAME on a tile surface that it
drops (tapestryd ticks every visible surface, at 15 Hz once the console is
quiet), and the service worker ~46-57 a second, nearly all on its control channel
plus the seat at ~8 a second (owner tallies, 550564b07; OPEN-BUGS
2026-11-17T11:10Z). The control wakes were `take_completed`'s: the session loop
calls it on every pass, and it woke the owner every time. It now wakes the owner
only when it freed a completion slot (a dropped stale-route image frees one too),
the one mailbox change it makes that the owner's admission reads; every other
mailbox write already wakes the owner itself (routes, hosts, a changed budget).
Measured after the change (q-ow1 on 8352efe6f): the owner's control wakes fell
from 88-90% of its polls to 0-1%, and an idle halcyond from ~110-140 to 60-75
dispatches a second; what remains is the UI thread's frame ticks and the seat's
~8 a second. A typing outlier first seen after it does not follow it: ten
interleaved rounds against its base (q-ow3) had typing samples past 15 ms in 0 of
10 runs with it and 1 of 10 without, and the slow frames on both sides were slow
presents -- time inside the synchronous write to tapestryd, not halcyond's.

### The console data flow

```
/dev/consdrain --bytes--> Transcript::feed  (wire::parse beacon + the VT scan)
  -> blocks (cells + styles + objs + tables)
  -> LaidBlock (layout_block, cached by block id)
  -> Cartoon (render_block)  --cartoon::execute-->  surf.pixels()  --present-->
```

Input: `TEV_KEY` -> (Insert) `kaua_term::key::key_bytes` -> `/dev/consfeed` with the held-feed
discipline; (Normal) the selection state.

### The session compositor (`--session`; KT-1.5d + the KT-1 audit)

`session::run` connects to `/srv/tapestry`, takes a fullscreen surface
(`EventRing::connect_sqpoll` + `Surface::fullscreen_on` + first-present-before-
wait), and hosts one [[sub-kaua-term]] + content Surface + `Tile` per compositor
leaf, keyed by leaf id, reconciled off the `layout` file each relayout (which panes
get a new one says `tiles::plan_tiles`, host-tested; none is ended there). The loop reconciles / renders / waits
on ONE `poll { ring.poll_fd() | up_0..up_N }` / ingests each readable tile /
routes input to the focused tile for free (tapestryd delivers `TEV_KEY` only to
the focused surface) / resizes / contains a tile's death / logs out when the last
tile is gone.

**The declaration is the display handoff (the KT-1 audit reshaped this).**
Before its first surface the compositor writes `session on` via
`EventRing::global_ctl` on the conn every tile surface shares: that ACT, not its
principal, backgrounds the console renderer. The seat is held by a conn WHILE IT
HOSTS -- an idle declaration is taken over by anyone; a holder with live tiles
keeps it against every newcomer. A refusal (E_BUSY held seat / E_PERM non-session
principal) is retried `DECLARE_TRIES` (40 x 25 ms) and then TOLERATED: the
session runs UNDECLARED beside the console rather than exiting (login treats
halcyond's exit as logout, so exiting would re-prompt the seat forever --
`seam-login-halcyond-fallback`). Once the first surface hosts, `connect`
re-writes `session on` and takes THAT verdict as `declared`.

**The session publishes its palette to `/env/HALCYON_PALETTE` (s7a-3).** Beside
the `/env/HALCYON_SESSION` marker, at session start and before the first tile
spawn, the compositor writes `libhalcyon::theme::daylight_env_palette()` -- the
Daylight roles as `role=RRGGBB` text ([[abi-halcyon-palette]]) -- to
`/env/HALCYON_PALETTE`. A tile's hosted program (nora) inherits it via `/env` and
adopts it, so an editor in a session tile follows the session theme instead of
painting a hardcoded palette on the Daylight ground. Best-effort by design: the
write failing just leaves the value unset, and a hosted program keeps its own
default ([[sub-nora-host]]).

**Death containment (14.11.10).** A clean `Control::Exit(0)` CLOSES the leaf (a
`close` layout verb) and reaps the tile; a `WireError` / non-clean exit /
abnormal EOF (a crash of the isolated parser) FREEZES the tile as an affordance
(last frame held, pipe skipped, `kaua-term` killed), reaped when the user closes
the leaf. Neither ends the environment. A `closed` leaf-id set is the permanent
respawn guard (leaf ids never reuse).

### The tile model (the untrusted record stream)

`tile.rs` holds one `Tile` per leaf: a live grid (`grid.rs`) + a scrollback
`Transcript`, separate because the grid spans zone boundaries. `Tile::apply`
dispatches: `CellDiff` -> the grid; `ScrollOff` -> `Transcript::push_scrolled_
rows`; `Control(Osc1936Raw)` -> `Transcript::feed` (the SAME Beacon parser the
console uses -- the format-fuzz surface stays ONE audited parser, not N);
`Control(Title/Exit/Bell)` -> tile fields; `Mode` -> the render mode. A tile is
untrusted (14.11.12): a producer's out-of-bounds `CellDiff` write is DROPPED in
`grid.rs` and the cursor clamped on read, so a hostile `kaua-term` cannot index
past the buffer. `Tile::render` composes alt-screen (the live grid alone, still
the mono `paint_grid`) or normal.

**The normal-screen tail is now PROPORTIONAL (PL-3/PL-4), not the mono grid.**
The live grid carries its soft-wrap state (PL-4a), `Transcript::live_block`
joins the soft-wrapped grid rows into logical lines (PL-4b-i), and the normal
render lays them through `live_block -> lay -> render_block` --
retiring the mono `paint_grid` tail there (it survives only on the alt screen).
So the tail flows in the same proportional layout as scrollback, with a
char-index caret, proportional selection banding, and obj underline. The
untrusted-drop discipline is unchanged -- the OOB clamp lives in `grid.rs`,
below the layout swap. `paint_grid` remains for the alt screen and for the
repainting-TUI case; `main.rs`'s console renderer is untouched (it drives the
`Transcript` run path, not this one).

**A whole-screen erase pins the view (TC-1, HALCYON 14.13).** The tail is laid
only through its content rows and the view is bottom-anchored, so after a clear a
tile with history showed that history filling the view above a short tail: the
operator's "lantern doesn't clear" (2026-09-24), and `clear` broken the same
way. The producer now reports the erase as `Control::ScreenErased`, after the
erased rows (an ordinary `ScrollOff`, so the history keeps them) and the blank
(a `CellDiff`). `apply_control` sets the tile's `pinned` latch on it in NORMAL
mode only -- an erase claimed on the alt screen is ignored, whatever the
untrusted producer says -- and the repaint behind any `ScrollOff` clears it, because
output has filled the screen. Until that repaint a view at the end shows the page as
it was painted (`whole`), or what the clear took away would be back for a frame. Not in
Normal mode: there the page is without the rows that left for that frame, for its cursor
counts the rows that are here. A
`Mode` flip leaves the latch, so `clear`, then an editor, then back
still shows the pinned screen. While pinned, and only when there is history,
`render` puts a `pad_top` gap between the history and the tail and floors the
content height at `viewh + total` INSIDE the lane loop, so the overflow decision
sees it: the history ends at the view's top edge, the tail sits under its own top
padding where a fresh tile's does, the history is reachable by scrolling up, and
the floor is exact whatever the metrics or the padding. The gap rides through
`natural`, the walk and `live_laid` (TC-1a audit F2: the
first cut ended the history AT the tail, so its last `pad_top` pixels -- a whole
line on Instrument -- showed above the slide). It is the
only way the tile learns of a clear; blank cells are never read as one.

**A synchronized frame holds the tile's paint, and nothing else (FL-1, HALCYON
14.3).** `Tile.hold` (`vt::FrameHold`, [[sub-lib-vt]]) follows the program's
frame: `apply_control` opens it on `SyncBegin`, closes it on `SyncEnd` and cuts
it on `Exit`. Every record still applies as it arrives, so the seam's ordering
contracts, the pin above among them, are untouched. The session's render step
skips a tile whose paint is due while `hold.holds(now)` says wait, leaving it
dirty; a skipped tile is not a present, so it counts neither toward the "session
up" witness nor toward the present-failure limit. A gone child's tile (`exit`
set, which also covers a crash that sent no `Exit`) never waits. Only that tile
waits: every other tile paints as usual. A successful present calls `painted()`,
which ends the hold, and test builds then say once per tile `synchronized frame
shown (N paint(s) held)` when the program closed the frame, `... abandoned at its
bound ...` if the 150 ms bound let it through, or `... cut short ...` if a
reconfigure or the program's end cut it, or the paint landed while it was still
open -- so a render step that counts the hold but paints anyway never reads as a
whole frame. That line is the premise the device leg measures: the frame
spanned reads, so without the hold a torn screen would have shown. The poll
timeout folds the nearest `due_ms` over the held tiles, so a program that never
closes its frame gets its tile painted at the bound, not at the next unrelated
event. A surface CONFIGURE (a resize, or the compositor's redraw request) cuts
the hold; a scale change that only reshapes the grid does not, since the
surface still shows the last whole paint. The loop's pre-poll rule -- any dirty
tile loops back to render before
blocking -- excepts a live tile whose paint is `waiting()`: it waits in the poll
for the rest of its frame or the deadline. The first device run had no such
exception, and the held tile spun the loop (91612 held passes in 150 ms) without
ever reading the frame's close, so the bound abandoned every frame; leg 8 now
fails on a held count of 1000 or more. The hold lives here, not in the kaua-term, because halcyond paints
after every read of a tile's pipe (at most `INGEST_BUF` = 8 KiB) and one
full-screen `CellDiff` is about 40 KB.

**Super+K forgets the history, and only the history (TC-1b, HALCYON 14.13).**
The chord is the user's: the compositor delivers `TEV_CHORD` code 4 with the
focused pane's id to the rail's owner ([[sub-tapestryd]]), and `railset` maps it
to `RailAction::ForgetHistory`. The session resolves the id against the tiles it
hosts, the console renderer only against its own pane; any other id is said and
dropped. There is no verb and no fallback. `Transcript::forget` drops every
frozen block, the open block's items, the half-rejoined `scroll_pending`, and
what a byte-fed zone's open `pre` has gathered and its open table has finished
(the header flag with those rows). It keeps the open block's identity, cmd mark,
styles and objs, with its class latched first (a zone is a document once any of
its content was structure), and every piece of in-flight structure (`pre`,
`table`, the em/obj stacks, `table_specs`) with the row still being written, as
it keeps the pending line; so a running command's later rows and its zone close
land where they would have. The bar's `exit N` goes with the command it named.
The live screen keeps its links and its look. A grid cell resolves its obj and
its zone's class through the block that was open when it was written (the span
ring), usually a frozen one, so every block `SpanMap::named` names survives as a
HUSK in `Transcript.husks`: a `Block` with no items or styles, its kind and its
latched class, plus only the named objs, kept sparse by index (`Husk.objs`,
ascending) so an unnamed index resolves to nothing. The store is sorted by
block id (an injected image freezes out of id order) and searched by binary
search. Husks are never laid out or selected; `block_by_id`, `obj_in_block`,
`local_obj` and `live_block` find them. Each costs `HUSK_OVERHEAD` (its
`Block`) plus each kept obj's entry and text, and the budget evicts husks before
any frozen block, including at the end of the forget itself.
`Tile::forget_history` keeps the inline images a ring-named obj names and those
no obj names yet (an upload still to be captioned), releases the rest, and
clears the pin (the history it pinned against is gone) and the height and frame
caches. `clear` then Super+K leaves an empty tile.

**What the budget charges, and what the cap's freeze keeps (TC-1b rounds).** An
obj costs its table slot (`OBJ_OVERHEAD`, one `Obj`) as well as its text at
every site that stores one (`open_op`, `local_obj`, `retained_cost`), and an obj
frame meets the open block's cap before it is pushed, so objects alone freeze a
block where the budget can reach it (a bare obj used to be free). A block-cap
continuation carries the running command's mark while it has no exit (else
`running()` read false and Super+Q closed a running job unasked). In a tile the
cap's continuation keeps an open `pre` and table open -- their text is on the
grid, and the accumulators hold only the state cells are tagged under -- and an
empty accumulator finalizes to nothing (an empty fence would be a history row
that no line added).

**A row that leaves the screen keeps its number, and the view is held by it.** The
wheel's view hangs on a line (`Tile::held`, below), and a line of the live grid is
named by its number among all rows that leave the grid. `Transcript::landed` finds the
line of the history that it became, in a ring of the last `SCROLL_LINES_MAX` = 1024
lines that scroll-off completed (`ScrollLine { end, at }`): both halves of a wrapped
line, a pre line joining its fence. Until HI-3 a selection on the live rows ran on the
same numbers and on more of them, for it had to follow its ends; a reader's caret and
selection are in a still copy now (below) and need none.

The count is two counters. `rows_scrolled()` is the live count: the rows
`push_scrolled_rows` took off the grid, plus `rows_shed`, the rows the mirror's
own reflow dropped at a resize that have not arrived yet (a ScrollOff consumes
`rows_shed` before it raises the count). `rows_left` is the number of the grid's
first row: `note_grid_moved` sets it to `rows_scrolled()` at the end of every
CellDiff, and `note_grid_shed` moves it at the mirror's reflow.

A ScrollOff and its repaint can straddle reads, and the session paints between them.
The grid still has the rows then that the history has already. **The screen begins
behind them**: `rows_here()` = `rows_scrolled()` - `rows_left` of the grid's top rows
are left out wherever the screen is spoken of (`Tile::over`): the tail that is laid,
the rows of a still copy, the painted grid that a click goes back through, the caret,
which has no place while its row has left. So each row is shown once, and its number,
which a held view is held by, is `first_row()` + its place on the screen, before the
repaint and after it. Until 2026-12-29 the grid was shown whole until the
repaint: n rows stood in the flow twice for a frame. A screen of which every row has left
has one empty row (`Tile::shown_rows`), as its repaint shows it, and the fragment that is held goes on there. The fragment is the head of
the screen's first row whenever every row before that has arrived
(`reaches_screen`), whatever the last repaint said of a row that is gone. The producer
sends a repaint behind every ScrollOff ([[sub-kaua-term]]), also when no cell changed.
A row that arrives at another width than the grid's is no row of it, and opens the
re-cut window below; and a width change takes the rows that are here off the grid
before it cuts it anew. A scroll region over a status line is the one screen this gets
wrong for a frame: with more rows gone than the region has, the rows below it are left
out as well until the repaint. And while a new size is on its way to the producer and its
repaint back a line can stand twice: at another width, where no row that arrives is one
of the grid's (the re-cut window), and at another height, when a repaint of the old one was
under way and puts back rows that the mirror had dropped and counted.

A shed of n adds n to
`rows_left` but only n - min(n, k) to `rows_shed`, where k = `rows_scrolled()` -
`rows_left` counts the rows that arrived ahead of their repaint (the grid's top
k rows, here already). So `rows_shed` > 0 implies k = 0, and `first_row()` + g is the
number of row g's text. The producer answers each
resize it applies with a `WinsizeAck` and then a full repaint
([[sub-kaua-term]]). That acknowledged repaint at the grid's dims settles the
mirror's guess (`settle_grid_shed`: kaua-term coalesces resizes and can be ahead
of the mirror). A width change, on either screen (the
producer re-cuts its main screen beneath the alt screen), opens a re-cut window
(`rewraps` odd) until that repaint. Rows cut at other widths are no distance, so over a
re-cut a view keeps its distance from the end. An acknowledged reply at another width
opens the window again, because the ack names no resize.

After a full-screen app exits, the mode flip arrives ahead of the main screen's
repaint, and until that repaint lands (`Tile::screen_pending`, set at a flip and
cleared by the next CellDiff) the grid holds the app's last frame.
`Tile::normal_screen_shown` is false then, so the session's Esc gate
(`Tile::modal_key`; an Esc press begins an inspection, and a held Esc's repeats
before one are the program's, those of the Esc that ended one nobody's) leaves Esc to the app, and a resize crops the
frame rather than reflowing it. Starting an app is the mirror of it: the flip to the alt screen
arrives ahead of the app's first paint, and until that lands the grid still
holds the shell's screen, while keys and a resize are already the app's. The
render paints what the grid holds (`Tile::holds_normal_frame`, true when the
mode is Normal XOR `screen_pending`): the app's last frame as the mono grid,
and the shell's last frame as it was, proportional on the sheet's ground. The
producer's diff of that frame carries the main screen's wrap flags
([[sub-kaua-term]]), so its soft-wrapped rows stay joined. The held-fragment
flush and the ScreenErased pin still ask the mode, since they read the
producer's state.

A view that is scrolled up is held by its first line of text, or picture.
`SessionTile::wheel` moves `scroll_up` (pixels above the end) by three grid
cells a step (42 px at 100 %, where a raw line is 16 px in legacy and 19 in
Instrument), and only while `holds_normal_frame`; a key that goes to the program
sets it to 0. The layout says where a line is, by its pixels: by a count of rows a step went past a
picture, a `pre` or a long line at once. Each paint
leaves `Tile::held`: which line is first in view (`Place`), the column that its
laid piece begins at, how far below that piece's top the edge is, and the offset
that was painted. A line that is shown as a picture is held as one: no line need
be in view then, and a picture that is fitted to another width keeps the same
place of it at the edge (`Held::edge`). The next paint finds the line again, works the offset out from
there and adds what was moved since, so a step beside new lines is that step.
`Place::Line` names a line of the history by block, item and table row.
`Place::Row` is a row of the live grid by its number among all that leave the
grid; `Transcript::landed` says which line it became (the last 1024 rows are
remembered, an older one is taken for the oldest of them), and
`Tile::held_row_landed` asks as rows arrive. The number means something only
within one cut (`rewraps`, even): over a re-cut the view keeps its distance from
the end. A line that is gone (`LineAt::GONE`, an evicted block) takes the view
to the oldest row, and a step made since is made from there. `Tile::held_at` is
the one reckoning of all this.

**The wheel under a reader takes the caret along** (the frozen view, below).
A still copy is held the same way, and a step moves the view in it. The caret stays on its line while that
shows whole or fills the view, and goes else to the nearest line that does, at the x it goes by
(`Inspection::come_along`), and to one that the edge cuts when the next is behind the other edge; a selection goes with it. The caret's line moves the view no further than it takes
to be in view (`bring_into_view`), and only when a key moved the caret (`leads`). A key and a step that
reach one frame both count: `turned` is how far the wheel went since the last frame that was shown, and
the place that a key brings the view to is moved by it. Where the caret's line is, is known before the
view is found again (`dragged` in `paint_frame`), so the block that holds the view is laid once, for the
rows that will show. A key can come before the first frame: until then a row is one line (`NEVER_LAID`).

An event of the one kind that comes behind one of the other kind waits for the frame between them, with
all that is behind it (`turns.rs`, `SessionTile::waits`), or a step behind a jump of the caret would count
from where the view was. Enter asks the last frame where an object is, so it waits for either, but not while a
search text is typed. A frame is never far: the loop paints a dirty tile before it
sleeps, or at the bound of a synchronized frame. A tile without pixels has none, and there
nothing waits.

Three frames in a row are waited for at most (`IN_A_ROW`), then all that has come is taken
at once: a held key beside a turning wheel is a change of kind for each event, and behind
paints that are put off (150 ms) the queue of the surface would fill, which ends it. When
Normal mode ends by anything but a key (`end_normal`: a menu's command, Super+K), the key
that waits is dropped, or the program would get it, and so are the keys that stand unread in
the surface's queue behind it, or behind a search that ran (`Turns::gone`, `stale` until all
is read; S29-810). What stands behind the key that ends it is for the program and stays, and
begins with frames of its own to wait for (`handed_on`, S29-812). Known: keys kept for a
picture that is due go with the reader too, also those typed behind an `i` among them.

**What is typed before a tile's next picture (2026-12-30).** A tile that was given a new
size has new pixels and is not `ready()` until it has painted them, and a new tile is not
until its first picture. Until this date a key that came in between was dropped without a
word: the first letter of a session, and a few more with each pane that was opened or closed
beside the shell, for a key that stands behind the size in the surface's queue is read in the
same pass. Now `sight()` says what the tile shows: `Shown`, `Due` (pixels, no picture yet) or
`Nothing` (no pixels: hidden, or none to be had). A key that comes at `Due` is kept
(`Turns::early`, 128 at the most) and marks the tile dirty, and `Turns::next` gives it out
behind the paint, after the event that waits for a frame and before the surface's queue. All
other events are read when they come, for the picture may need the size that stands behind
the key. At `Nothing` what is kept is forgotten, and keys are dropped as before
(TAPESTRY-STORAGE.md: no blind input before the repaint). A press of a button and a step of
the wheel are aimed at a picture, and are still dropped until there is one; so nothing waits
for a frame at `Due` (`Turns::waits`), or a step would be read before a key that was there
first. `SessionTile::too_early` asks for `Shown` for the same reason: the key that begins an
inspection goes with the other keys, and a press may not overtake them. A press that waits when new
pixels come is dropped like one at `Due` (`Turns::forget` in `take_offer`, S29-813: the relief takes
offers outside the drain, so a press can stand there). Keys let go of are not kept. A key that finds no room is said, once a tile. The latency
line's `dropped` counts neither that one nor a key typed at a tile without pixels, so a 0
there does not say that nothing was lost.

Known: pasted text does not take the view back.

**The history and the live screen are one flow (2026-12-28; HALCYON.md, "One
flow").** `layout::lay` lays one block of it: `Edge` is what the block before
left (the margin that waits, the last role, the fraction of a pixel, the open
island, `pre`, aside or table), `Lead` what it must know of the rows behind it
(whether an island, a frame, a deck or a table goes on), `badge` the exit under
its last row. The result is the block in its own coordinates and the next `Edge`;
the next block begins where this one ends, with no gap. `Lead::of` looks past
empty rows and past blocks of nothing else, since the blank rows between two
parts of a `pre` or an aside are of it. A caption whose picture is kept has the
picture's role (`Shapes`), so a deck or an island ends before it on whichever
side of an edge it lies. `Tile::sync_heights` keeps a `Stand` per
block (`from`, `lead`, `to`, `rev`, the badge, the height) and lays a block again
only when one of them has changed, or when a picture in it has come or
gone (`stale`; `lead` is asked for again when that is so of the first block behind
that shows anything); an eviction at the front keeps the first
survivor's `from`, so it lays nothing. Under the fractional flow a change of height
moves all that follows by a part of a pixel, too. No block is laid for that:
`layout::moved` works out where it ends, for a line, a picture and a margin take as
much of the flow wherever they begin. `Block::rev` is raised at every change of
a block's look, also where today something else that is compared changes with it
(a late exit is in the badge; a badge settles with a row that lands, or with a
page that begins). `max_blocks` counts zones and not their
parts, or one long output would push hundreds of commands out of the history;
the bytes bound the parts. One pass from the end says for each block which one
behind it shows anything and which one says something, so a history of
empty lines is not walked for every block at every paint (`walked_last` counts;
131,000 of them cost 4.7 ms a paint before, and a microsecond since). A tile that was cleared (`pinned`) lays
history and tail apart, and so does the console renderer its blocks
(`layout_block`, `block_gap_between`).

`Transcript::landing` names the block that a row goes into: the first one at or
behind the row's own zone and at or behind the last block with rows, for rows
leave in the order they were written. A row without a tag follows the row before
it, and is raw: nothing was ever written there, or the frame that its letters came
under is no longer among the last 8,192. So a frozen block can grow: by the rows of
its zone that were on the screen at its end, and without end by empty lines when a
program says nothing else (`yes ''`), or by text whose tags are gone (a screen of
it, then frames that say nothing, and again). The first are its own, also
where it is at its caps by then: a long `pre`, a table or lines of some hundred
characters end a little below the cap, and handing on there put the end of a failed
command's output behind its badge, into the next prompt's block. So a block at its
caps (`at_its_caps`) hands on to the next at a row that has text and no tag, and at any
row when more lines have landed in it since its freeze (`Block::late`) than any screen
has rows. The budget
is asked at each row that lands there, not at a freeze only. `annotate_open`, asked by
every structure frame, makes the whole zone a document at once, in each block it
is kept in (`annotate_zone`); before, a rule, a table or a `pre` did it when the
first of its rows landed, and what stood above changed its look then.
A tile's block asks the frames alone and not its items (`Block::from_cells`):
the table that a forgotten or evicted command left on the screen lands in the
next command's block as a table, and that command's own plain output stays raw.
A `rule` is announced before its line, so one that still waits when a block
begins (`rule_pending` in `freeze_open`) makes that block a document: the line
that it stands over is of that one, be it a zone or text without one, which is
else dropped at its freeze and lands raw.
`cut_tile_block` cuts a zone every 256 lines, only behind a plain line and
between spans, because the last block with rows is laid again for each row that
lands. The parts of a table share `Columns` (the header, and the width that each
column's widest cell takes): the live rows' count for the history above them,
between two blocks of the history they are handed on downwards only, or a row
could lay the whole history again.

A failed command's badge is on the screen while any row of its zone is
(`live_block`: `first_zone` is the zone of the screen's first line, `above` the
zone of the last tagged row before it, which a blank first line belongs to), and
in the history from then on. `loose` holds the badges of commands that Super+K
forgot while rows of them were on the screen (`forget_badges`); `settle_badges`
puts them behind the last row when those rows leave. An erased screen
(`note_screen_erased`) begins a new page: every older badge is history. An exit
mark that comes while no zone is open completes the block before it, unless text
was written since: that is asked of the cells (`unwritten_since`, `note_text`),
for the rows are still on the screen, and a command that held another (a shell in
the shell) would else leave its exit with the inner one.

A click is on the last paint, and records land in between. `Tile::painted` keeps
the width the paint laid at (inside the indicator's lane), the id of the block
that was open, and the count of rows that had left the grid. `block_painted`,
`key_painted` and `lay_painted` find and lay a block as it was painted, and
`object_at` asks them. A table's columns follow its widest row, and a wider one
may have landed in it since: the last table of a block is laid with the columns
it was painted with (`layout::lay_again`, by `Stand::items` and the block's edge).
Before, a block was laid at the surface's full width, and below a line that
wraps only beside the lane a click opened the menu of the next object. On the
live screen the cells themselves change: a program writes over them in place,
or shows its other screen, and while it holds a synchronized frame the picture
stays old for up to `SYNC_HOLD_NS`. So the paint keeps the serial of every cell
(`painted_grid`, 4 bytes a cell), and `grid_click` finds the run, its place and
its object by those: a serial names one object for good, or none once its block
is forgotten. An app's frame has no place in `frame` and nothing to click: the
menu's command is typed into the tile, and there the app would read it. (Code that
found a run there by its cell was never reached, and went on 2026-12-28.) For the
same reason the session types nothing when an app has taken the screen between the
menu and the choice, and says so on the status bar.


**Beacon presentation rides the span serial, parser-free (H-4d).** A tile renders
obj/em/hdr markup over its cell grid without a second Beacon parser: the producer
stamps each `vt::Cell` with the serial of the last Beacon frame ([[sub-lib-vt]]'s
span mechanism), and the tile keeps a `SpanMap` -- an 8192-entry ring of `serial
-> SpanTag { block, obj, em, hdr }` noted as it feeds the SAME forwarded frames in
order (R5: one parser, and it is the console's). The ring allocates **lazily**
(16-byte `SpanSlot`s, `SPAN_MAP_BYTES` = 128 KiB): 0 bytes for a native tile that
never sees a Beacon frame, `SPAN_MAP_BYTES` once for a rich one -- and it sits
OUTSIDE the scrollback cost budget, so it is not double-counted against it (H-arc
round-1 B-F4). A cell resolves its presentation from its serial however late it
scrolls off and across the grid's zone straddle; a serial that fell off the ring
resolves to no span (the bound is reached only by a repainting TUI, which lives on
the alt screen where no span is read). `push_scrolled_rows(rows, &spans)` carries
the tags into scrollback, and `local_obj` copies the open block's obj into the
landing block -- through a `BTreeMap` remap cache (B-F3) -- so a scrolled row keeps
its reference. `Transcript::{span_tag, block_by_id, obj_in_block}` and
`Tile::grid_click` is the reader, for a click.

**What a frame needs is a view's, not a block's (S29-623, S29-624, S29-625; SHARED-MEMORY-ACCOUNTING 21).** The render
used to lay the open block out whole at each frame, 5,343 lines and several MiB of glyphs of one command, and a session at its
account's limit ended by it. `layout::lay` lays every line, for the height has to be exact, and keeps those that a `View` says: `Rows(top, end)`, in the block's own
coordinates (`ALL`, and `NONE` for the height alone), or `Text`, every line and no picture. No view is a guess, for the height of every block, the open one too, is in
the cache before anything is painted (`Stand`; the open block is laid with `NONE` when it has changed, and a click or a caret with the rows that it needs). The live tail is
`Text`, because a click finds its cell among the lines, and is laid a second time with the rows that show when a picture is among them. A line's ink may leave its
box, so lines within twice the largest type size of the view stay as well; rects are kept by their own extent. `LaidBlock.kept` says for which rows everything was
kept, and `keeps(top, end)` is what a caller asks. A block goes over an edge to the next in the same way whatever is kept of it
(`a_view_of_a_part_is_the_whole_part_cut_to_it`). `row` names a source row whose place is reported
wherever it is (`LaidBlock.row`: the caret's row drags the view by it) and whose lines stay whole. The view moves no further than the caret's line needs (`tile::bring_into_view`). `LaidBlock.pictures` has the place of each picture. `LaidBlock.first` is the first line or picture that ends below the view's top, kept or not, to hold the view by. A view that is scrolled up asks for the line that holds it (`Held`) by `row`, and with the rows that will show if the block
stands where it stood (`Held.y`), so that the paint can take the same layout.
Until 2026-12-28 there were two guesses, `Last` and `Likely`, for an open block whose height was not known before the paint, and with them the letting go of lines as
the flow went on; the cache made them needless.
`Shapes` gives each item's frame and role one after the other, with the next one to look at, so no table of them is made; a table's cells are measured again where they
are aligned. The heights of frozen blocks are a layout that keeps nothing.

**What a line holds is bounded by its width (S29-643, 644, 649).** `lay_span` keeps no glyph for a sliver, a letter without a width or a blank narrower than a pixel: the glyph before it counts it (`LaidGlyph.after`), and at a run's start one empty glyph does. A line has at most one run for each `RUN_PX` pixels of the tile, and past that a span joins the last run and wears what it wears to the end of the line; on the next one it has its own look again. That is so for inline code beside plain text and for objects too (S29-652: 4,096 joiners in turn as code and as text made 4,096 runs on one row): the first run past the bound that is not the last one's object belongs to none, and the others join that, so a click there finds no neighbour's object. A run past the bound has neither pads nor a chip (S29-661: single spaces of one object in two colours had pads, never wrapped, and made 4,096 runs on a line), and a table's row that has its runs keeps nothing of a further cell. Letters are bounded with them: from the tile's edge on a space that hangs is a sliver, a table's row has no more letters than the tile has pixels (cells longer than their group lie over one another), and of marks, which have no width and show over the letter before them (`vt::is_combining`, S29-665), a line has at most one for each four pixels (`MARK_PX`, S29-671: more of them beside a line full of letters was past what `fund::frame_bytes` promises). A blank narrower than a pixel wraps like any glyph, and what has no width adds no tracking to a measured one (S29-656). Of what is right of the tile the line keeps which columns those are and where they begin (`LaidLine.cut`), so `x_of(col)` answers the edge for them, and not nothing. A reader's caret and a selection's fill (`extent::text_x`) have them behind the last letters kept, which can reach past the edge, for the columns of a line stand in order; the menu of an object there opens at the edge (`object_at_caret`), and the mouse has none to press on (`menu::run_rect`). A run's first glyph wraps like any other when the line has something before it: a raw line whose colour changed with every letter never wrapped. Menus, dialogs and the help are measured by `run_width`, which packs nothing (S29-645). `tile.rs`'s `a_view_of_narrow_letters_fits_the_ballast` measures a view of the narrowest letters against `ballast::bytes_for`, and `layout.rs`'s `a_line_has_a_bound_on_its_runs_whatever_they_are` code and objects in turn, with pads and as blanks, and `a_tables_row_has_the_same_bound` cells.

**A frame full of colours is held in little (S29-629).** With a colour in each cell one frame took up to 4.1 MiB above what the session held for a terminal of 80x24, 9.0 for 160x50 and 12.8 for 240x70, and up to 6.1 MiB of it stayed. A `LaidLine` has one list of runs and
one of glyphs, both copied out of the builder at their exact size when the line stays, so a line that does not stay costs no block; a `Seg` is 40 bytes and names its glyphs by
place (`glyphs_of`, `x_of`, `cols`), and what a run wears, its SGR ground, the ground of inline code and an object's frame, is worked out from it (`Chrome`, `LaidBlock::worn`) and no rect beside it. A line that does not wrap, a table's or a legacy `pre`'s, is laid as far as `edge` and `reach`, and of what begins right of that nothing is kept (S29-638); heights and column widths count it. `paint_block` and `paint_grid` paint onto a
`cartoon::Canvas`, which puts a session's frame onto its pixels as it comes; `Canvas::list` keeps the whole list, for the console's renderer and the tests. `live_block` borrows
the grid's cells and shares the text of each object (`Obj` is two `Rc<str>`, S29-631). The last frame's live tail goes before the next is laid.
The same frames take 0.4, 0.7 and 1.1 MiB the first time, a page of the glyph atlas among it, 0.2 MiB at most from then on, and up to 1.0 MiB with the view at the top of the history (host test `a_frame_in_colour_is_held_in_little`, dlmalloc's block sizes).

**One page of glyphs is enough for a frame (S29-637).** The pages were had by allocations that cannot fail, 24 of 256 KiB at 1280x800. Now the first is kept for good, and further ones and places in the
glyph table come from `spare::vec`. A glyph that is refused for want of either makes the store `crowded`: `paint_glyphs` and `paint_text` then paint the frame as far as it has come, begin the store anew and go on, and `GlyphSource::whole` makes
the list of a small surface (header, bar, rail, menu) a second time. The console's renderer has no pixels to go on with; it shows a blank for that frame, and `evict_if_full` begins the store anew before the next.

**What can be done without spends no ballast (S29-630).** `spare::vec` is asked for the rows of a picture in a frame, for both blocks of a picture on its way to a tile and for a text on its
way to the clipboard; in the guest it is `libthyla_rs::alloc::spare_vec`.

**What the heap keeps free is paid for (S29-633).** dlmalloc gives its free end back by itself only past 2 MiB, and since the heap commits that end is charged. So in the turn after a
tile has gone or a history was forgotten the loop calls `alloc::trim()`, if the account has the room left that a window's pixels leave (`has_left(Leaves::Most)`): else what is
free is what the session lives on.

**An aside is a frame the layout draws, not an item (2026-09-29; BEACON.md 12.2,
HALCYON-VISUAL 8.4, `dec-2026-09-28-beacon-aside`).** Beacon's `aside` is a
passage set apart from the flow, the manual's block quote. `Transcript::open_op`
flushes the pending line and records the aside's EPISODE: byte-fed, the next
value of a counter; in a tile, the serial of the frame that opened it. Every line
until the close is an ordinary `Item::Line` of the block, and `Line.episode`
carries the episode, as it carries a `pre`'s on the pre's lines (0 outside both).
An aside nests no block op (12.1 rule 5). While an aside or a `pre` is open
(`held()`), `open_op` ignores every open but `em`/`obj`, `close_op` ignores every
close but those and the block's own, and `point_op` ignores every point op but
the shell's `cmd`/`exit` mark. That mark ends the aside, since the command died
inside it. Neither block opens inside a heading, which holds inline text only
(12.1): the block's guard would swallow the heading's close, and the heading's
style would run on to the end of the zone. Zone frames are ignored while held, so the one freeze an aside meets
is the cap's continuation, and the aside goes on across it into the next block.
`Transcript::forget` keeps it open, like the other in-flight structure. A tile's
tag carries `TAG_ASIDE`, bit 7 of the `hdr` byte (the `em` byte's bits are all
taken); `row_shape` reads it as `aside`. A registry of `BlockSpec { open_serial,
close_serial, aside }` (`MAX_BLOCK_SPECS` = 32, the oldest dropped first, like
`table_specs`) gives a rebuilt line its block's open serial (`block_episode`), or
`UNKNOWN_EPISODE` (`u32::MAX`) once the spec has gone. That one value is shared
by every such line, so a forgotten block's rows join as a pre's rows did before
the registry; their own serials differ row by row (an `obj` or an `em` per row,
as in `la`'s pre) and would split one block into a frame per row. Two forgotten
blocks that meet are joined, as two `pre`s always were. `place_tagged_line` pushes an aside
line as `Item::Line` with its episode. A pre line joins the last `Item::Pre` only
when the episodes match, so two `pre`s that meet on the grid stay two.

A line is a table's row when it has text in cells and only blanks beside them
(`row_shape`). With other text on it, it is a plain line, the letters of its cells
included: a table has no place for such text, and until 2026-12-28 it was dropped,
from the screen and from the history (`printf 'total: '; ps`: the shell's fresh line
comes before a prompt, not between two programs of one command line). The rows
after it make the table, without its header if that was the row. The spec is that of
the first letter in a cell, for blanks from before the table may stand to the left. A
cell without text leaves nothing on the grid; the column in the next cell's tag tells
of it, up to the 15 that a tag counts, and an empty cell is put in its place (before,
the cells behind it slid one column to the left).

A blank row was never written, so its cells carry span 0 and no tag. A blank line
inside a `pre` or an aside therefore reaches a tile's transcript and `live_block`
as a plain empty line, with episode 0, and it splits the block. The transcript
keeps what the grid carried, and the layout bridges the gap. `Shapes` gives
each item its frame (`Framed::Pre(e)` or `Framed::Aside(e)`) and extends a frame
over a run of empty episode-0 lines between two items of that same frame. A
bridged `pre` stays ONE island, its empty rows laid as empty pre rows. That
fixes the old split: a code block with a blank line in it showed as two islands
in a tile. A bridged aside line is the passage's paragraph break. The rejected
alternative absorbed the blank rows into the item, which removed history rows
after the fact.

A `rule` frame stands above the first line written after it, so in a tile it stays
open until a changed cell carries its serial or a later one. A blank does not
count: a shell on a terminal writes a row of them before its prompt
([[sub-utopia-interactive]]) and erases them again, and a rule at the end of a
command's output has to outlive that to stand above the prompt. The rows of a
ScrollOff are looked at as well as a repaint's cells (`Tile::note_written`): the
line may have left the screen before any repaint, and until 2026-12-28 the next
frame's line then got a second rule.
The frames of a line come before the line's cells (operator, 2026-12-29;
[[sub-kaua-term]]), so more of them may have been noted by then, each as one that
still stands under the open rule. `note_written` therefore takes the LEAST serial
of the text that came, and `SpanMap::end_rule` takes the rule off every frame
noted behind that one, up to the last. Else the second object of a line that a
rule stands over would have a rule of its own.

`layout_block_media` opens an aside's frame with a `pre`'s top margin, collapsed
with the pending bottom (after a prompt, the prompt's own gap), then the hairline
and `pre_pad_y`. The first line inside gets the first-child reset. Its lines are
prose (`Role::Prose`, and `Role::Empty` for an empty line), laid at `x0 = pad_x +
hairline + pre_pad_x` with `right_inset = hairline + pre_pad_x`: the left padding
on both sides, since the legacy `pre_pad_r` is 0. `close_aside` advances
`pre_pad_y` and the hairline, then pushes four hairline rects in `sheet.rule`
over `[pad_x, right_with(measure_cap)]`, with no ground, and the next item gets a
`pre`'s bottom margin. Under Instrument that is margin 18, padding 15 / 17 and
the 720 cap; under legacy margin 2, padding 2 / 8 and no cap. An inline image
in an aside is letterboxed into the frame's inner width and centred there
(`lay_inline_image` takes the columns it may use). In a tile a `pre` or an aside
that lies across two blocks is one frame: neither block draws a side, nor its
padding, at the edge between them. On the console a byte-fed aside cut by the
cap's continuation is two frames, one per block.

### The frozen view, and where its characters are (HI-3)

`inspect.rs` and `extent.rs` are the text a reader's caret moves through and its
place on the screen, for a session tile (`Tile.reader`) and the console renderer
(`conview.rs`) alike. They replaced a row selection that followed the moving rows by
counting what scrolled, what a resize shed and what a repaint settled; of those counters
the held view of the wheel keeps the few it needs.

**An inspection reads a still copy instead of following a moving one.** `Reader` is an
`Inspection` and `still`, a tile of its own: the transcript as it was, with the live grid
as its tail (`Tile::live_block`, or `app_tail`, a line for each row of a full-screen
program). The still tile is laid, painted, held by the wheel and asked for an object by
the functions that do it for the live one, so nothing moves on the screen when an
inspection begins, and nothing that reaches the tile afterwards is in the view: output, a
zone cut, a resize of the grid, an app, a clear, the program's end. The program's caret
and its blink are off, and an open synchronized frame does not hold the paint
(`Tile::{holds, waits}`), for none of it is shown.

`Transcript::still` shares the ended blocks and copies the open one and the pending line.
An ended block still changes: a row that leaves the screen lands in its own zone's block, a
late exit and a badge go to the block they are of, a structure frame makes a whole zone a
document. `Blocks` keeps the blocks behind reference counts, and `Blocks::own` gives
whoever changes one a copy of its own when a view holds it. So no list of the ways in
which a block can change is needed. Without a view nothing is copied. A block's lists
(`items`, `styles`, `objs`) have counts of their own, for one frame can change the class of
every part of a zone: `block_at_mut` copies the marks beside them, and only
`block_for_a_row` the lists. `landing` asks `spare` for those first (`Blocks::to_copy`), and
gives the row to the next block when there is no memory.

The row list is made once (`Inspection::new`), so a position is a (row, column) that never
has to be moved. The budget still drops whole blocks from the front, in the live
transcript and in the same turn from the still one (`Tile::keep_up`, `drop_to`);
`rows_dropped` and `blocks_dropped` say how many since entry, and rows below that have no
text. `settle` moves a caret off a dropped row to the oldest one left, clears a selection
that lost an end, and leaves the bar a `Note::Expired`. What an inspection has to say
is a `Note`, taken once by the host after a paint (`take_note`).
What only the still copy holds is charged to the live transcript's budget (`counted`): a
budget that is full drops its oldest blocks for it. What an inspection begins with is
`Reader::holds`, given to `set_held_beside` when it is shown. What it comes to hold of ended
blocks is a running sum: `own` adds the bytes it copies to the block's `Ended::theirs`, and
they go with the block, so a record costs no pass over the history. `left_alone_with` counts
the same from the still copy, for the tests. `counted` has it only while somebody reads
(`held_beside` is not 0), and `nobody_reads` ends both. `Tile::reckon` says which it is where a
view begins, is let go of or nobody reads; the console's is `conview::keep_up`, once a pass, also
while its compositor is gone. `keep_up` also drops from the view of a
press that nobody has seen (`view_mut`), or a held button would pin what the budget lets go
of. A change of colours goes over the two block by block (`remap_palette_with`): the still
one lets go, the block is changed in place, and it is shared again, so nothing is copied.
Pictures are the live tile's cache, lent for a paint or a click (`Reader::lent`). Super+K
ends the inspection, for it deletes what is being read.

**An inspection there is no memory for does not begin.** `freeze` asks for all that the
copies take first (`reader_cost`, `spare::vec`), and for the marks of every ended block,
which one frame may copy; the console's `Reader::new` does the same. Refused, the tile stays
as it is and the bar says `Note::NoMemory`. An allocation that fails further in would end the session.

What an inspection needs laid it asks its host for by a `Want`: the part (a block of the
history, the open one, the tail), the rows that show, and one row whose place it must
know. `caret_line` is the caret's displayed line, by which the view is moved. In each frame
either the caret goes with the view (`follows`: after the wheel, and in the first one of an
inspection, whose view may have been turned back) or the view goes to the caret (`leads`:
after a key, and when the text is laid in another `Shape` than the last frame's, so that a
resize moves no caret and no end of a selection). What the budget drops changes no `Shape`
(`Tile.shed`), or a program that prints would move the view of who reads. Both hold for one frame: `shown` ends them.
`Inspection::paint` draws over the laid text, one line at a time and only those in
view: the selection's fill, then NOR's block or, while selecting, an outline of the
moving end, then the ember mark under an object the caret is on. The colours are
`DisplayMode::colors`. The console renderer's `Reader` holds a still transcript and the
pending line, and lays each block on its own, as its screen does.

**The keys are one machine** (`input::Keys`, held by the inspection so both hosts and
every new inspection share it): a count, a prefix (`g`, `]`, `[`, Space), and `Act`. A motion
repeats while held; digits, prefixes and everything else act once a press. A key
that does not complete a prefix is consumed with it. Nora's and Helix's editing keys
are `Act::ReadOnly`, which the bar says. `Inspection::key` does the view's share; a
host does Insert, Open and the four that copy and paste. `input::HeldKey`, one in each
tile and one in the console's loop, remembers the key whose press was the reader's: its
repeats are the reader's until it is up, also when the press ended the inspection. The
Esc that gives a full-screen program its screen back would otherwise go on into it.

**Copying** (docs/HALCYON-INTERACTION-TRANSCRIPT.md section 9). `Tile::clip` decides all
four keys and touches nothing outside the tile: a `Clip` for the session to carry out, or
a `Note` that says why not. `y` and `p` alone only name their keys with Space, because a
tile has no register. `Inspection::copy` measures the text first and then reserves
exactly that, so a copy is whole or refused, and never takes more than `MAX_TEXT`.
The session gives the text to `PanePlaceServer::copy`, one slot in the service's mailbox
(a later copy replaces one not taken yet), and the service executor publishes it through
`Link::put` and `Interaction::put` right after a pump, so after it has taken in where the
seat is. No CHECK is asked: the compositor's delivery of the key was the admission. The
seat rule holds because the executor that publishes is the one that acknowledges a
trusted episode: `put` refuses from the revocation until the seat is normal again, and a
copy left in the mailbox meanwhile is taken and refused. `Clipboard::put` bumps the
generation; an application's commit whose CHECK is still out then ends in `Conflict` and
its staging is freed there, or the staging would keep every other commit out until it
expired. The outcome comes back through the mailbox (`take_copied`) and the UI says it.
`COPY_IN_TRANSIT` puts the text that waits and the one being made into the session's memory
reserve. `Inspection::gave` keeps the two ends of what was copied, and `taken` puts them
back when the clipboard refused it, unless a key, a click or another selection came
between. For a paste
the session leaves the inspection and queues `input::paste_key`, Alt-P, which carries no
text; `Tile::clip` allows it only with a living program, the normal screen and no
command running (`Tile::at_prompt`). An object's verb is typed for the reader too, and
`SessionTile::runs_verbs` asks the same before a menu opens and when one of its entries
is chosen, or leaves `Note::NoRun`: a program with the screen would have read the
command as keys. `has_clipboard` is false without `interaction-qualification`, where no
program is told of a clipboard, and then every one of the four keys says so.

**A search never makes the loop wait for the whole history.** `/` opens an `Ask`: its
keys edit the text, and each edit starts a `find::Scan` from where `/` was typed.
`Inspection::search` reads one slice a pass (65,536 characters) and the hosts poll
with no timeout while `searching`. `Scan` is Knuth-Morris-Pratt over `textnav::Lines`,
backwards over the reversed pattern, because its whole state between two characters
is the columns of what matches so far. `Scan::on` goes on after a match with that state,
so `n` under a count reads no character twice, and the limit of a slice holds for it. An accepted search's keys behind it begin where it ends, so a host takes
no event of that surface while `keeps_keys_waiting`: typing ahead does what typing
after does. A counted search goes round the text twice at most: come round to its first match,
only the remainder is left to go, and when the budget drops that match the next one
found takes its place. A row dropped while a scan runs reads as empty. `Home` is what Escape and
no match go back to, the scroll position included (`show`, `shown`). A match further
into a character's own accents than the caret can stand is not gone to, or `n` would
find it for ever. The last text outlives the inspection (`Tile.query`; a local of the
console's loop). `StatusModel::set_inspection` gives the bar the mode, the text and
what there is to say of it.

**A row is one logical line.** A `pre` is one row per line; `Item::flat_rows` is the one rule the list and the drop count share.
A table row reads as it stood on the terminal, its cells at their source columns.
An image is one position with no text. An object is come to at the first character of
its own (`View::runs`): one whose text begins with an accent, or with the column a wide
glyph left over, begins within the character before it, which may be another object's.
`TCell.rest` marks a terminal's column with no
character of its own (`vt::no_text`, [[sub-lib-vt]]), and a view says `textnav::REST` of
it: `walk`, `Scan` and the word rules pass it by, and the layout and the hits, which
count columns, do not. Without it a copied Japanese file name had a space after every
character, and named no file. Word motion is [[sub-textnav]]'s. A program
decides how long a row is and what is in it, so nothing a key or a click does may cost
more than a pass over the text it moves by: object runs are read from the caret on, not
listed for the row at each step of a count.

**The mouse goes through `mouse.rs`, one machine for both hosts.** `Mouse` keeps the
pointer's place, the last press and the one that is held; `Tile::{pointer, press, drag,
release}` hand it the tile's `Reader`, the console's loop its own; what the machine asks of
either is `mouse::Reads`. A press in INS keeps
a reader made on the spot and the frame that was on the screen, unseen. A drag
then begins in that view, in its frame and as far from the end as it was (`Painted.up`,
`Inspection::up`), so output that scrolled in between moves
nothing under the pointer; anything else drops it. The object under the press is
settled at the press as well, and opens its menu at the release. A press that finds no
memory for the copy still opens a menu, and says `Release::NoMemory` when it was a drag or a second click. Motion is only noted
where it arrives, and taken once a pass (`drag`), because each place costs a layout of
the block it is in. `Inspection::pos_at` is the way from a point to a row and column:
the nearest line that a block of the last frame shows, the column by
`extent::col_at`. Blocks stand against each other and the space between the lines of two is in
one of them, so the block that the point is in does not settle it: the next nearest one is asked
for as long as it can have a nearer line. `Inspection::select` takes both ends whole by `Unit` and leaves the
caret at the end that moves; `click` and `select` give up a search text without going
back to where it was typed (`hush`), so what was pressed on stays under the pointer. At
the surface's first or last row of pixels a drag is `due` every 40 ms and goes on by
displayed lines (`go_on`); the hosts fold `due` into their wait, and there is none
once the text ends, so a held button at rest wakes nobody. A drag's view is charged to
the budget when it is shown, not at the press: a click must not cost history, also when a late
row makes the view hold a block alone meanwhile. A key
that enters or leaves NOR, a resize, a theme change, another size of the surface
(`Tile::surface`, told by `fit_to_surface`) and TEV_PTR_LEAVE let go of the press
(`Tile::let_go`); the compositor sends the last before a release nobody made on the
tile ([[sub-tapestryd]], "A press holds the pointer"). A drag at the edge takes its next
step only when the last one is on the screen. While a program holds a synchronized
frame, a left press or a key that begins an inspection is kept back with all that
follows it, at a tile that shows a picture (`SessionTile::too_early`, in the one slot of `Turns`), or the
view would freeze a grid half drawn. `unsettled` asks `Tile::holds` and not `waits`: a frame opened under
an inspection has held no paint, so its bound begins with the question (S29-811). So is one on a cleared page that rows have left and whose repaint is on its way
(`Tile.page`): the screen shows those rows where the grid has others by then. Both waits end
after 150 ms. A press right behind the key that ended an inspection waits a frame too: until that
the tile's hit map is of the last live frame, and the console's is empty. The `inspect` action comes by the rail and not by the tile's own events; it is
kept as `SessionTile.asked` in the same way, and the tile's events wait behind it. A block that froze behind an image has a lower id than the image's, so the block
under a press is looked for by its id and not by order.

**`extent.rs` reads the pen positions the layout recorded** and adds no second
measurement. It goes from a row and column to the laid line and pixels, and back
from an x to a column. The columns between two table cells share the gap between
them. What lies past the last glyph is one place as wide as an `n`: the row's end,
or the part of a `pre` line cut at its box. `LaidLine` carries `x0`, where a position
stands on a line with no glyph. A picture is a line to a caret too, though the layout
keeps it beside its lines (`LaidBlock::pictures`), so a vertical motion can stop on it.

### The session tile: Normal mode, selection, and the tile menu (H-4d)

A tile's command is `libhalcyon::tag::tile_command` of its pane's tag: the shell, or the
shell to run the tag's program ([[sub-libhalcyon]]). The tile's name is the tag's program
(`chrome::tile_name`; without a tag, the program that is started) until a shell prompt in it
says otherwise.

A session tile spawns its `kaua-term` with `--beacon rich`, so the shell it hosts
emits the frames the SpanMap reads. Beyond hosting, the tile carries a modal
interaction of its own. A letter there is a command and goes by the key:
`input::command_rune` takes Caps Lock off again before the tables (Normal mode, menu, theme
picker, key reference) read it, and only Shift makes `G` of `g`. Keys flow to the pts until Esc begins an inspection (the
section above), but only when the VT is on its normal screen -- a full-screen app
owns Esc. Ctrl+Shift+Escape (`input::inspects`) begins an inspection over either
screen, and so does the compositor's `inspect` chord where a config binds one
(`RailAction::Inspect`). Over a program's own screen `freeze` copies the grid with
`app_tail`, a line for each row, and marks it `Inspection.app`: there Escape with
nothing selected ends the inspection. From then on every key is the transcript's, whatever the program does to
its screen, until `i`, a chosen menu command or Super+K. A tile whose program has
ended is inspected the same way. Since s7 F3, the ingest point -- where `Record::Mode`
is matched just before `tile.apply(rec)` -- emits a test-mode
`halcyond: session tile leaf=<n> screenmode -> AltScreen`/`-> Normal` witness: a
`#[cfg(feature = "test-mode")]` `say!`, inert without the feature and with no
render effect either way, that gives the compositor-side proof a hosted app (nora)
entered its alt screen and restored it -- observed at the compositor's ingest,
distinct from the child's own EXIT markers on the serial ([[sub-nora-host]]). `normal_input` hands a key to `Tile::inspect_key` and does the
host's share. `Tile.frame` records the last render's block
placement and `Tile.painted` the width it laid text at, so `Tile::object_at` turns a
point of the surface into the object there, and `Tile::object_at_caret` the one at the
caret, exactly as painted. Since the tail went
proportional (PL-4), a grid run's screen rectangle is no longer a cell product:
`grid_click` + `painted_rect` invert the *cached laid tail* to map a position to a
run and back to its rectangle. In a still copy the blocks answer (`object_in`), the tail like any other.
Enter on an object (or a click on one, at the button's release) summons the
verb menu -- the same H-3c-2 `MenuSet` on the session's shared ring, placed at the
object's display coordinates (`menu::under_run`: inside the tile, also when the object is in part out of view) -- and
a `Command` choice is typed back into the tile it was opened over as ONE
`Input::Text` `^E^U<cmd>\n` (clearing a half-typed draft, preserving the tile's own
line).

### The caret's blink and the motion lever (HALCYON-INSTRUMENT 10 + 9.5; I-8c-2)

Section 10 gives the caret `steps(2, start)` over 1100 ms with opacity 0 at
55 %, and 9.5 as amended at I-8 makes motion ON by default with
`/env/HALCYON_MOTION=0` the opt-out. Both live in the SESSION
(`session.rs`): the console renderer paints no caret at all -- `main.rs` has
its own render path and never calls `Tile::render` -- so at I-8c-2 there is
nothing on the console to animate and it takes neither the lever nor a
frame deadline.

The phase is FREE-RUNNING off `monotonic_ns`, with no per-caret origin: the
mockup's animation has no restart trigger, so there is nothing for an origin
to be relative to. `caret_on = !motion || caret_visible(now_ms)` is resolved
once per pass and PUSHED into each tile through `Tile::set_caret_on`, which
returns whether that tile must repaint. That push is the load-bearing part:
both render loops are DIRTY-GATED (`render_if_dirty` returns early unless
`self.dirty`), so **a tick that marks nothing paints nothing** -- a frame
deadline alone would wake the loop and change no pixel.

`Tile::paints_caret` is ONE predicate answering "is there a caret here at
all" -- the grid's own cursor visibility, and 14.6's rule that a retained
tile has none under Instrument -- and both the painter and the dirty rule
call it. The alternative was a second copy of that conjunction in the
session loop, which is the shape that has to be re-pointed by hand whenever
the painter's rule moves. `caret_on` is the separate second conjunct
("is it up right now"); folding the two would make every step mark every
tile, caret or no caret.

The profile word here is `inst_profile`, not the sheet's, because it is what
decides whether a dead child's tile is RETAINED, and `paints_caret` reads
the `fate` retention sets. A caret judging itself by a different word than
retention used could suppress on a tile the session never retained.

**The first conjunct is the CHILD's, and it crosses the whole seam.**
`grid.cursor().2` is DECTCEM -- the hosted program's `ESC[?25l` / `ESC[?25h`
-- so a full-screen child that hides its cursor gets no caret here. The path
is four hops and every one of them has to keep one bit: `vt` records DEC
private `?25` into `cursor_visible` (**distinct from SGR 25, which is
blink-off; the `?` carries the meaning**), kaua-term's `emit_celldiff`
compares the whole `(row, col, visible)` tuple so a **visibility-only change
still emits a record** with zero changed cells, the wire writes and reads
that byte (`wire.rs` `encode_record` / `parse_record`), and `Grid::apply_celldiff`
stores the tuple verbatim. Nothing in the normal stream puts it back: only
RIS (`ESC c`) sets `cursor_visible` true again.

`tile::tests::dectcem_travels_the_whole_seam_to_the_caret_predicate` drives
that whole path, wire round-trip included, and ends on the predicate. It
exists because the caret BLINKS, which makes a screenshot unable to settle
the question in **either** direction -- a frame with no caret may be a frame
caught mid-step, and one with a caret proves only that instant. A run that
read a pre-fix capture as evidence about a post-fix build reported this seam
broken when it was not; the host test is the reading that cannot drift.

**The deadline is the STEP, not the frame.** `motion::caret_next_step_ms`
gives the distance to the next edge (605 / 495 ms alternating, never zero,
so the fold cannot spin) and it is folded into the session poll only while
`motion` holds AND some tile actually paints a caret. `FRAME_MS` = 16 is for
the CONTINUOUS tweens of section 10 (I-8c-3); applied to a square wave it
would wake about 34 times per visible change and paint nothing on 33 of
them.

**The preference is read ONCE and used TWICE (I-8c-3a).** `env_motion_word`
reads `/env/HALCYON_MOTION` unconditionally, because halcyond's own caret
needs it whether or not the declare took; `request_env_motion` then forwards
`motion::stated`'s word to the compositor as the gated `motion` verb, but only
once declared and hosting, which is the only state in which that verb is
accepted. It is sent even when it agrees with the compositor's default,
because the compositor cannot otherwise tell "the user asked for motion" from
"nobody has said anything yet". What travels is the WORD, not `admitted`'s
verdict: the clock conjunct is the reader's, and the compositor's clock is its
own frame tick.

**The cost, stated.** An idle session with a live cursor now wakes and
repaints about 1.8 times a second forever, where before it slept to the
minute clock. That is the price of a blinking caret and the lever is the
only thing that removes it -- under `HALCYON_MOTION=0` the resting value is
`true` for every tile on every pass, so no step ever marks anything and no
deadline is ever folded: the opt-out costs nothing rather than costing less.
A dead clock lands on the same static caret, which is the mode 9.5 already
specifies.

### The chrome, the menu, the status bar

- **Chrome (H-3b)**: `chrome` (rules) + `chromeset` (surfaces): one
  `Role::Chrome` surface per visible leaf carrying a Daylight tag-bar strip,
  placed by the compositor at the leaf's `tagbar` rect. `key_for(focused,
  status)` derives the strip key from the COMPOSITOR's `status` record (never a
  private copy), so strip and the live hairline cannot disagree; the status feed
  sends `tag <own-pane> status ok|err` via `global_ctl` from the transcript's
  latched exit code (a latch, not a queue; a refusal is display-only, retried
  next mark).
- **Menu (H-3c, THE GATE)**: `menu` (rules) + `menuset` (surface): an obj run is
  the cells of one flat row sharing one `Style.obj` index, which is all that
  `runs_on_row` gives of it, each once and where it begins, since objects nest (S29-723; a `pre` is one row with the
  runs of all its lines); the verb table
  (`beacon::verbs::parse` over `/lib/beacon/verbs`) expands a typed rule into a
  `Command` (rc-quoted ref) or an `Internal` action (`#...`, test-mode only).
  The list carries the resolved ref on the title row (anti-clickjack).
  `MenuSet::open` mints `Surface::menu_on`, writes `menu place`, THEN paints +
  presents once. A `Command` choice feeds `^E ^U` + the command (preserving a
  half-typed draft). The compositor owns the dismiss (proven against a wedged
  owner by `#wedge`). Since I-7 `menuset` carries a `Model` -- the verb menu,
  the theme Picker, or a modal Dialog -- so ONE surface, one grab and one
  dismiss path serve all three; the model decides only what is painted and how
  a key / wheel / hover / click reads (`model_key` / `model_wheel` /
  `model_hover` / `model_click`). Since 2026-12-28 the pointer chooses in the
  verb menu too (`menu::item_at`, `Menu::point`, `Menu::press`; a disabled item
  is neither selected nor chosen). `item_rows` is the one list of rows that the
  painters draw and the pointer is looked up in, and `items_from` counts what has
  room, the rules between the rows too; `Menu::top` keeps the first row
  in view from paint to paint, so hover never scrolls the list under itself, and
  the pointer is looked up from there: a wheel step that is not painted yet does
  not change what a press means. `Menu::place` puts a menu that does not fit
  below its object above it; where neither fits the compositor pushes it over
  the pointer. `menu::Pointer` holds the pointer where it was when the menu
  opened (`Opener`: a click, worked out as `Comp::ptr_route` would; `Unseen`: a
  menu from the keyboard, the header or the rail, the first place it is seen
  at), and until it has been more than 8 logical px away it neither selects nor
  chooses: a double click on an object runs nothing. Since 2026-09-16 (HALCYON-INSTRUMENT
  section 10 revised, `2147d618`) the model also names the card's CLASS to the
  compositor: `summon` writes `menu place <id> <x> <y> dialog` for
  `Model::Dialog` and `Model::Help` -- which take the kit's backdrop and the
  help card's shadow -- and a bare placement for `Model::Verbs` and
  `Model::Picker`, which take only the theme menu's shadow. The word is the
  whole of halcyond's part: the compositor lays the effects on at upload
  ([[sub-tapestryd]], "Nothing freezes"), so nothing behind a menu or a dialog
  stops drawing.
- **The picker and the dialog family (I-7; HALCYON-INSTRUMENT 9.4 / 14.5)**:
  two more models on that one surface, each with a `menu::Pointer` of its own and
  the menu's rule for it (`Pointer::moved_to`, asked by `point` and `press` of all
  three): the second press of a double click on `Close` used to press the button
  of the dialog that came up under it. `Picker::top` is what `Menu::top` is: the
  list used to scroll so that the hovered row became the last, and a press took
  the theme that the coming paint would have put there. `picker` is the display-theme control --
  the registry IS the gallery directory, re-read at every open (`read_gallery`,
  so a theme dropped in appears without a restart), grouped and ordered by the
  optional `[meta]` group/rank with the id breaking a tie, each row's miniature
  painted in THAT theme's own four colours (desktop / open / structure / amber).
  `dialog` is the modal family (the RESET confirmation, the running-close
  confirmation): a header, a wrapped `secondary` body, right-aligned buttons; the
  default carries an `amber` border and `text` ink, a destructive one `error` and
  is NEVER pre-focused. Esc and click-away are the compositor's, and for a dialog
  both read as Cancel. Whether a tile runs something is `Tile::running`: its program
  is live and its last command has not ended. The transcript alone would say so of a
  shell left with `exit`, which marks a command that began and is gone before its end,
  and a retained tile was asked about a process that no longer was.

  **A commit moves the seat only after the compositor ACCEPTS the push (9.4 (b)).**
  `push_theme` writes the gated `theme <wire>` verb, retrying `VERB_RETRIES` on
  `Busy`; only on `Ok` does the sheet advance a generation and the chrome, rail
  and status invalidate -- so chrome and panes can never disagree, and a refusal
  (`E_PERM`, or the busy cadence spent) leaves the previous bundle whole and says
  so. An empty gallery opens nothing (`NO THEMES`).

  **The keyboard's layout** (2026-12-30; HALCYON-INSTRUMENT 8.1, TAPESTRY 18.4) has its short
  name in the top rail and a verb menu under it. `keymap` is the pure half: `InForce::parse`
  reads the compositor's line, `listed` its list (bounded, as another program wrote it),
  `menu` builds the rows with their checks, `kept` takes the first line of
  `$HOME/lib/halcyon/keymap` when it can be a word of the verb. Whether there is such a layout
  only the compositor says. The session asks for the kept one at its start, while it is
  declared; sends a choice (`request_keymap`), and only what was accepted is written
  (`write_user_pick`) and becomes what `restate` says again to a compositor that came back.
  The name in the rail is never set by the choice: it comes from `ctl` with the LAYOUT event
  (`display_and_keymap` in the reconcile), so it shows what the keys do go by. `MenuSet::open_under`
  hangs the menu from the item's right end and ends it above the footer, as the picker. The
  console's renderer has no such item.

  **The two seats are deliberately asymmetric.** The SESSION seat also persists
  the pick -- `write_user_pick` puts it into `$HOME/lib/halcyon/theme` with
  `fs::install` (a lost write leaves the old pick) -- re-themes each tile's retained history in place
  (`set_palette`) and queues an `Input::Palette` to its pts host, then re-publishes
  [[abi-halcyon-palette]] to `/env` for FUTURE spawns only (a running program is
  not reached). The CONSOLE seat has no user home, so it applies live and persists
  NOTHING, re-themes its own `Transcript` via `remap_palette`, and says
  `(console; not persisted)` / `NOT SAVED` rather than leaving the user to wonder.

  **A host is behind for a while, and its rows are brought along** (`inks.rs`). A
  cell carries colours, not their names. What a pts host writes between the pick and
  its own `set_palette` is in the old ink: its repaint heals the screen, but a row
  that has scrolled off by then stayed in the old colours for good. `Inks` keeps the
  palettes that the host may still write in, in the order of the picks, and
  `Tile::apply` puts each record's cells from the first of them into the present one.
  It rests on two facts of `kaua-term`: the switch is one repaint of every plain cell
  with nothing pending before it (`Producer::reemit`), so a record is in ONE palette;
  and the host only ever goes forward, though it may pass over a pick (`downq` keeps
  the last). There is no word on the wire that says "now". It is read from the cells:
  a colour that the later palette has and the present front has not, or the later
  one's plain cell. A program that paints exactly such a colour itself while the host
  is behind makes the tile believe it too early, and rows stay as they came, as they all
  did before. If the palette with that colour is one that the host passed over, the
  program's colours are taken for it, and are put into the present theme's until a plain
  cell comes: a full-screen program that paints all its cells may show none before it
  ends. Of the themes that the picker offers, carbon's text is such a colour for a `nora` that was started
  under it. The half of a line that has left the screen (`Transcript::scroll_pending`)
  is mapped at the pick, as the grid is. A theme with the same plain cell is not waited for, since its repaint
  may be empty. At most eight palettes are kept: the one in use, and the last picks.

  **The registry read is a format-fuzz surface, and the preview set equals the
  committable set.** A dirent's stem must pass `is_gallery_id` before it is read,
  which `gallery_bundle` re-validates at commit; that also holds the name to a
  single path component, so a hostile 9P server bound over the gallery directory
  cannot inject a `../` name (defense in depth -- halcyond holds only the user's
  own authority). A file that fails to load, or is a legacy-schema theme, is
  skipped.

  **The close dialog re-derives its guard at RESOLUTION, not at open.** The
  `close` tag re-reads `tile_count` when the button is activated rather than
  trusting the snapshot taken when the dialog was summoned, so the final-tile
  protection holds against the CURRENT tree even if the layout changed while the
  modal was up; a dismissed dialog drops the pending close.
- **The keyboard reference (I-7b; HALCYON-INSTRUMENT 9.5)**: the FOURTH model,
  and a DIFFERENT frame from the dialog family's -- 540 wide against 480, a
  header carrying a close x, a two-column key grid, a footer paragraph -- which
  is why `help` is its own module rather than a `Dialog` variant.

  **Its rows are the chords IN FORCE, not a literal.** (`new-tile` joined the
  table's vocabulary 2026-09-16 -- "Open a new tile in the focused pane", the
  compositor's Super+N, HALCYON-INSTRUMENT 6.1 -- so the reference shows it the
  moment the `chords` file names it.) `Help::from_chords`
  parses the compositor's `chords` file (the same text `rail::hints_from_chords`
  reads for the footer hints) at EVERY open, so a rebind is a rebind of the
  reference, an action with no binding has no row at all, and an empty or
  unreadable file opens nothing and says `NO CHORDS PUBLISHED` rather than
  presenting an empty card. The four-arrow focus and move sets each collapse to
  one `SUPER + ARROWS` row exactly when all four sit on the four arrow keys --
  the footer hint's own rule, so the two surfaces cannot disagree. The caps
  spell the arrows as WORDS because the mono subset carries no arrow glyphs
  (its extras are the lambda, the check, the guillemets, the minus, the command
  mark and the box set); the grammar's punctuation names read as the glyph they
  stand for (`slash` -> `/`).

  **Focus is trapped by construction**: the reference is the one grabbed
  surface, so no key of it reaches a pts -- H-3c's grab, not a second
  mechanism. Esc is the compositor's dismiss, its x is this side's
  (`MenuEvent::HelpClosed` -> `menu dismiss`), and Enter/Space close it too
  since the x is its only control. When the display is too short for the whole
  card the BODY scrolls under the fixed header (wheel, arrows, j/k, Home/End,
  clamped at both ends) rather than putting rows out of reach; the body is
  painted BEFORE the header in the display list, so a scrolled row can never
  show through it -- an ordered list is the clip the executor does not give us.
- **Status bar (H-3d)**: `status` + `statusset` (one `Surface::status_on`): the
  focused leaf's name + status, the transcript's cwd + last command (OSC 7 + ut's
  `mark k=cmd`), the UTC clock; paints only on a change (a say line lands in the
  transcript and would shift the keyed row).

### The event set (H-3c-2)

halcyond opens ONE `tapestry::EventRing` (one session + one Loom ring, SQPOLL
since KT-1.5b-i) and every surface it owns lives on it (console / tag bars /
menu / status). The loop blocks in ONE `poll(2)` over `EventRing::poll_fd()`
AND `/dev/consdrain`, so console output wakes the renderer at once instead of
at the next frame tick, and a tile's CONFIGURE no longer lands only at the next
pane-tree RPC (a Loom wait pumps ONE session -- the H-3b two-sessions latency
bug). See [[sub-libtapestry]] for the ring side.

**The poll TIMEOUT is a fold, not a hand-written reducer (I-8c-1).** Two
sources already shorten the wait -- the rails' minute clock
(`statusset::clock_timeout_ms`) and a transient status notice's deadline
(`notice_timeout_ms`) -- and the two loops reduced them DIFFERENTLY: the
console's timeout is always positive and used `min`, while the session's
carries a `-1`-means-infinite sentinel and needed `timeout < 0 ||` guards.
Both now fold through `libhalcyon::motion::fold_timeout`, whose guarded form
is the general case and of which the console's `min` is the positive-`current`
specialisation; each call site expands to its original verbatim, so the
adoption changed no behaviour. It exists because I-8c-2's frame clock is a
THIRD source, and folding it in by hand would have meant writing the same idea
twice more in two shapes.

**A timeout wake alone paints NOTHING, and that is the integration point.**
Both loops are dirty-gated -- the console paints iff `t.seq != last_seq ||
dirty`, and `render_if_dirty` returns early unless the tile's own `dirty` is
set -- so an animation frame must also mark the flag for what it animates
(per-tile `dirty`, `chrome_dirty`). The granularity is the payoff: an
animation marks only its own surface rather than forcing a whole-display
repaint per frame.

### The rails (HALCYON-INSTRUMENT 8; I-4)

`rail` (rules) + `railset` (surface) is the fourth lib/bin twin, and it carries
BOTH rails: the top `Role::Rail` surface the compositor places at the strip its
carve always reserves, and the bottom rail -- which is H-3d's status bar
restyled here whenever the sheet's profile is Instrument (`status::status_list`
dispatches to `footer_list`). Under legacy no rail exists and none is asked for.

**The numbers are a MEASURED golden's, not the kit's CSS believed.** Every box
in `rail.rs` comes from `build/instrument-goldens/native-r2/matrix-carbon-1440x900-s100-baseDpr1`
-- the DOM boxes of `geometry-styles.json` and the PNG's own rows -- so the brand
mark's ring, the 1 x 12 separator at its half pixel snapped up, the 26-tall
buttons at y 4, the theme swatch with its `Derived.swatch_ring`, and the
footer's glyph box and centred hints are what a browser actually rastered rather
than what a stylesheet was read to mean. It is the same evidence class as
[[sub-libhalcyon]]'s `carve` agreeing with Chromium to the pixel.

**The rail is a POINTER TARGET like a header (9.1).** The compositor routes
MOVE, BTN and LEAVE to it; `railset`'s pump keeps the hover and the pressed
button, repaints in place for them, and turns a primary press into a
`RailAction` the OWNER acts on under ITS own authority -- never the rail's, which
is what keeps a chrome surface from becoming a second seat. It narrows at
`NARROW_W` (820): the top rail keeps the mark, the number and the icons while
the footer drops its hints and yields its label. The footer's hints follow the
`chords` file rather than a private copy, so a chord and its hint cannot
disagree.

**The SUCCESS square carries section 10's glow, and only it (I-8b).** The
footer's condition square is where the effects slice first paints: section
10's sage LITERAL at .25 under a box blur of 8, both scaled, pushed BEFORE
the check so the executor's list order puts the glow underneath it.

**The glow's colour is a literal and the check's ink is a token, and getting
that backwards is a real defect -- it shipped once.** Section 10 says its
effects "stay amber / green literals on every theme (the CSS does not
tokenise them)", so the glow is `instrument::effects::STATUS_SUCCESS`
(`#70A17C`); the check GLYPH is `inst.success`, which 8.2 does specify. The
first cut painted the glow with `inst.success` too. That is wrong on every
theme and wrong even on Carbon, whose success is `#819B85` -- close enough to
the kit's sage to look correct, which is exactly why it passed review. The
sibling case is not close at all and settles the reading: Carbon's `amber` is
`#C7B98B`, a pale sand, against the divider glow's `#D59A42`. The literals
now live in one module with a test pinning each against the token it would
otherwise be mistaken for. WHICH state carries it was
not derivable from the text -- section 10 pins a sage value, 8.2 describes the
square as amber (RUNNING) or hollow `secondary` (READY) and keeps RUNNING
explicitly pulse-free, and the kit's sage-filled square at READY is the
fixture state 8.2 REPLACES, with I-9's parity mask exempting it -- so it was
put to the operator and recorded in section 10's I-8 amendment: SUCCESS
(EXIT 0) alone. The alpha is `pct256(250)` = 64, the same rounding `Derived`
takes, so a glow and a derived opaque that both say ".25" agree to the byte
rather than drifting by one.

Its test carries three NEGATIVES beside the positive (READY, RUNNING and
FAILURE each glow-free), and that asymmetry is deliberate: a witness asserting
only that the glow EXISTS would pass a renderer that glowed every condition,
which is exactly what 8.2 forbids. Both halves are sabotage-measured --
removing the glow fails the positive, and adding the same glow to the RUNNING
arm (the plausible WRONG fix) fails the negatives.

**What the glow did to a gate nobody ran (2026-09-16).** I-8b-1's commit said
no gate reads the footer's sub-pixel ink. One does: `ls-halcyon-instrument`
reads the success square's 10 x 6 box at (8, 10) and wanted its dominant to be
the bare `rail` ground. The glow puts every pixel of that box inside its
plateau: a 17-tap box window covers the whole 6 px square on both axes, so
coverage is 36/289 and the alpha is 64 * 36 / 289 = 7. That gives
(9, 13, 13), not (7, 9, 10), which is exactly what the gate read on all three
attempts.

The gate now expects the plateau. The host test
`the_console_gate_reads_the_glow_plateau_in_the_success_box` renders
`footer_list`'s own ops through the executor and pins that value next to the
ground one row past the reach. A change to the glow's colour, alpha or radius
therefore fails on the host, naming the gate (a halved alpha reads
(8, 10, 11), sabotaged), instead of surfacing as a red guest run with no
stated cause.

**The click witness (2026-09-16).** A left click on the console transcript
says `halcyond: click at X,Y -> <ty ref>|no run`, and one on a session
tile says `halcyond: tile N click -> menu|no run`. Both are test-mode only and
said when the button comes up, after the hit test the press made. What was a drag, or a
second press, says `halcyond: session tile leaf=N selected row R column C to row R
column C` in a session. They replace the compositor's top-of-path press say,
whose console write was mirrored into this transcript and rendered before the
press it witnessed arrived. That moved the rows under the aim, and
`ls-halcyon`'s click leg missed on every run from `bd06c0ef` until the fix (see
[[sub-tapestryd]]'s witness section for the measurement). A say emitted here
after the hit test cannot move what the press addressed.

### The outline path -- ONE rasterizer for every tier (HALCYON-TYPE 4; TY-1)

`outline.rs` is the type path: skrifa reads a face and scales its glyph outlines
to a pixel size, zeno fills them and STROKES them by the theme's smoothing
amount -- the em-relative dilation the Mac's "font smoothing" was MEASURED to be
(+18 % stem weight), unioned into the fill rather than approximated. There is no
hinting: the outline lands where the design puts it, at the whole-pixel pen the
atlas caches one raster per (face, size, char) for. Since TY-4 the MONO cells
come through here too (`mono_cell` gives the grid the bake computes and
`raster.rs` clips the glyph into it), so there is ONE rasterizer and therefore
one stroke rule for every tier; the bakes remain only for consumers that must
carry no rasterizer at all.

What draws a character in a cell is asked in this order: the box table, the cut
of Cornucopia that was asked for, its Regular, the body face fitted to the cell.
The third is for the Italic: its cut leaves out the letters whose ink leaves the
cell by more than an eighth of it (`tools/subset-cornucopia.py`), because the
cell clips, and a slanted d-caron without its caron reads as a d. They are
served upright from the same font. Everything the system's keyboard layouts type
is in the Regular; Greek and Cyrillic are the body face's.

**The orientation is written down because it bit once.** Font space is y-UP,
zeno's default TopLeft origin wants y-DOWN rows, and a BottomLeft mask is stored
bottom-up. So the pen NEGATES y as it records the outline, the fill renders
upright with top-down rows, and zeno's `Placement.top` is the mask's top edge in
rows BELOW the baseline (negative above it) -- which makes the bearing cartoon
wants, up from the baseline to the first row, its NEGATION. Three conventions
meeting at one function is exactly where a sign error hides.

### The position indicator (HALCYON-INSTRUMENT 7.7; I-5b)

`indicator.rs` is a STATIC report of scroll position, and it is defined as much
by what it refuses as by what it draws: no fade, no drag, no click-to-jump, no
focus of its own, no ink change on hover. Wheel and keys scroll as they always
did; this only says where the view is. Instrument only -- the legacy tile has
none, and `Sheet::indicator` is what the painters key on; a raw full-screen
application owns its grid and gets none either (14.7).

The 8 px lane is reserved INSIDE the content viewport on overflow, so text never
sits under the thumb -- an explicit, deliberate replacement for the CSS's
platform-dependent `scrollbar-width: thin`, at the cost that line breaks may
change when it appears. No track is drawn (the body keeps its own ground); the
thumb is 3 px wide, inset 3 from the right and 4 from either end, at least 24
tall, `dim`, rectangular, and scaled through the sheet's `ipx` like every other
logical size. **Follow-tail puts the thumb's END exactly at the tail inset, and
while the reader is back in history an append keeps them there -- so the
indicator never reports "at end" until they return.** The picker reuses the same
arithmetic through `thumb_raw` with its own smaller floor (`PICKER_MIN_THUMB`).

### Bounded service transport (HI-1)

Both media servers now explicitly mark accepted connections nonblocking and use
[[sub-halcyond-service-wire]] for framing, reply offsets and bounded turns. A
partial reply is retained until writable; complete buffered input makes the UI
loop runnable without another read edge. Connection order rotates within the
shared service deadline. The session server transfers its listener and accepted
handles into PollWorker and appends one notification fd to the UI poll set.
Retirement keeps handles alive until the old poll returns; server Drop joins.
The console keeps direct polling/RAII close. A published session-service failure
ends the posting compositor: closing a listener alone cannot unpost a service.
The image residual charges the worker's 72 KiB reservation. Existing one-console/
two-session capacity and routing/image rules remain; there is no live clipboard
endpoint. The full 38-connection ledger and session recovery remain separate
activation obligations.

### The inline-media place channel (I-47; the `view` reader side)

halcyond receives decoded rasters from a short-lived `view` process and injects
them into the transcript as `Item::Image` blocks (rendered by the already-built
`cartoon::Op::Image`). The DECODE runs in `view`, never here (the blast-radius
amendment; see [[sub-view]] for the writer + the `inlinewire` contract) -- so
halcyond's exposure is a bounded WRITE of untrusted bytes, not a codec.

- **The server** (`placesrv.rs`, the console `rs_main` path only): once the
  console is up halcyond posts `/srv/halcyon` (a minimal 9P2000.L service; it
  holds the console renderer's `MAY_POST_SERVICE` grant, joey ORs it beside
  `CONSOLE_RENDERER`). The namespace is two nodes -- the root dir and a
  `place` file, written with a picture and read for the channel's current
  per-image limit (2026-09-29). The listener + live conns join the loop's unified
  `poll(2)` (a write wakes the renderer at once), and one non-blocking
  `service()` pass per loop accepts + drains complete frames, exactly like the
  console drain (the same one-pass inject latency). The 9P codec is the shared
  `libthyla_rs::ninep` server codec; the dispatch/fid/frame-read shape is
  nocturned's (`usr/nocturned/src/server.rs`, not yet dossiered).
- **The limit read** (2026-09-29, HALCYON 14.7's refinement of that date): a
  `Tread` on `place` answers the per-image cap the channel's admission applies
  to a new transfer -- `max_pixels` on the console (`set_max_pixels`),
  `budget.limits.new` in a session -- as `inlinewire::limit_read`'s window:
  ASCII decimal and a LF at offset 0, end of file past the text. `h_read` checks
  what it checked when a read answered end of file (a known, opened fid that is
  not a directory) and allocates nothing. The figure tells a pane's programs the
  display's size and the pane count, which they can already see; on the console
  channel, which has no peer gate, it tells any principal that can open
  `/srv/halcyon` the same. `view` reads it and reduces its raster before the
  upload ([[sub-view]]); the fit legs of `ls-gfx-inline-view` and
  `ls-gfx-session-image` exercise both servers.
- **The accumulator** (`inlineaccum.rs`, the PURE, host-tested brain): a `place`
  write carries an `inlinewire` header (magic/format/w/h) then the ARGB payload.
  `PlaceAccum::write` validates the header -- magic, `FORMAT_ARGB8888`,
  dimensions, and a heap-safe per-image pixel cap (`PLACE_MAX_PIXELS` = 1 Mpx,
  deliberately BELOW `inlinewire::MAX_PIXELS`, so a decoded raster cannot crowd
  halcyond's 64 MiB working budget) -- BEFORE it allocates a byte of payload, and
  `reserve_exact`s the exact `total_len` so the buffer never Vec-doubles (the
  audit-F2 2x overshoot); accumulates sequential writes bounded by the header's
  own declared total; and on completion yields the `w*h` ARGB `Vec<u32>` for
  `Transcript::inject_image`. A clunk mid-transfer discards the partial; a
  malformed / over-cap / non-sequential / trailing-past-total write is refused
  (Rlerror) and the transfer torn down. This is the format-fuzz surface, and it
  is where the tests live (Invariants + Tests below).
  - **The heap budget** (audit F1/F4, the OOM the round found + closed): the cap
    bounds ONE image; `MAX_CONNS` = 1 bounds how many accumulate at once (one), so
    with `reserve_exact` the whole place path peaks at `8 bytes x pixels` (a 4 MiB
    accumulator + a 4 MiB completion `Vec<u32>` at 1 Mpx). The per-image cap is
    DISPLAY-ADAPTIVE (`main.rs place_cap_for` -> `PlaceServer::set_max_pixels` each
    loop): the atlas scales with the scanout (~6 MiB at 1280x800, ~18 MiB at 4K),
    so the cap is the budget RESIDUAL after it -- holding the full 1 Mpx (native-size)
    through 2560x1600 (the operator's HiDPI) and shrinking only past ~3K, where a
    fixed 8 MiB place peak beside the ~18 MiB atlas + 32 MiB transcript would
    OOM. The round-1 defect was `MAX_CONNS`=4 x a doubled 16 MiB = the whole heap;
    the round-2 F4 refinement was the atlas term. Raising `MAX_CONNS` requires a
    real cross-connection byte budget -- do NOT bump it alone.
- **Authority** (the console spike): none beyond reachability. Injecting an image
  into the console transcript is at parity with writing text to `/dev/cons`
  (which any holder of the console already can), so the spike gates on
  format-fuzz safety + the resource bound, not a peer-identity check; the
  per-pane token + quota land with the session-path channel (below).

#### The session-path channel (I-47, HALCYON.md 14.7.2; the per-user, per-pane deployment)

The `--session` compositor owns each tile's transcript itself (the RICH tier),
so inline media in a session tile needs a session-side place server that ROUTES
each raster to the tile it came from. `paneplace.rs` (the syscall shell) +
`paneroute.rs` (the PURE, host-tested routing core) provide it; the payload core
(`inlineaccum` + `inlinewire`) is shared with the console spike unchanged.

- **One per-user service** `/srv/halcyon-<user>` (`PanePlaceServer::post`;
  `session_user()` reads `/env/USER` and takes the names that corvus gives a new user
  (`user_ok`, held to corvus's own rule by a test; a dot was refused until 2026-12-25), login seeds it and grants
  `MAY_POST_SERVICE` one hop). A failed post degrades cleanly -- the session runs
  with inline media unavailable.
- **The per-pane token is a PATH COMPONENT.** For each tile the compositor mints
  a fresh CSPRNG `u128` (`mint_place_token` -> `t_getrandom`), `register`s
  `token -> leaf` in the server, and writes the FULLY-RESOLVED address
  `/srv/halcyon-<user>/<hex(token)>/place` into that pane's `/env/HALCYON_PLACE`
  in `SessionTile::spawn` -- BEFORE `cmd.spawn()` so the child snapshots it via
  the per-Proc `/env` copy-at-spawn (`env_clone_into`), and REMOVED after so the
  compositor's own `/env` and the next tile's snapshot stay clean. Every program
  in the pane (`ut`, then `view`) inherits ITS pane's address transitively. It is
  unguessable, but not a secret among the principal's panes: any Proc of the
  principal reads it through `/proc/<pid>/environ` (the authority invariant below).
- **The namespace is dynamic** (`paneroute::walk_child`): the root's children are
  the live token dirs `<hex>` (validated against the routes map, fail-closed
  `E_NOENT` on an unknown/dead token -- `parse_hex32` accepts ONLY the canonical
  32 lowercase-hex spelling, so a token has no alias) and, where the interaction
  service is built, `own` with its one file `interaction`; each token dir holds a `place`
  written with a picture and read for the limit. HPL2 adds a placement ID to the raster header; the routing token stays
  outside the payload and is checked at the walk.
- **One authority axis; the token routes.** The PEER-PRINCIPAL gate at accept
  (`t_srv_peer`, inline in `PanePlaceServer::service`) is the authority: a
  connection whose peer is not the session's own user, alive, is refused,
  fail-closed, so no other user places into the session. The token only routes
  ([[dec-2026-09-29-inline-media-one-principal]]). A `view` runs AS the user
  (tiles never elevate, `!T_CAP_SET_IDENTITY`), so a legitimate write always
  passes.
- **Routing + TOCTOU.** Completions are TAGGED with the target leaf
  (`PaneCompletedImage { leaf, .. }`); the compositor drains them each loop and
  stores into `tiles[leaf].tile.media`. A standalone `inline-image` object
  caption in the tile's text stream selects the raster at its ordered position. A token whose tile closed between
  walk and completion resolves to nothing at completion -> the raster is DROPPED
  (the pane is gone), never misrouted. `unregister_leaf` drops a closed tile's
  route at every reap site (the surface-event reap, the ingest reap).
- **The DoS floor.** `MAX_CONNS` = 2 bounds concurrent transfers (a third
  connection is refused at once, since 2026-10-04); the per-image cap is `place_limits(..).new`: the same heap residual
  as the console DIVIDED by `MAX_CONNS`, or less when the account has not the room, so the aggregate in-flight
  (`MAX_CONNS x per-image-peak`) stays within the residual at every display scale
  -- a static bound, no cross-connection byte sum, `inlineaccum` untouched. The
  per-pane stored budget is split equally between transcript and raster cache.
  The cache holds at most 64 images and evicts FIFO under byte pressure. Missing
  rasters render the original caption. The cache says which images came and went
  (`insert`, `set_limit`), and `Tile::pictures_changed` has the blocks with their
  captions (`captioned`) laid anew, a reader's too. Until 2026-12-30 every picture dropped every height, so
  each frame behind one laid the whole history (S29-824). Until the next frame
  such a block cannot be laid as it was painted: a click on the live tile finds no object
  in it (`lay_painted`), and a selection that begins in it takes its line from the block as
  it is now (`lay_want`, S29-826);
  ID zero is reserved for console direct insertion.
- **Finished images wait for the UI, and the next image for them.** The mailbox keeps
  two of them (`completed`), which the UI empties once a pass. A pass can take long: a
  tile that is being built holds it up. Until 2026-12-30 every write was answered E_BUSY
  meanwhile, and `view` said that the channel had refused its picture, with memory to
  spare (S29-809). Now `Room::of` (`inlineaccum`, pure) tells three cases apart. `Now`.
  `No` (E_NOMEM): the transfers beside this one leave no room for it. `Later`: only
  finished images are in the way. The write then stays unread at the head of its stream
  (`Dispatch::Wait`, [[sub-halcyond-service-wire]]).
  A transfer never waits for another transfer, or two that are half here would wait for
  good. `Mailbox.turn` moves with what the mailbox says to that judgement (an image taken
  or dropped, the limits, the routes), and each of these wakes the owner. A connection that
  waits keeps the `turn` it was judged by and what the other connections had reserved
  (`Conn.judged`); it is served again when the first is another or the second has fallen,
  and asks its descriptor for nothing before. A peer that hangs up meanwhile and lives has
  its request run in its turn like any other (votes M58, M62). Poll would report the
  hang-up for good, so the connection is left out of it (`Conn.hung`), and the owner asks ten
  times a second whether the peer still lives: a process closes its files before it counts
  as dead. A Tflush behind a write that waits is read after it, with the UI's next pass at
  the latest; `view` catches no note, so an interrupt ends it at once. The UI's pass can
  lower the limits before it takes the images, when a tile opened: a header over the new
  limit is refused, and `view` reduces its picture and sends it again ([[sub-view]]).

## Data structures

- `Transcript` -- zones -> `Block`s (cells + styles + objs + tables); the
  streaming feeder with the escape-holdback scanner (`safe_cut`); the block
  deque with `ITEM_OVERHEAD`-charged per-line cost and eviction.
- `Tile` -- one leaf's live `grid.rs` buffer (fixed rows x cols `vt::Cell`, the
  OOB-drop) + a scrollback `Transcript`; the per-block HEIGHT cache (`heights`,
  keyed by width, aligned to the frozen deque) driving the windowed render.
- `DownQueue` (`downq.rs`) -- the per-tile down-channel: keys bounded to
  `DOWN_PENDING_MAX` (4096 B, drop-newest), the geometry record never dropped
  (latest-wins, ahead of keys), delivered one byte per ready POLLOUT.
- `EventRing` (from [[sub-libtapestry]]) -- the one SQPOLL session + ring every
  surface shares.
- `PlaceServer` / `Conn` / `PlaceAccum` (`placesrv.rs` + `inlineaccum.rs`, I-47) --
  the `/srv/halcyon` listener + its bounded conn table (`MAX_CONNS` = 1 -- the
  console spike drives one `view`; a second connection waits, bounded acceptance;
  the audit-F1 heap-budget term, each fid table `MAX_FIDS` = 8) + the
  per-connection single-in-flight place accumulator; completed rasters queue in
  `PlaceServer.completed`, drained per loop into `Transcript::inject_image`.
- `PanePlaceServer` / `Conn` / `Fid{node}` (`paneplace.rs`, I-47, the session
  deployment) -- the `/srv/halcyon-<user>` listener + `routes: BTreeMap<u128,u32>`
  (token -> live leaf) + `principal` (the accept gate) + `user` (the addresses it
  hands panes) + `limits`; `MAX_CONNS` = 2. A fid's node is
  `paneroute::Node` (`Root` | `Dir(token)` | `Place(token)` | `Interaction(token)` | `Own` |
  `OwnInteraction`); completions are
  `PaneCompletedImage { leaf, w, h, argb }`. `paneroute` (PURE): `hex32` /
  `parse_hex32` (the canonical 32-lowercase-hex token codec) + `walk_child` (the
  fail-closed namespace walk) + `Quiet`, the counter that lets a repeatable
  diagnostic through at its 1st, 2nd, 4th ... occurrence (the server's `diag`
  holds one each for an accepted and a refused connect, a walk to an unrouted
  token and an upload whose pane has closed; the session loop holds one each for
  a placed and a cache-refused upload, and the console loop one for a placement).
- `LaidBlock` (`layout.rs`) -- a laid block's lines, rects, `blobs` (its
  resampled rasters, one per cached image and size) and `images` (`LaidImage {
  blob, x, y }`, a placement of one of them, shown at its raster's size:
  `LaidBlock::image_size`).
- Budget constants: `SESSION_SCROLLBACK_BUDGET` = 32 MiB (shared by tile count
  via `set_max_cost`), `OPEN_BLOCK_MAX_COST` = 512 KiB (freezes a newline-free
  open block), `POLL_MAX_NFDS` = 64 (the unified-poll fan cap), `DECLARE_TRIES`
  = 40.

## Concurrency

Single-threaded. The event loop is one thread over an `EventRing`
(`Rc<RefCell>`) plus the pipes; no locks. The session loop's fan-out is bounded:
the unified poll registers a POLLOUT entry per tile with pending input, stopping
at `POLL_MAX_NFDS` (64; 1 ring + 32 up + 32 down = 65 would return -1, read as
"compositor gone"). The down channel drains one byte per ready POLLOUT
(`DownQueue::drain_down`: POLLOUT means >= 1 free byte, a one-byte write from the
sole writer cannot block -- a parked compositor is a dead seat).

## Invariants enforced

None of the enumerated §28 invariants directly -- halcyond is a userspace
client that UPHOLDS, not enforces, the display's security posture (the audit
anchors are the H-2 / H-3b / H-3c / H-3d / KT-1 trigger rows +
`vault/record/audits/adt-kt1-r{1,2,3}.md`). What it upholds, prosecuted below:

- **The streaming property**: any chunking of a byte stream yields the identical
  transcript. `safe_cut` protects the escape OPEN at buffer end (the last-ESC
  heuristic was a real bug -- an OSC's ST is itself a later ESC). The
  byte-by-byte fingerprint test is the regression.
- **The robustness contract** (BEACON.md, inherited): never panic, never buffer
  unboundedly (`FRAME_MAX + 16` flushes an over-long partial), every malformed
  reference skips fail-safe.
- **Span hygiene**: Beacon spans die at block boundaries; the SGR pen persists.
  A program dying mid-`em` must not restyle the next prompt.
- **Freeze-mid-`pre` style-index soundness** (PL-arc audit R1 F1 [P0] + R2 F6;
  the freeze/pre interaction is format-fuzz class). When `freeze_open` freezes an
  open block while a `pre` is open, the pre is finalized INTO that block -- the
  one whose `styles` vec its cells' style indices name -- never carried to a
  fresh block. `intern_style` is append-only / degrade-to-last, so a handed-out
  index survives even a ScrollOff interning more styles into the block before the
  freeze; `self.open` is reassigned in exactly the one `freeze_open`
  `mem::replace`. Both freeze triggers reach the arm and are now
  regression-witnessed: the tile-split `set_max_cost` and the
  `finalize_scroll_pending` ScrollOff. A stale index otherwise OOB-panics
  `layout_block` (`len is 0 but the index is 0`).
- **The grid containment**: an untrusted tile's OOB cell write is dropped, the
  cursor clamped.
- **Aside containment** (format-fuzz class, 2026-09-29): an aside nests no block
  op, by the same `held()` guard as a `pre`, so no stream makes one gather a
  heading, table, `pre` or zone, or freeze at a zone frame; and neither opens
  inside a heading, whose close the guard would swallow. The block-spec
  registry is bounded at `MAX_BLOCK_SPECS` = 32, however many asides and `pre`s
  a stream opens.
- **One caret predicate, two consumers** (I-8c-2): `Tile::paints_caret` is
  what the painter asks AND what the blink's dirty rule asks, so a step can
  never mark a tile that shows no caret (a retained tile repainting twice a
  second to display nothing) nor skip one that does. Because the painter calls
  that predicate, the host witness cannot test the two for AGREEMENT -- that
  is a function equalling itself -- so it walks the fate x cursor-visibility x
  profile matrix against an expectation written from 14.6 directly.
- **Budgets bound memory against any input**: block eviction + stored cost
  (`ITEM_OVERHEAD` per line, `CELL_OVERHEAD` per cell of a table's row,
  `OBJ_OVERHEAD` per object, `BLOCK_OVERHEAD` per block of the history: a cell of
  one letter takes 72 bytes of the heap, a block that says one line some 350, and
  most of a shell's blocks do. A history takes no more than an eighth above its charge,
  `a_history_takes_no_more_than_it_is_charged`). Rows land in a tile's block after its
  freeze, so its list of items grows by one place at a time there. A tile keeps nothing of an open table's
  cells but the column (`TableCap::col`): its rows are on the grid) + a per-block line cap + `OPEN_BLOCK_MAX_COST`; in
  the session one `SESSION_SCROLLBACK_BUDGET` shared by tile count, evicting AT
  ONCE.
- **The place channel validates before it allocates** (I-47, format-fuzz class).
  `PlaceAccum` parses + fully validates the `inlinewire` header (magic, format,
  dimensions, and a heap-safe `PLACE_MAX_PIXELS` cap tighter than the wire's own)
  from the 32-byte `HPL2` header BEFORE buffering a payload byte; each write is
  sequential-only and cannot grow the buffer past the header's declared total;
  a clunk mid-transfer discards the partial. So a hostile / oversize / truncated
  place-request can neither drive a large reserve nor exhaust the renderer's
  working budget -- it is refused (Rlerror) and the transfer torn down.
- **The session-path channel admits only the session's principal and never
  misroutes** (I-47/I-1, the `--session` deployment;
  [[dec-2026-09-29-inline-media-one-principal]]). The accept refuses any peer that
  is not the session's own user (`t_srv_peer`, fail-closed): that is the authority
  axis. A place-request lands only in the live pane whose routing token it walks
  (a CSPRNG `u128` path component, written into the pane's `/env` before its
  spawn), validated fail-closed at the 9P walk against the live routes map; a
  completed raster whose tile is gone is DROPPED, never misrouted. The token is
  routing, not a secret between one principal's panes: any Proc of that principal
  reads it through `/proc/<pid>/environ`, as it can already write any pane's pts
  (Plan 9's rio posture). The aggregate in-flight is bounded statically
  (`MAX_CONNS x` the residual-derived per-image cap); each tile's `InlineCache`
  holds at most 64 rasters in half the tile's content allowance and evicts its
  oldest, the caption staying as text.
- **What a block lays is bounded by the cache, not by its rows** (I-47 (d)).
  A layout resamples of a placed image the rows that its `View` keeps, once the walk is
  over, and placements of the same rows of a cached image at one size share the raster
  (`LaidBlock.blobs`, `LaidImage`); the frame's blob table shares it too (`cartoon::Blob`
  counts its holders). It is had by a reservation that can be refused: the place is then a
  plain rect for that frame. `View::Text` resamples nothing and
  vouches for no row when the block shows an image. The live tail is kept between frames for
  the click's sake, with all its lines and no picture; the frame lays it again for the view
  when a picture is in it, and the blob table goes once the frame is painted. Before that a
  session held two whole copies of the last picture it had shown: 8 MiB of the room that the
  limit for the next one was made of (S29-625, measured with a picture of 256 x 4096).

## Error paths

A tile's crash is contained (frozen affordance), not fatal. The place servers
(`placesrv`, `paneplace`) serve a connection whose peer hung up to its end
through the shared pump ([[sub-halcyond-service-wire]]; vote M58): POLLHUP and
POLLERR no longer close it before its buffered requests run, only POLLNVAL does.
paneplace does so only while the peer lives: it asks again who its peer is before
every request, a dead peer fails that, and the refusal closes the connection, so
a dead peer's backlog goes with it (vote M62). placesrv asks nothing per request
and drains fully.
A refused claim
(surface pool at cap) closes the leaf rather than leaving the keyboard routed
into a focused empty leaf. A refused `session on` runs undeclared. A refused
chrome/menu/status mint or verb is said once and retried on the next reconcile.
The down queue drops the NEWEST key past `DOWN_PENDING_MAX` (said once) but
NEVER the geometry record (a dropped Resize stranded the tile at the old size,
B2-F3).

## Performance

One render brain (a `GlyphSource` + the Daylight sheet + cartoon) reused across
the console and every tile. The windowed render (`Tile::render`) lays out only
the blocks intersecting the view plus the live screen's (one other alive beside
it), off the per-block HEIGHT cache, which holds the open block too; a row that
leaves the screen has the block it lands in laid again, 256 lines of a plain
output at most (`TILE_LINES_PER_BLOCK`), and of an output of empty lines the
4,096 of the block's cap -- the fix for the round-2 P1
where the whole-history layout transient was ~1.8x the retained bytes and OOM'd
a session whose STORED bytes were well under budget
([[haz-budget-stored-not-derived]]). v0 presents full frames; damage-rect
presents are a recorded optimization.

## Prosecution

- **The decoder / parser against hostile input.** Malformed / oversize /
  truncated Beacon frames and record streams; the grid OOB-drop; the streaming
  fingerprint across every chunk boundary; the span-death at block boundaries.
- **The budgets against a flooding producer.** `ESC [ N S` and `?1049h/l`
  amplifiers reach the tile through the same [[sub-kaua-term]] bound; here the
  per-line `ITEM_OVERHEAD`, `OPEN_BLOCK_MAX_COST`, and the shared `set_max_cost`
  (evicting at once) bound the retained set, and the windowed render bounds the
  transient.
- **The caret's blink at the predicate, not at the painter** (I-8c-2,
  `the_caret_blink_reaches_the_paint_and_its_predicate_matches_it`). The
  fate x cursor-visibility x profile matrix is asserted against an expectation
  written from 14.6 itself, because the painter CALLS `paints_caret` -- so
  requiring the two to agree requires a function to equal itself and can never
  fail. Measured: the retained-tile conjunct dropped from the predicate trips
  the `14.6 at Ended(3) cursor=true inst=true` assertion, which the agreement
  form could not see. The resting value inverted at both `Tile` literals also
  trips `the_legacy_render_is_pinned`, which is the
  positive statement of the same thing: `caret_on: true` leaves the whole
  pre-blink render byte-identical.
- **The identity of spawned tiles.** halcyond spawns every kaua-term with
  `.caps(!T_CAP_SET_IDENTITY)`; the kernel intersects with login's `SHELL_CAPS`,
  so no tile program can spawn as another principal (the C-F1 P0: `Command`
  inherits all caps by default). The terminal host additionally receives
  T_SPAWN_PERM_SEAL atomically at spawn, before its first instruction. Its
  ordinary slave-side application uses the default unsealed spawn; H3+C clears
  seals across that child boundary. No authority binding or clipboard endpoint
  is activated by the seal alone.
- **The declared seat.** The takeover rule (idle vs hosting), the retry +
  undeclared fallback, the re-declare after the first mint; a refusal must never
  exit into the login loop.
- **Death containment.** A clean exit closes the leaf; a crash freezes the tile;
  the `closed` set prevents respawn; the whole must not end the environment.
- **The down channel.** The sole-writer POLLOUT one-byte discipline (never
  blocks); the geometry record never dropped; the POLLOUT set capped at
  `POLL_MAX_NFDS`.
- **The tree's ONLY exhaustive match over `cartoon::Op`.** `tile.rs`'s
  legacy-equality tuple projection is the single place that enumerates EVERY
  op -- every other consumer filters with `_ => None` -- so it must gain an
  arm whenever cartoon's op set grows. It lives under `#[cfg(test)]`, and
  that is the part to prosecute: **a guest build never catches the omission**,
  because the match is not compiled for the guest at all. Only a host test
  run does. Grown at I-8a (`RectAlpha`, `Glow`) and again at I-8b-3b
  (`Blur`); a future op added without touching it fails nothing until
  somebody runs the host suite.

- **The place channel against a hostile writer** (I-47). The `inlinewire` header
  parse (validate-before-allocate); the `PLACE_MAX_PIXELS` heap cap; the
  sequential-only, bounded-by-declared-total accumulation; the discard on a
  clunk / a malformed-write teardown; the bounded conn + fid tables; the
  single-in-flight-per-conn guard; a flood of refused connects or walks to
  unrouted tokens costs the console a line per power of two, not a line each
  (devsrv admits every 9P-mode connect, so another principal can knock). The
  accumulator is `inlineaccum`, host-tested adversarially (Tests).

## Seams

- Raw-VT panes (H-3; `raw_vt_intent` latches today), compose (H-5), the vk
  executor + the display-list wire (H-6) are unbuilt.
- **Inline images are BUILT** (I-47), on BOTH deployments: the console spike
  (`/srv/halcyon`, single service, `placesrv.rs`) AND the per-user SESSION-path
  channel (`/srv/halcyon-<user>` + per-pane token routing + the peer-principal
  gate + the residual/`MAX_CONNS` cap, `paneplace.rs` + `paneroute.rs`) --
  the transcript emits `Item::Image`, rendered by `cartoon::Op::Image`, and JPEG
  (the `view` decoder) + `--fullscreen` (`gallery`) are done. Remaining
  inline-media seams: `Embed` (the out-of-band pixel surface for video). See
  [[sub-view]].
- The session-tier settings verbs (the settings push) are unbuilt.
- The 14.5 dialog family's DIRTY-close variant (`This tile has unsaved
  changes.`) and its one-line prompt have no producer: no program declares
  itself unsaved, and Rename waits on the workspaces mechanism. The
  running-job variant and the keyboard reference both landed at I-7b.
- Damage-rect presents are the recorded present-path optimization.

## Caveats

- **FIXED 2026-11-04: Alt reached no tile.** `map_key` took no modifiers, so Alt-P arrived as a plain `p` and ut's paste key could not be pressed on any real session. `ls-ut-paste` was green past it because it writes `ESC p` to its own pts. Alt now stays on a rune, and kaua-term sends the ESC.
  Alt stays only on a printable ASCII rune (audit round 5): ESC before a control byte reads
  back from a tile's parser as Escape alone, and Nora would leave Insert on Alt-Backspace.
  `[` and `O` are out too (round 6): ESC before either opens a sequence, and the next key is
  eaten as its parameter.
- **FIXED 2026-12-28: no program in a tile got a function key.** `map_key` knew ten keys without
  a rune and refused the rest, so F1 to F12 were dropped and Nora's debugger keys did nothing in
  Halcyon; Shift, Ctrl and Alt were taken off an arrow, and Shift+Tab was a plain Tab. The seam and
  kaua had words for all of them. The keys without a rune carry their modifiers now, in the
  parameter of their own sequence, so the ESC that Alt puts before a rune is not needed.
  `a_key_without_a_rune_reaches_a_program_with_its_modifiers` sends each through kaua-term's encoder
  and kaua's parser. The console renderers had tables of their own, here and in [[sub-aurora]], with
  the same gap: there is one now, `kaua_term::key` ([[sub-kaua-term]]).

- `GlyphSource::regen()` must be the ONLY eviction: cache, table and pages move
  together; the executor's gen check is the belt.
- The layout cache keys (width, sheet.gen, atlas gen) by block id; the open
  block + pending line NEVER cache.
- The consfeed held-queue discipline is aurora's #129/#135/#136 verbatim; its
  policy lives in `input.rs` so the host tests pin it -- do not inline a
  "simpler" retry loop in the bin.
- The held-feed demux starvation (`memory/bug_held_feed_path_never_demuxes.md`)
  is ADDRESSED by the SQPOLL ring (KT-1.5b-i): the kernel poll-thread demuxes
  the console's parked reply on a frame-boundary deadline independent of
  halcyond's loop branch. A targeted repro is owed.
- **Currency (2026-09-29): this dossier was edited for TC-1, TC-1b, FL-1 and the aside only.** The halcyond
  changes between 2026-09-17 and 2026-09-22 (about 940 lines of `tile.rs`
  alone) are not yet described here, beyond what earlier sections already say.
  Dating this edit stopped `quaestor stale` from flagging the dossier, so the
  debt is recorded here instead.
- The byte-fed console lays its pending line (`pending_block`) as a block of
  its own. While an aside is open, the line not yet ended sits below the
  frame, outside it, until its LF moves it in (aside audit r1 F4; cosmetic, the
  console path only, since a tile's pending text is on its grid). A `pre`'s
  lines there wait for its close. Tracked in OPEN-BUGS.

## Tests

- **One flow (2026-12-28).** `the_flow_is_the_same_whatever_has_left_the_screen`
  tells a small and a very tall tile the same random session, chunk by chunk, and
  wants the same lines, grounds, rules and badges at the same places from the
  oldest row to the prompt, in both profiles. The programs in it are untidy on
  purpose: frames left open or never opened, a frame in the middle of a line,
  lines written over, zones in zones, a program's own marks, wide characters,
  text without a zone, a rule that no zone holds, pictures;
  `..._across_the_cuts_of_a_long_zone` the same with zones of several blocks, and
  `..._when_a_program_writes_over_its_lines` with rows above the last changed,
  inserted and deleted (at one width: what stands below the cursor, a low screen
  drops when it is cut anew). The parts alone:
  `the_blocks_of_a_flow_are_laid_as_one_would_be`,
  `a_table_that_is_cut_hands_its_columns_down`,
  `a_line_lands_with_its_own_zone_whichever_is_open`,
  `a_long_zone_has_one_class`,
  `a_command_that_says_only_empty_lines_stays_within_the_budget`,
  `a_failed_commands_exit_stands_under_its_own_output`,
  `a_badge_from_before_an_erase_stays_in_the_history`,
  `a_rule_whose_line_has_left_the_screen_is_placed_once`,
  `the_exit_of_a_command_that_held_another_stands_under_its_last_line`,
  `a_badge_goes_with_the_rows_it_landed_behind`,
  `a_page_leaves_the_history_above_it_closed`,
  `a_long_zone_is_not_cut_inside_a_span`,
  `what_lands_in_a_finished_block_is_charged`; and the
  work: `a_key_behind_a_long_output_lays_little`, `an_eviction_lays_nothing_again`,
  `a_history_of_empty_lines_is_not_walked_at_each_paint`. The mirror's half of a
  resize: `the_mirror_slides_as_many_rows_as_the_producer` (4,000 random screens,
  each cut twice).
- **The pointer in a card (2026-12-28).** `a_double_click_on_an_object_chooses_nothing`,
  `a_tremor_does_not_take_the_choice_from_the_keyboard`,
  `a_double_click_answers_no_question` (dialog),
  `a_double_click_picks_no_theme` and `a_long_list_stands_still_under_the_pointer`
  (picker); the wiring, which no host test builds, in `ls-halcyon-menu-click`: an
  object's menu at three heights, and a press on `Close tile` under a hand at rest.
- **HI-1b, September 24:** 335/335 Halcyon library tests pass on Linux/aarch64,
  including nine clipboard storage tests for generations, pinning, ownership,
  deferred publication, cancellation, expiry and capacity bounds. Evidence:
  `work/hi1b-pi-deadline-fixed.log`. No live clipboard adapter is tested yet.




- **The I-47 close (2026-09-29): 445 lib tests, all green.**
  `a_block_lays_one_raster_per_picture_and_width` (one picture on the page and in
  an aside, a second on the page, in one block: three rasters, each placement its
  own; red with the size, or the id, dropped from the key) and
  `a_picture_named_by_many_rows_is_laid_once` (one obj held open over 2,000
  lines naming a 64x64 picture: 2,000 placements, one raster, one frame copy;
  red with the reuse removed, and red with `inline_image_lays_renders_and_reflows`
  when `render_block` copies per placement) and
  `a_repeated_diagnostic_is_written_at_powers_of_two` (red when `Quiet` lets
  every line through).
- **The aside (2026-09-29): 442 lib tests, all green** (host, `cargo test -p
  halcyond --lib`). Byte-fed: `an_aside_s_lines_carry_its_episode` (the line
  pending at the open is outside, the one pending at the close inside, two
  asides are two episodes), `an_aside_nests_no_block_op` (a heading, `pre`,
  table, zone, rule and program mark inside are ignored, `em` still styles),
  `a_shell_mark_ends_an_open_aside` (`exit` and `cmd`),
  `an_aside_goes_on_across_a_continuation_freeze`,
  `a_block_op_inside_a_heading_is_ignored` (a `pre` and an aside; the
  heading's close still ends it), and
  `random_streams_keep_each_aside_s_lines_together` (400 seeded streams of
  every block op in any nesting, a 6-line block cap: one aside's lines are one
  run, across blocks too). Cells mode:
  `random_frames_keep_the_block_registry_in_step_with_the_held_block` (the
  last spec is open exactly while a block is held, no other ever is),
  `the_block_spec_registry_is_bounded` (1000 opens hold 32; the rows of gone
  specs share `UNKNOWN_EPISODE`, so an aside's two serials and a pre's two
  still join), `an_aside_on_the_live_grid_is_one_frame`,
  `an_aside_s_rows_keep_their_episode_when_they_scroll_off`, and the rewritten
  `a_blank_line_inside_a_pre_stays_inside_it_on_the_live_grid` (one island
  across the blank row; two `pre`s with a blank row between, and two on
  adjacent rows, are two). Layout:
  `an_aside_is_a_hairline_frame_at_a_pre_s_margin_and_padding` (Instrument: 18,
  15 / 17, 720, a word too long for a line broken exactly at the inner edge),
  `an_aside_under_the_legacy_sheet_takes_the_island_margin_and_padding`,
  `two_asides_back_to_back_are_two_frames`,
  `an_inline_image_in_an_aside_stays_inside_its_frame` (and, one variable away,
  at the page width outside one). Sabotage: 25 mutants over the
  guards, the episode counter, the registry, the scroll-off episode, the tag
  bit, the bridge and the frame's geometry (among them the right padding taken
  from the legacy `pre_pad_r`, which is 0), each red on exactly the tests
  predicted for it.
- **FL-1 (2026-09-28): 424 lib tests, all green** (`tools/test-rust.sh
  halcyond`). `the_frame_records_open_and_close_the_hold_and_an_exit_closes_it`
  pins the records' effect on `Tile.hold`;
  `a_slide_split_across_two_reads_is_held_until_its_close` runs lantern's slide
  change through the real vt, producer and wire, cut in two reads right after
  the erase: after the first read the tile holds the blank, after the second
  the slide is through. Sabotage: SyncBegin opening nothing (S12) and SyncEnd
  closing nothing (S14) red both; an Exit that leaves the hold open (S13) reds
  the first. The render step's skip, the witness line, the poll deadline and the
  CONFIGURE close live in the bin and are proven on the device
  (`ls-halcyon-lantern`).
- **TC-1b (2026-09-28): 422 lib tests, all green** (`tools/test-rust.sh
  halcyond`). TC-1b's tests pin the forget (what goes, what stays, the husks,
  the budget, the obj charge, the continuation, the cap's freeze in a tile), the
  selection across front drops, a forget, a wrapped scroll-off, a held half and
  the image insert, and, through the real producer and vt on the seam, every
  resize case the audit rounds raised: rows split from their repaint, the shed
  counted once, the settle, the re-cut window on either screen, a reply at
  another width, a row cut off below, a run held in the window, a reply at an
  earlier, taller size landing between two shrinks, the app's last frame (Esc,
  paint, crop), the shell's frame until an app's first paint (paint, ground)
  and the modal gate.
- **TC-1 (2026-09-25): 340 lib tests, all green** (`tools/test-rust.sh
  halcyond`; the per-module figures below are older). TC-1 added ten in
  `tile.rs`: `a_screen_erase_pins_the_live_tail_to_the_top_of_the_view` (the
  tail at `pad_top` while pinned, the history reachable, back to the flow's
  position after a ScrollOff), `the_pin_is_the_normal_screens_and_only_a_
  scrolloff_releases_it` (the latch), and `a_clear_crosses_the_whole_seam_
  keeping_the_erased_screen_as_history` (vt -> producer -> wire -> tile in the
  operator's shape: the command line that started the deck survives the clear),
  and `a_reset_rescues_a_tile_left_on_the_alt_screen` (RIS on the alt screen
  returns the tile to Normal, moves the main screen's text to history, pins).
  Each was seen to fail: a one-mechanism sabotage sweep of 22 legs redded
  exactly the predicted tests, and the RIS fix's own legs red the rescue test.
  The audit close added six: the Instrument pin (no history above the tail,
  the lane reserved by the floor alone), a pinned tile without history laid as
  a fresh one, a mark on the pinned tail, a pinned tail taller than the view,
  typing after `clear` (ut's `\r ESC[J` redraw files nothing), and a restarted
  row 0 that never glues; a 13-leg sweep redded each as predicted. Round 2
  added four seam tests (vt -> producer -> wire -> tile): a reset on the alt
  screen keeps a held line whole, a one-row tile keeps an autowrapped line
  whole, a restart that changes nothing else still ends the line above, and a
  clear (ED 2, ED 3, RIS) keeps the line row 0 continues; a 9-leg sweep redded
  each as predicted. In-guest: `ls-halcyon-lantern` leg 5.
- **Host: 301 `#[test]`, all green** (re-measured 2026-09-16: transcript 54,
  raster 42, layout 37, tile 30, chrome 27, input 12, rail 11, grid 11, tiles 10,
  status 10, help 10, menu 9, outline 7, picker 7, session_init 6, dialog 5,
  downq 5, indicator 4, select 4). This row read 287 until 2026-09-16, drifted
  in three places (chrome 16 -> 27 with the W-arc's `workspace_header_tests`,
  help 8 -> 10 at I-7b, rail 10 -> 11 at I-8b-1). Re-derive it with `--
  --list` rather than trusting the figure -- and note that `chrome` carries
  TWO test modules, so a naive `::tests::` aggregation silently under-reports
  it by eleven and still sums to a plausible-looking total. **The command needs an explicit host target** --
  `cargo test -p halcyond --lib --no-default-features --target
  aarch64-apple-darwin`, run from `usr/`: `usr/.cargo/config.toml` pins
  `[build] target = "aarch64-unknown-none"`, so without the override the run dies
  at `E0463: can't find crate for 'test'` (this row said otherwise until
  2026-09-15 -- the stated invocation had never been runnable as written). They pin the streaming determinism, wrap/alignment/boxes, the

- **Host: 227 `#[test]` across the lib modules** (measured `cargo test -p
  halcyond --lib --no-default-features`), including **paneroute's 5** (the I-47
  session-path routing core: the 32-hex token codec round-trips; `parse_hex32`
  accepts ONLY the canonical form -- rejecting short/long/uppercase/non-hex so a
  token has no alias; `walk_child` resolves only LIVE tokens and fail-closes on a
  dead one; `.`/`..` climb; the address tail matches the walk) and
  **inlineaccum's 14** (the I-47 place-request accumulator, adversarial:
  `the_limits_gate_the_reused_accum` -- the F2 regression, discriminating
  that a refreshed cap gates a reused accum's next image; plus a
  one-write and a split-write complete
  to the right pixels; bad magic, over-cap dimensions, a giant-claiming header,
  a non-sequential offset, and trailing bytes past the total each Reject; two
  images on one fid; a partial-then-abandoned stays incomplete; and
  `capacity_is_exact_no_doubling` -- the audit-F2 regression that the buffer
  `reserve_exact`s to `total_len` with no Vec doubling -- the
  validate-before-allocate + bounded-accumulation contract). They pin the
  streaming determinism, wrap/alignment/boxes, the
  word-through-executor leg, the held-feed arms, the obj-run walk +
  `run_rect`/`hit_run` agreement, the menu cap + window, the windowed render (a
  warm render lays <= 4 blocks / <= 12 lines for 200 blocks of history; the
  content height equals the whole-history sum), the DownQueue policies, the grid
  OOB-drop, and **both freeze-mid-`pre` triggers** (Invariants): the tile-split
  `set_max_cost` and the ScrollOff `finalize_scroll_pending`, each
  discrimination-proven -- sabotaging the finalize arm OOB-panics in
  `layout_block` (`len is 0 but the index is 0` for the ScrollOff twin, `index 1`
  for the set_max_cost twin), the arm makes both lay out clean.
  `railset` has NO host tests and that is not a gap: it is the bin twin of
  `rail`, and a binary-only module's `#[test]` never runs -- its behaviour is
  witnessed by the in-guest rail legs below.
- **In-guest** (`gate-interactive`, all lever-gated + SKIP-clean on a default
  image): `ls-halcyon` (joey's choice, the rich advertisement, the
  screendump/ink, the split/zoom reflow, the tag bars + the section-4.2 keys,
  the menu open/Esc-heal/click-away/`#wedge` GATE, the command path with the
  draft preserved, the event-set 3-leaf key-swap, `surfaces 1` after zoom);
  `ls-gfx-session` (the session tile spawn, the ingest, caps-probe's two-arm
  identity witness, zoom survival, the geometry legs); `ls-gfx-panes` (the
  negative twins: `role=chrome`/`role=menu` create -> E_PERM/E_INVAL, the gated
  verbs -> E_PERM); `ls-halcyon-instrument` + `ls-halcyon-session-instrument`
  (I-7: the theme control opens a REAL picker -- the mockup's 286 wide, asserted,
  not a stub -- a commit switches the theme live and the rail re-themes under it;
  the console seat says NOT SAVED while the session seat writes
  `$HOME/lib/halcyon/theme`; Super+T reaches the rail owner as a compositor chord
  and Esc dismisses. **I-7b**: the rail's `?` and `Super+/` each open the
  keyboard reference, asserted at the kit's 540 wide AND at a ROW COUNT taken
  from the placement say -- the derivation's witness, since a stub or a literal
  row list falls through the floor the leg checks; Esc dismisses it and its own
  x closes it from this side (`halcyond: help closed`); and on the session seat
  `Super+Q` over a live `sleep` is DELIVERED (`tapestryd: chord close -> rail
  owner`), ASKS with the 14.5 confirmation rather than closing, and a Cancel
  leaves the tile alive to report its job finishing -- the positive witness that
  the cancelled close closed nothing).

## The bar's two numbers -- reading the workspace header (2026-09-15, W-2a)

The status bar has carried `StatusModel.workspaces` / `active` since I-4, and
the painter has always drawn one chip per workspace with the active one as an
ember box (`status.rs`). Both fields were nevertheless assigned NOWHERE: they
sat at their 1/0 defaults, and `rail.rs`'s footer read the same dead 1. W-2a
is the feed, not the paint.

**Where the numbers come from.** `chrome::parse_workspaces` reads the `layout`
file's HEADER -- `workspaces N active K` -- which is the ratified channel for
this (HALCYON-WORKSPACES 4: no `workspace/` subtree exists, and the per-pane
rows below the header describe the ACTIVE root only, so they could never say
how many workspaces there are). `ChromeSet` stores the pair in the same
refresh that already reads the layout for `parse_tree`, exposes it exactly as
`pane_count()` is exposed, and both `model_from` call sites (the session's and
the console's) pass it through.

**Two decisions worth stating, because both could have been made carelessly.**

The parser reads ONLY the first line. A container row says `active=1` with an
equals sign and so could never collide with the header's bare `active` token
-- but reading one line makes that a structural property rather than a
property of the spelling, which is what a later format tweak would break. The
test that pins it is the control of the set: a layout whose header lacks the
tokens but whose rows carry `active=1` must parse as None, and without the
first-line rule it returns Some and the bar lights a chip off a pane row.

`parse_workspaces` returns `Option`, and that Option is carried all the way to
`model_from` rather than being resolved at the parse. A compositor older than
W-1a emits no workspace tokens, and the honest response is "keep whatever
default the model has", not "paint a guess". Resolving it at the parse would
have scattered that decision across two call sites; carried, it is made once.

**The one conversion.** The header is ONE-BASED (`active K`, K in 1..=N)
because it sits beside one-based pane ids and the `01`..`09` the rail paints;
`StatusModel.active` is ZERO-BASED because the painter compares `i ==
m.active` over `0..workspaces`. The subtraction lives in `model_from` and
nowhere else -- an off-by-one here lights the wrong chip, and one site is the
only way to keep that checkable.

**Status: UNGATED.** Host tests 295 (289 before; the six new ones are the
parser's) and the guest build is clean, but no runtime witness reads the bar
yet -- that is W-3's `ls-gfx-session` leg (Super+2 creates, the bar reads 2/2,
Super+1 returns, the bar reads 2/1). Compiling is not verifying.

## A workspace switch tore down the session (2026-09-15, W-3)

Found by reading while building W-3's gate leg, then measured end to end
before the fix: on `Super+2` the compositor logged `workspace switch -> 2 of
2` and halcyond logged `session logout (code 0)`. A workspace switch
destroyed the user's whole session.

**The mechanism is one wrong oracle.** `session::reconcile` builds its tile
plan from `parse_leaves_all(&layout)`, and `plan_tiles` computes `drop = have
- leaves`. Since HALCYON-WORKSPACES W-1a the `layout` file's per-pane rows are
**the ACTIVE root's only**, so after a switch every existing tile is absent
from them: `plan.drop` takes all of them, each gets `teardown()`, and the loop
then breaks on `tiles.is_empty()`. Absence from the rows means "not on
screen"; halcyond read it as "gone".

**The right oracle already existed, and W-1a had said so in writing.**
`live_ids` -- and therefore the `pane/` 9P directory, whose readdir
enumerates it -- is global ON PURPOSE: *"those are resource and addressability
facts, while the `layout` dump is the active root's; do not later reconcile
the two."* halcyond was the consumer that reconciled them by accident. The fix
probes `pane/<id>/geometry` per drop candidate: a dormant tile still walks, a
closed one does not.

**Why the inference was corrected rather than deleted.** `TEV_CLOSE` is
already handled (`session.rs`, the `reap` push) and is the authoritative
signal, so the drop arm is a second, weaker witness for one fact -- normally a
thing to remove. But I could not establish that every path by which a leaf
leaves the tree emits `send_close`, and an unproven claim is not a licence to
drop leak protection. `plan_tiles` keeps its pure contract and its host tests;
its `drop` is now documented as CANDIDATES, and the caller confirms.

**Deleted after all (2026-12-28).** The second witness could speak first. When the
compositor takes a surface whose events nobody read, its pane goes too, and the end
of the surface's events reaches the ring by itself: a pass that had read the layout
before it found no pane, hung the terminal up and ended the program that
`surface_lost` keeps. A guest showed it (`ls-halcyon-tile-lost`; the run before had
the other order). And the claim is established now: in tapestryd a pane ends by the
`close` verb, which sends `TEV_CLOSE` to every surface it unhosts, by `retire`, which
ends the surface's events, or empty (`session_departed`, the reap of a principal's
empty leaves). So `reconcile` ends no tile. Its surface says what became of it.
A close ends the reading of that surface's events: when the end of the stream comes in the
same turn, the tile was closed and has not lost its surface. One case stays the other way
round: a surface whose queue is full of events that may not be dropped is retired by its
close, unread, and the tile comes back in a new pane.

**The bar's witness, same chunk.** `statusset`'s painted say carries the two
workspace numbers, and -- the part that matters -- they were added to the
`key` tuple that decides whether the line is re-emitted. Without that a switch
changing nothing else would repaint silently and no gate could observe the
move. They print RAW: `workspaces N active0 K`, where `active0` is the model's
ZERO-BASED field. Printing the one-based number the header carries would have
made a missing conversion invisible -- the witness would echo the compositor
and agree with itself. (`ws [..]` earlier in the same line is the workspace
SLOT's geometry, an unrelated field that happens to share three letters.) On the
Instrument bar the key has the focused pane's name as well, since 2026-12-25: a native
pane is listed before its program gives it a title (`create`, then `title`), and a bar
painted between the two said the new pane count with the old name and nothing after it.
The working directory and the command are not in the key.

## The existence probe needed a control, and the chips were never wired (2026-09-15, HALCYON-WORKSPACES round 1)

The W-arc's first adversarial round (Opus-5 fallback tier; Fable 5.1 died on
its first call to credit exhaustion) returned two findings on this side of the
seam. Both are fixed.

**F5 [P2] -- the W-3 existence probe read "gone" from ANY read failure.** W-3
had correctly established that absence from the `layout` rows is a statement
about the VIEW, not about existence, and probed `pane/<id>/geometry` against
the global tree instead. But `read_file` returns `None` for a failed open, a
failed read and non-UTF-8 alike, so *"it is gone"* and *"I could not ask"*
were the same answer. A transient failure -- fid budget, a wedged conn, an
interrupted read -- during the reconcile that follows a switch would therefore
drop EVERY tile, latch each id into `closed` permanently (ids are never
reused), and then break the session loop on `tiles.is_empty()`: the same full
logout W-3 fixed, reached from an error rather than a keystroke.

The fix is a **positive control one variable away**, not an errno: no errno is
reachable here (`T_E_NOENT` exists only in libthyla-rs comments). `layout` is
served by the same conn and always exists, so if the geometry probe says
absent AND `layout` cannot be read either, the honest answer is "could not
ask" and nothing is torn down this pass. A tile wrongly kept costs one
reconcile; `TEV_CLOSE` remains the authoritative teardown signal regardless.

**F6 [P2] -- the workspace list and the rail chips were pinned to one
workspace, and the gate leg could not fail.** W-2a fed the header's two
numbers to the BAR and nothing else. Both menu owners opened the list with the
literal `workspace_menu(1, 0)`; `RailModel::empty()` sets `workspaces: 1` and
neither construction overrode it; and choosing a row or clicking a chip only
emitted a `say!`. The real pair was already on the `ChromeSet`, feeding the
bar -- it simply never reached the rail. Because the session gate's leg
asserts only that the menu OPENS and Esc DISMISSES, it passed with the count
pinned at 1 forever: an assertion that cannot fail.

The session renderer now passes `chrome.workspaces()` into both `RailModel`
and `workspace_menu`, and routes both the chip click and the menu choice
through `layout_verb(troot, "workspace <n>")` -- the compositor's W-2b verb,
under this session's own authority, the way every other rail button acts. The
header's `active` is ONE-based and `RailModel.active` zero-based; that
conversion lives at the one construction site.

The **console** renderer (`main.rs`) deliberately stays at one workspace --
`docs/HALCYON-WORKSPACES.md` section 4: *"The console (pre-login halcyond)
shows one."*

## Reading a sparse workspace set (2026-09-15, S4)

The compositor's `layout` header stopped carrying a COUNT and started carrying
the ascending LIST of live workspace numbers, because S4 made a number an
identity and the set sparse. Everything on this side moved with it.

**`parse_workspaces` -> `Option<(Vec<u8>, u8)>`.** The old `k > n` refusal
generalizes to *an `active` that is not one of the live numbers*, and the
header is still refused WHOLE on that: a bar lighting a chip with no workspace
behind it is worse than a bar showing its default. `parse_number_list` refuses
an empty field, a zero, a non-number, a repeat or a DESCENT -- it does not sort
or dedupe a malformed header into a plausible one, because a compositor that
emitted `3,1` is wrong about something and repairing it quietly would hide that
while painting confident chips. A pre-S4 compositor's `workspaces 3 active 2`
parses as the single-element list [3] and 2 is not in it, so the reader fails
CLOSED -- asserted by a test, not assumed.

**The models keep POSITIONS and gain NUMBERS.** `StatusModel.workspaces` and
`RailModel.workspaces` are the list; `active` stays a POSITION into it. The
split is deliberate: a position is what a painter needs (`i == active` over the
chips it lays out) and a number is what a LABEL needs. Before S4 they were the
same value plus one, which is exactly why a sparse set broke the labels. The
number-to-position resolution happens once per consumer -- `statusset::model_from`
for the bar, the rail feed for the rail.

**BOTH chip painters moved.** There are two -- the bar's in `status.rs` and the
rail's in `rail.rs` -- and each labelled by `position + 1`. Fixing one would
have repeated W-1a's F2 shape exactly (a guard on one of two implementations,
with the shipped one forgotten), so both take their label from the list.

**A chip click carries a NUMBER, not a position.** `railset` maps
`RailHit::Chip(position)` through the painted model's list before emitting
`RailAction::Workspace(n)`, so the session hands `n` to the compositor's
`workspace` verb unchanged. Sending the position would switch to the wrong
workspace the moment the set is sparse. That mapping is BIN-ONLY and therefore
has no unit test; the gate is its only witness.

**The test-mode say.** `workspaces <list> active0 <position>`. `active0` is now
the DERIVED position rather than a raw zero-based field, which preserves and
sharpens the original anti-echo rule: the header already carries the active
number, so printing it would merely agree with the compositor, while the
position is a value the compositor never sends. With `workspaces 1,3 active 3`
the witness reads `active0 1` -- neither the number nor a count.

**Bin versus lib, stated because it was quoted wrongly.** `chromeset`,
`menuset`, `railset`, `session` and `statusset` are BIN modules;
`cargo test --lib` never compiles them. Any "halcyond N tests green" figure
covers the lib only -- including through round 1, where F5 (the existence
probe) and F6 (the rail/menu feed) live in bin modules and were witnessed by
the guest build and the interactive gates, never by that count.

## The chip press that resolved to nothing, and a reader with no bound (2026-09-15, HALCYON-WORKSPACES round 2)

**F6 -- a rail chip press was silently swallowed whenever the rail had not
painted.** `railset`'s hit test reads `self.zones`, but the chip arm alone
resolved its NUMBER by indexing the last-painted MODEL (`self.painted`). Those
two are written together on a successful present -- and `painted` is ALSO
nulled on its own by a `TEV_CONFIGURE`, by `invalidate`, by a fresh mint, and
never restored by a dropped present. In that window the press hit-tests fine
against still-valid zones, resolves through an empty `painted` to `None`, and
produces no action, no log and no notice. Every other hit (the mark, the split
twins, the theme control, reset, help, the arrows) still fires, which is what
makes it read as a dead chip rather than a dead rail.

Fixed by keeping the painted workspace LIST in its own field, assigned in the
same place as `zones`, so a hit and its meaning always come from one paint.

**This is the blind spot, not an accident of it.** `railset` is a BIN module
and `cargo test --lib` never compiles it -- measured: all five bin modules
(`chromeset`, `menuset`, `railset`, `session`, `statusset`) carry zero
`#[cfg(test)]`. The position-to-number mapping the whole sparse design rests
on has no unit test, and this defect was found by reading, not by a suite.

**F5 -- the header reader accepted what the compositor can never emit.**
`parse_number_list` refused zero, non-numbers, repeats and descents, but had
no ceiling: `workspaces 1,200 active 200` parsed, and the rail painted a chip
labelled `200` whose press the compositor then refuses -- silent at the only
place a user can see it. The reader now bounds each element by
`MAX_WORKSPACES`, restated locally because halcyond does not link the
compositor.

The LENGTH needs no second rule: distinct ASCENDING values in
`1..=MAX_WORKSPACES` cannot exceed `MAX_WORKSPACES` of them. That matters
because the two chip painters were each in range by a DIFFERENT accident --
`status.rs` applied its floor on the `usize` side (`len().max(1) as u8`, which
at 256 yields zero indicators) and `rail.rs` on the `u8` side. One rule in the
parser now covers both, and `status.rs`'s floor moved to the `u8` side to
match its twin rather than leave the asymmetry standing.

**A comment that denied its own second site.** `statusset`'s number-to-position
resolution described itself as "THE resolution in exactly one place". It is
not: `session.rs`'s `ws_pos` resolves the same number for the RAIL's model.
Two models, two resolutions -- the exact shape that has already produced two
defects in this arc, both of them a guard on one of two chip painters. The
comment now names both.


## The rail's hit map outlived its surface (2026-09-15, round 3, F3)

Round 2's F6 gave the chip arm a `painted_ws` list written beside `zones`, so
the two agree whenever a paint SUCCEEDS. It did not touch the paths where the
SURFACE goes away: the death arm and `ensure`'s re-mint both null `painted` and
left `zones` and `painted_ws` standing. A press arriving on the NEW rail before
its first paint therefore hit-tested against the DEAD rail's zones and resolved
a number from the dead rail's list.

**Round 2 made that worse, not better, and this is the honest reading.** Before
F6 the same window resolved through an empty `painted` and SWALLOWED the press.
After F6 it yields a real `RailAction::Workspace(n)` -- and under S4 any number
in 1..=9 is CREATABLE, so the compositor does not refuse it: a stale chip press
could mint a workspace that had just vanished. A fail-safe window had been
turned fail-unsafe.

Fixed by clearing `zones` and `painted_ws` wherever the surface changes.
**Deliberately NOT cleared in `invalidate`**, and the distinction is the point:
those fields describe a SURFACE, and `invalidate` is a SHEET change -- the
surface is unchanged and its zones are still true of it. Clearing there would
have broken the picker anchor a Super+T chord computes from the same zones.

Both the defect and the fix live in a BIN module, so `cargo test --lib` never
compiles them: the guest build and the interactive gates are the only
witnesses, as they were for round 1's F5/F6 and round 2's F6.

`MAX_WORKSPACES` is no longer hand-copied here -- see [[sub-libhalcyon]].

## A backgrounded leaf is no stack member and no RESET target (2026-09-29)

The compositor's `layout` dump marks the console renderer's leaf `backgrounded`
(first in a session's root row, weight 1), and tapestryd's carve skips it: the
Stack arm lays out only the shown members and the Tab arm opens the first shown
one ([[sub-tapestryd]], KT-1.5d-3 F2). halcyond read the same rows without the
token. On a root row stacked by Super+S ([console, tour, shell]) `parse_tree`
numbered the two shown tiles 02 and 03 of a stack of 3, so the last shown tile's
close box -- which then refused only a stack of one (HALCYON-INSTRUMENT 6.5, FINAL
TILE IS PROTECTED) -- closed it, and the session with it; and `reset_plan`
planned a focus on the console leaf, which the compositor refuses, so RESET
reported RESET REFUSED.

`parse_tree` now takes each stack's `index`, `count`, `open` and `last` over the
members the carve shows: a post-pass per stack drops the backgrounded ones and,
when the active member is backgrounded, opens the first shown member, as the
Stack arm does. **Only the displayed number, the count and the two flags move;
every action still names its leaf by ID**, so no header maps back to a raw
position. The count is `n.saturating_sub(backgrounded).max(1)`: a malformed
dump listing more backgrounded members than its `n=` gives a count of 1, never
an overflow panic (release builds keep overflow checks).

`reset_plan`'s rows carry the token: `children_of` skips backgrounded children
and `reexpands` judges a stack against its FIRST SHOWN child, so RESET neither
focuses the console leaf nor re-expands a stack already open on its first shown
tile. A root row whose active child is backgrounded plans nothing for it.

Tests: the Super+S row's numbering and count and the malformed dump
(`chrome.rs`); three `reset_plan` cases, a control without the token, and the
backgrounded-active root (`rail.rs`); each red under a sabotage of its hunk. On
the device, `ls-halcyon-manual` leg 1b: a right press on the shell's header in
the stacked login row says `count: 2`.

## The chrome line says every change of a header's rect (2026-09-29)

Beside it a test build says `halcyond: header of pane <id> says <name>` for each new name of a
header, its first one included; `ls-halcyon-session-instrument` finds the tour's program there.

In test builds the chrome set says `halcyond: chrome <surface> for pane <id>
at <x>,<y> <w>x<h>` when it mints a header or placard strip and whenever the
strip's rect changes; gates find a header by the LAST such line (a close-box
press at `x + w - 9`, a blank-corner click at `x + w - 30`). The change test
compared the wanted rect with the strip SURFACE's size, but the strip's own
CONFIGURE (handled by the pump) resizes the surface before the layout pass
runs, so a header that changed width at the same position was never said:
after Super+H in a row of two the tour's header went from 632 to 418 px at x 4
and its last line still read 632. The test now compares against the geometry
the line last SAID (`Tile::said`, test builds only), set at the mint and at
each say. `ls-halcyon-manual` leg 4a reads the three headers' widths after the
split and was red on the old rule.

## An empty workspace waits to be asked (2026-09-29)

The session's spawn plan (`tiles::plan_tiles`) makes a tile for every empty,
visible leaf it does not host and has not closed; the claim mint is the
owner-and-emptiness gate. When tapestryd began stamping a session's new
workspace roots with the session's principal ([[sub-tapestryd]]), that root
became claimable and the plan filled it at once: a new workspace came up with
a shell in it, so an empty one could no longer vanish when left (the i3 rule,
HALCYON-WORKSPACES). A first fix keyed the wait on the tree's shape -- the
active workspace's lone empty root waited -- and it swallowed a one-leaf
`halcyon layout restore` onto a new workspace: the placeholder is hosted into
the fresh root, `split` nests it with the anchor, the placeholder closes, the
container dissolves, and the anchor became a lone empty root that waited
behind a placard (Fable round 4, F2). The rule now keys on how a pane came to
be. The compositor's dump marks ` fresh` an empty leaf it made on its own
account ([[sub-tapestryd]]), `chrome::Leaf` carries the token, and
`plan_tiles(leaves, have, closed, opened)` fills a fresh leaf only when the
session's `opened` set holds it (the placard's Open shell); Super+N's ask
clears the mark in the compositor. A leaf a split makes, or a restore builds,
is not fresh and is filled as before. Pinned by
`a_fresh_pane_waits_to_be_asked_and_a_restored_root_does_not`, which parses
real dump rows (a fresh root, its asked control, a restored root, a split's
leaf), red when the rule or the parser is broken.

## The layout notice rides any surface (2026-09-29)

The session loop re-planned its tiles on a TEV_LAYOUT only when it arrived on a
TILE's stream; the chrome, bar, rail and menu pumps drop events they do not
handle, and tapestryd sends the notice to the seat's lowest surface slot,
whatever it hosts ([[sub-tapestryd]]). After churn that slot was a chrome
surface, which the chrome reconcile drops whenever its pane leaves the active
tree. On the Operator's Manual chunk's device run 13, `halcyon workspace 4;
halcyon layout restore X` left the restored pane empty behind a placard: the
notice for the restore's released reservation -- no geometry changed, so it
was the only one -- went to chrome 1, and chrome 1 was dropped on the
workspace switch.

Step (3) now also takes the ring's `take_layout_hint()` as a relayout
([[sub-libtapestry]]), and the loop does not block while `layout_hint()` is
set: a notice reaped by the chrome, bar or rail pumps after the reconcile would
otherwise wait for an unrelated wake. The tile loop's own TEV_LAYOUT arm stays.
On the device, `ls-halcyon-manual` leg 16's restore onto workspace 4 is the
witness (red 3/3 on the image before the fix).

## The I-47 close: one raster per block, a routing token, quiet refusals (2026-09-29)

The Fable-diversity round on inline media (FABLE-1) found a layout resampled a
cached picture once per ROW that named it: in a tile every grid row is its own
line, so a program that placed one image and printed its caption object over
thousands of rows made thousands of copies per layout, and more in the frame's
blob table. A block now keeps one resampled raster per image and size and places
it on every row that names it. The same round found the session channel's token
readable by any Proc of the principal; I-47 now says the token routes and the
peer gate is the authority ([[dec-2026-09-29-inline-media-one-principal]]), and
the ARCH row is ENFORCED, and the code's own headers, which still called the
token a secret and an authority axis, say so too. Every place line a client can
repeat (a connect accepted or refused, a walk to an unrouted token, an upload
placed, refused by the cache or orphaned) is logged at powers of two, the
session-image gate's fail-fast pattern now matches the refusal line halcyond
writes, the wire comments say
the header is 32 bytes (`HPL2`), and the three dead-code warnings are gone:
`hdr_track_fx` is test-only, `MenuSet::is_open` and the console's unread
`CompletedImage.id` are removed. The close's own round (Fable reviewing Opus)
found the rest: the retracted secret-token wording surviving in the code's
headers, HALCYON 14.7.2 and these bullets; four repeatable lines still
unthrottled; the size half of the raster key untested, with `LaidImage` carrying
a size its raster could contradict (it now carries none); and view's 16-bit PNG
peak misstated (zune holds the inflated stream beside its output).

## The session states its scale (2026-11-13)

`request_env_scale` writes the gated `scale` verb once at the start of every
session that declared itself, after the declaration, whatever `/env/HALCYON_SCALE` holds
(HALCYON-SCALE 6): `scale <pct>` for one of the five values, `scale auto` for
no word, an empty one or `auto`, and `scale auto` with a line said for anything
else. The rule is `libhalcyon::scale::stated`, pure and host-tested
([[sub-libhalcyon]]); this function reads the file, sends the verb through the
per-pass budget's retries, and says what became of it: `halcyond: scale auto
requested (/env/HALCYON_SCALE absent)`, or `refused E`, or `not admitted
(budget)`, the last word in the brackets being `absent`, `set` or `ignored`.

Before this the function returned when the file was absent, and it has been
absent in every session there has been: nothing in the tree puts
`/env/HALCYON_SCALE` or `/env/HALCYON_MOTION` into a session's environment
(login seeds HOME, USER, PATH and the names git and OpenSSL need, and neither
of these). [[sub-tapestryd]]'s override is the seat's and it keeps it across a
logout, so a chord's step stood for whoever logged in next, and `scale auto`
had no sender. A session now puts the last one's override down by stating its
own. `request_env_motion` beside it is sent on the same ground.

What it does not do. The login screen between two sessions keeps the last
override, and so does a session that is not declared (`connect`), whose
declaration is lost before the verb, or whose statement is refused: it states
nothing. A session compositor that is started again states `scale auto`
again, which puts down a chord's step of that same session.

`tools/interactive/ls-halcyon-scale-session.exp` drives it: one user's two
sessions, Super+= to 125 in the first, and the second must make the compositor
say `scale 125 -> 100 (auto)` and begin at 100. Against a scripted guest the
scenario reads as wanted in 18 cases, 16 of them faults. In a guest
(2026-11-13, a5f56dd09) it ran green: the verb is admitted at a session's
start, one Super+Shift+Q logged the first session out, and the second said
`tapestryd: scale 125 -> 100 (auto)` and `halcyond: scale auto requested
(/env/HALCYON_SCALE absent)` and began at 100; with the statement taken out
(a control bake that also kept the pointer's base) the second session began
at 125. The `scale <pct>` arm has run nowhere but in the host test, since
nothing sets the variable.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)


The session media test exercises live inline pixels, Gallery zoom/escape and
manual review captures. Host tests cover 325 Halcyon cases after adding caption
resolution controls (all 325 pass). Test-mode chrome geometry diagnostics now
track moves/resizes as well as initial mint, so interaction gates can use the
current pane tree rather than stale coordinates.

### Lex curiata visual approval (2026-09-17)

The operator approved the Lex curiata visual specification: a fullscreen
trusted takeover, an immutable frozen workspace backdrop dimmed and blurred,
and a central Instrument-styled authorization panel. CORVUS / LEX CURIATA
identifies the trusted scene; Provincia and Term show the requested authority
and its exact lifetime. See `docs/HALCYON-TRUSTED-EPISODE.md` for the display and
input ownership contract. This is an approved visual design, not a claim that
the ordinary userspace compositor is a trusted sink. Serial secure attention
remains the implemented path pending trusted scanout ownership.

Session inline admission uses the smaller of the transient heap cap and the
smallest live raster cache allowance. Text and raster caches already split the
shared content budget; admission must not halve the text half a second time.
Completion rechecks the current cap before replying, so a split during upload
cannot report success for a now-oversized raster. Session uploads require a
nonzero HPL2 image ID, and a token whose pane disappeared returns ENOENT;
the legacy console's id-less wire path remains separate.

## Application request dispatch (October 3)

[[sub-halcyond-application]] now owns eight HIN1 transaction fids per connection,
all ten operation dispatches, exact asynchronous completion/cancellation and
borrowed snapshot responses. It composes the existing Interaction authority owner
with the record layer; it is not a new authority table. Its decision entry checks
fresh peer metadata before Publish and CHECK. The native 9P adapter and aggregate
HSC output barrier remain unwired; public clipboard access is still disabled.

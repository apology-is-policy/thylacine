---
id: sub-tapestryd
type: sub
title: "tapestryd — the compositor: the weave lifecycle, the present engine, and the retire ordering"
parent: moc-userspace
code: [usr/ports/mesa/test/memory-spent.c, usr/ports/mesa/test/ring-index.c, usr/tapestryd/src/epoch.rs, usr/tapestryd/src/pointer.rs, usr/tapestryd/src/display_stall.rs, usr/tapestryd/src/owed.rs, tools/interactive/ls-halcyon-login-close.exp, tools/interactive/ls-gfx-console-close.exp, tools/interactive/ls-halcyon-scale-fitted.exp, tools/interactive/ls-display-follow-declared.exp, tools/interactive/ls-display-follow.exp, tools/interactive/rfb_resize.py, usr/tapestryd/src/storage.rs, usr/kaua-term-probe/src/storage.rs, usr/kaua-term-probe/src/fund.rs, usr/warp-prove/src/fund.rs, usr/warp-prove/src/main.rs, tools/warp/warp-fund.exp, tools/host-tests/warp-client.c, tools/test-warp-client.py, tools/interactive/tapestry-storage.exp, usr/kaua-term-probe/src/seat_control.rs, usr/kaua-term-probe/src/admission.rs, tools/interactive/interaction-seat.exp, usr/tapestryd/src/seat_coordinator.rs, usr/tapestryd/src/interaction.rs, usr/tapestryd/src/server.rs, usr/tapestryd/src/gpu.rs, usr/tapestryd/src/pane.rs, usr/tapestryd/src/va.rs, usr/tapestryd/src/input.rs, usr/tapestryd/src/main.rs, usr/tapestryd/src/chords.rs, usr/tapestryd/src/keymap.rs, usr/tapestryd/Cargo.toml, usr/tapestryd/src/motion.rs, usr/tapestryd/src/bound.rs, usr/tapestryd/src/lib.rs, usr/tapestryd/src/frame_clock.rs, usr/tapestryd/src/warp_ids.rs]
audit: hard
guarded-by: [inv-i40, inv-i5, inv-i34, inv-i1, inv-i45, inv-i9]
validated-by: [spec-tapestry-storage, spec-tapestry-present, prose, gate-smp]
locks: []
hazards: [haz-driver-panic-dos]
abis: []
design: ["docs/TAPESTRY.md", "docs/AURORA-CONFIG.md"]
created: 2026-08-02
updated: 2026-12-30
---
## The serve loop asks Lictor only on news (November 18, operator vote 147)

Lictor tells the compositor when one of its answers changed (`/srv/lictor/news`,
sub-lictor "News"), and the serve loop asks only then. A `lictor::proxy::news::Watch`
for SEAT, INPUT, GPU and CARD is one more descriptor in the poll, after the
interaction watches (`interaction_ready` finds its own by descriptor; the static
bound counts it). Each pass ORs `take()` into `pending`: SeatState only on SEAT;
the three input drains only on INPUT (an empty drain did nothing anyway); on GPU,
`warp_service_fences(true)` takes the completions, then after posting them the
vindications -- Lictor pumps the ring every pass before it tells, so no poll call
-- and adopts the engine's state from those replies (GPU news also carries the
display's event count and the restores that ended blank, operator vote M37,
2026-11-19: `display_pump` reads the count off the last reply of any kind, and
`bind_pump` sees a blank restore through the proxy's `scanout_unsettled`, which
the last invocation's reply moves; without that a host display change at idle
woke nothing), while the pumps it feeds
(`warp_destroy_owed`, `warp_pump_retires`, `comp_rb_pump`, the test stall watch)
run every pass on state of their own. Every reading of the seat -- SeatState on
SEAT news, and the seat each drain's reply carries -- goes through `SeatEpoch`
(the seat's readings, below); while the last one was of an episode the loop waits
on the watch, where it slept 10 ms a turn, the classes that arrive meanwhile stay
pending, and a seat that has come back re-pends INPUT and GPU (`seat_read`). A failed watch ends the loop like a
failed broker call. So does a latched broker client (operator vote M74, 2026-12-10): the
GPU proxy's client latches failed on a lost transport or a reply that does not
decode, and every later call answers `Err(Hardware)` without reaching the broker,
so the loop checks `Gpu::client_failed` at its head, after the watch, and ends
saying `tapestryd: gpu client failed`. Before, only SEAT news made it ask
something that would fail, and the broker had no reason to send any: every
present and fence take failed while the loop ran on (OPEN-BUGS
2026-11-19T21:27Z). Nothing restarts the compositor: the warden starts it once,
serve's error exits `EXIT_SERVE`, and the crash contract blanks scanout. Its
supervision is a design item of its own. The 1 ms poll clamp while fences were pending is gone, with
`warp_fences_pending`: a retired chain arrives as GPU news, and Lictor's loop keeps
the 1 ms pace while chains are out. The seat coordinator has its own Watch for
SEAT, asks for the seat only on news, and blocks without a timeout while it has
no lanes in a normal seat; with a lane, or in an episode (the serve thread writes
the table `aggregate` reads), it keeps its 10 ms pace. Before, every pass made
eight synchronous broker calls and the coordinator one every 10 ms: ~372 a second
at idle, three 9P round trips each, the ci image's 15-36% idle floor (OPEN-BUGS
2026-11-18T13:47Z). q-eb1: ~3 calls/s at idle, strict idle 8.4% and 9.5%.

---
## The FRAME clock ticks at its rate (November 18)

The serve loop's FRAME tick is counted from an anchor, rate-exact
(`frame_clock.rs`, in the host-tested lib): `ticks_due(elapsed_ns, hz)` is
floor(elapsed x hz / 1 s). The poll timeout `ms_until_tick(elapsed_ns, hz,
ticks_done)` aims at the next UNFIRED tick from a clock read taken just before
the poll, not the one step (2) used -- so the pass's own work (the tick itself,
the fence pump) never pushes a tick back -- rounded UP to whole milliseconds,
and 0 if that tick fell due during the pass (the next pass fires it). The loop
still fires at most one `frame_tick` per pass (a stall coalesces its backlog)
and re-anchors on a rate change (the ctl or the idle throttle) or an unfreeze;
the frozen test-mode clock is unchanged (the fence-pending 1 ms clamp went with
the broker's news, below).
Before, the period was `1000 / hz` in integer milliseconds: 16 ms at 60 Hz ran
62.5 Hz, 66 ms at the 15 Hz idle rate ran 15.15, 4 ms at 240 ran 250 -- the
mac quake timedemos read 60.8-62.5 fps -- and the timeout came from the step (2)
sample, so every tick was delivered late by the pass's work. TAPESTRY 18.4
says 60 Hz, now true. Witnesses: four host tests (the count over 10 s at 1, 7,
15, 60, 144 and 240 Hz with pass work of 0, 137 us and half a period, every tick
under 1 ms past its boundary; at every phase -- a millisecond walk and a sweep
of whole milliseconds before each fractional boundary, a nanosecond either
side -- a wake has exactly one more tick due and none a millisecond earlier; a
tick already due polls at once; the old period's rates), ten mutants killed;
and ls-gfx-throttle's rate leg: while Leg B's DYNAMIC pin holds the clock at
60, a test build's root ctl is read twice ten seconds apart; each render
carries `tick` (delivered), `coalesced` (`Comp::ticks_coalesced`, ticks that
fell due inside a pass that had already ticked -- the serve loop adds
`due - ticks_done - 1`) and `clock-ns` (the render's monotonic time), so the
rate `tick + coalesced` over `clock-ns` is timed in the guest and no serial
latency enters it: 59.7..60.3 Hz passes, the host-timed figure must agree
within 5%, leaving 60 inside the window fails outright, and the figures go out
as an `LS-CI RECORD: CLOCK` line. (Round 50 showed the first, host-timed
version could read a correct clock above 61 or the 62.5 Hz one inside its band
on ~0.2 s of serial-latency asymmetry between its two reads.) A client cannot be the
witness: the first try, a 61 fps ceiling on ls-gfx-quake's timedemo, passed the
restored 62.5 Hz tick at 60.9 fps (q-fc1 MQ) -- a timedemo reads under the
clock whenever a frame misses a tick -- so it was removed. Round 49 (Opus 5.5,
same-family): 0 P0, 0 P1, 1 P2 (a "never late" assertion that let a skipped
tick through), 3 P3. Round 50 (the rate leg): 0 P0, 0 P1, 2 P2, 6 P3.

## FRAME is opt-in per surface (November 18, vote 144)

TAPESTRY 18.4 (vote 144): `Comp::frame_tick` pushes a FRAME only to a surface
whose `frame_armed` is set, on top of the visibility filter it already had (a
visible hosted surface that is not backgrounded and is resident, or a visible
chrome surface). `frame on|off` on the surface's own ctl fid sets the flag,
parsed beside `intent`; any other value is `E_INVAL`. `mint` starts it false,
so every incarnation starts disarmed and a client re-arms after a re-create.
`frame off` also drops the surface's one queued FRAME (`events.retain`), so
after its Rwrite no tick reaches the surface but one a read had already
carried. The arm adds a condition and never removes one: the d-1b dormancy
of a backgrounded console leaf is unchanged. The rest of `frame_tick` -- the
drag coalesce, the cursor sync, the C-3 repaint, deferred imports, storage
sync -- runs every tick whether or not anything is armed, and the idle
throttle reads neither the arm nor delivery (intent still sets the rate).

Who arms: aurora, `SDL_thylacine` (both of its open paths), `tapestry-demo`
(not under its `idle` lever) and the battery's A and B, whose waits count
events. halcyond and its chrome do not (its loops gained a pre-block check
for stranded events and owed notices -- [[sub-halcyond]]); gallery and
cursor_demo are purely event-driven; warp-prove, `usr/halcyon`, joey,
kaua-term and the scenario surface openers (ls-gpu-dead, warp-poison-retire)
read no surface events. Before this an idle halcyond session
took ~60 FRAMEs a second across its surfaces and dropped every one (AS-4f
gate 2). Witnesses: the battery's frame opt-in leg in ls-gfx-panes (frozen
clock; disarmed, A's stream up to a typed key after two ticks holds no
FRAME; re-armed, the same read holds exactly the next tick; `frame maybe` is
refused; a typed key bounds each read, and the armed tick's FRAME is queued
when `frame off` lands, so the purge is tested too); ls-gfx-quake's SDL arm,
judged twice -- the test build's `tapestryd: surface N frame on` line and the
40 fps paced floor (unarmed, SDL paces on its 50 ms timeout); the graphical
console gates for aurora's (unarmed, it would render output only when a key
arrived). Round 48 (Opus 5.5, same-family): 0 P0, 0 P1, 1 P2, 4 P3.

## Cooperative hidden storage (October 4)

TAPESTRY-STORAGE.md is implemented on Astra; native storage regressions and
the five-row50boot SMP/UBSan matrix pass.
Owned content opt-in, TEV_STORAGE13 and exact visibility tokens preserve the
semantic surface while retiring hidden pixels. Fresh pixel generations bind
weave/present fids; full unheld repaint precedes publication. Client mapping,
Tapestry generation, backend import and scanout each retain their own lifetime
obligation. There is no quota increase or forced reclaim. Legacy clients keep
their prior lifecycle. The library exposes open_storage_claim_on, handle_storage,
is_drawable and is_ready; the renderer must quiesce pixel borrows before handling
storage, and withhold blind input until a successful repaint.

[[spec-tapestry-storage]]:287states/7namedmutants; existing present model6clean/
10namedmutants.122Tapestry+23library tests;11actual-source mutations. Native
stale offer/fid, mapping pin/nonalias, first-full-frame, abort/retry and legacy
checks pass. Actual mapping refusal after22retained generations recovers after
release without surface destruction. Full-width16PTY/14controller physicalF10
passes; hidden output survives reveal and resize. The matrix has50individualPASS outcomes and zero in every failure class.
Its boot coverage does not qualify graphical workloads, Pi or minimum displays;
real Halcyon failed-reveal capture and application activation remain open. Evidence and limitations:
docs/HALCYON-INTERACTION-STATUS.md, work/oct4-hidden-storage/self-review.md.

A present on a fid of a dormant or retired pixel generation answers `ESTALE`
(operator vote 2026-11-04 (66)), so a client can tell it from a lost link: the
kernel reads a server's `EBADF` as `EIO`. `kaua-term-probe`'s storage checks read
the value. The other `EBADF` answers, a fid that names nothing here, stay and
read `EIO`.

## Who pays for a surface's pixels (December 24)

`alloc_weave` takes a `Funding`: the client's connection and the voucher it named with the word
`fund=` on `create`, `resize` or `storage resume` (TAPESTRY.md 18.3a). It allocates by
`t_allocate_funded`, so the client's account is charged until the pixels are freed; the handle and the
mapping stay a claim on tapestryd's own account. A line that names nobody is `E_INVAL`
(`Funding::named`, operator 2026-12-25), said in the log and judged last, so that it changes nothing and
hides no other refusal; a `resize` that has nothing allocated needs no word. `t_dma_create_weave` is left for
tapestryd's own screens. A voucher that does not pay is refused, `E_INVAL` for a number that is none of this
connection's and `E_NOMEM` otherwise, and tapestryd never pays in its place. The word is syntax and
gives no authority: every gate of `create` is asked as before, and the kernel looks the
number up on that one connection.

A funded resume of a pane whose size is not the one its client last acknowledged allocates nothing:
`Storage::resume_at_another_size` ends the offer, `reconcile` makes none while `awaits_size` stands,
and the client's acknowledgement of the new size (`resize_ack`'s hidden arm) clears it and offers
again. So does the pane's return to the size the surface has (`reconcile`'s `sized`): a client takes a size it
has already for a redraw request and acknowledges nothing. One offer for each size the two agree on; hiding the pane ends the wait too. In
[[spec-tapestry-storage]] this is an offer that lapses and a new one, which the model has.

Witnesses: the host tests `a_resume_at_another_size_is_offered_again_after_the_new_one` and
`hiding_ends_the_wait_for_a_size`, `a_pane_that_comes_back_to_the_size_the_client_has_is_offered_again`, nine planted faults, each red; in the guest `tapestry-storage`, whose storage probe and
`sdl-probe` read their own account beside each step. The storage probe starts its checks in a program with a budget of
32768 pages (`storage::start`), so that the maps that they need refused are (S29-718). A resume whose voucher is too small is `E_NOMEM`, ends its
offer as any resume that got no pixels, and the next reveal has another (`fund::short_resume`).

**A GPU buffer's guest memory** (`wbo_create`) and a guest ring's (`wring_mint`) take the word too, at the end of
their lines (GPU-DESIGN 4.1), and `Funding::gpu_buffer` allocates for both. One voucher may pay for many
buffers, so a refusal for the voucher is told apart: `E_NOMEM` when it has less left than the buffer
takes, and `E_IO` for whatever else the kernel refuses such a buffer (`E_NOMEM` for a ring). Without a voucher
the kernel asks the machine's pool, and no room there is `E_NOMEM` (S29-701, S29-721). The
device having no room for the resource is `E_NOMEM` as well, as it was (`mint_errno`). A refusal for the voucher is counted and named once per context as the others are
(`WDIAG_VOUCHER`), and uses up the buffer's record. A create that the device refuses after the allocation
has spent the voucher; the pages go back to the client's account and not to the voucher. A `host3d` ring
with the word is `E_INVAL`. Mesa's client keeps one voucher for its context (patch 0026).

Witnesses: `warp-prove fund` reads its own account round every step on the GL host
(`tools/warp-host.sh fund`; not run yet), and `tools/test-warp-client.py` compiles Mesa's client from the patch
series against a server, an account and the kernel's own rounding, on every build, with ten mutants.

## Ordered ownership journal

A fresh live kernel peer matching the declared session may select HIO1 on one
unused ctl fid. The normal compositor owner orders terminal snapshots, focus
loss, retirement, reset and HIA decisions in one bounded journal per connection,
which merges what nobody has read yet (libhalcyon's `Journal`): every tile whose
foreground job changes adds to it, as often as a program likes, with the clipboard on
or off. A stream that finds no room for it is refused with ENOMEM. At most one read parks on that fid. Clunk/reset/disconnect removes
it; flush cancels the pending tag. Overflow poisons all unread history and clears
that connection's published contexts. Exact HIA retries use the existing cached
decision and never repeat kernel ACK/CHECK. Kernel generation zero is the initial
normal seat, and valid successful receipts preserve it. Coalesced TEV notices
remain a drawing mechanism. This adds no kernel authority or clipboard endpoint.

## Clipboard cancellation progress boundary

A guarded independent service thread owns `seat_coordinator` and the reserved
`/srv/tapestry-interaction` route. Its Lictor connection is separate from normal
GPU RPCs. The fixed eight-member table binds an HSR reservation on the declared
renderer connection to a fresh kernel-stripes-matched HSC physical lane. At
most two unbound lanes and ten total connections exist, each with four fids and
4 KiB input/output. Unknown peers are refused before protocol use. A lane that has
not joined can read its own reservation's record (`Coordinator::sample`), since a first
Join can lose to a chord and needs a fresh pair, and the connection that reserved parks
with the compositor. The five-second bound on an unjoined lane does not run while the
seat is away. Under `thylacine.test-seat-start` a test-mode tapestryd refuses the boot's
first Reserve, so that a gate always reaches the client's retry.

A frozen generation/revision requires exact cancellation from every potentially
active member. Raw EOF or normal declaration loss does not discharge a live
obligation; a retained FD supports fresh kernel death proof. Orderly Retire is
explicit. Exact retries cache decisions, Tflush preserves request history,
identity counters never wrap, and State waits at most 250ms. The short table
lock is never held across 9P/GPU I/O, allocation or joins. The 10ms coordinator
loop may send Lictor opcode 66 only after the aggregate is ready; physical keys
and hardware quiescence remain separate gates. A posted coordinator failure
ends Tapestry before any console write that might park during EXCLUSIVE.

The test-only one-shot present control forces a real ordinary GPU query to park
during QUIESCING. Native evidence proves cancellation opens trusted input while
that RPC and the application present remain pending, then both resume normally.
The complete kernel-memory/idle-cost ledger and application clipboard endpoint
remain outstanding; see HALCYON-INTERACTION-STATUS.

## Terminal admission (October 1)

`interaction.rs` implements HIA1 on the declared renderer connection. Binding
retains the exact leaf/surface incarnation and kernel observer watch, checking
the expected sealed child PID. Publish clears old context before kernel ACK;
Check requires matching scope, fresh kernel ownership, actual focus and normal
seat. Watches precede connection requests in the poll pass; newly accepted
connections have no result in that pass. Surface reuse, watch retirement and
SAK invalidate contexts. Each request resamples the seat to catch transitions
since the loop's sample. Connection and surface-incarnation IDs stop at exhaustion; layout epochs
saturate and saturated admission is refused. Each ctl caches one exact HIA1 request/decision (including errno). Exact retries
return that result without a second operation; only a higher request ID may
replace it. Old or altered IDs are refused. The cached receipt remains immutable
until replacement, and a HIA1 ctl refuses subsequent text verbs. This supports
a setup-opened asynchronous channel without adding Loom fid-lifecycle ops.
The compile-time 160-byte Fid ceiling bounds eight 512-entry fid tables to
640 KiB, including that full request/decision cache.
No application clipboard endpoint is activated by this layer.

A program with a tile of its own has no terminal to bind. BindOwner (operation 5)
is binding and publication in one, kept in a second table, `owners`, one entry a
process: the declared connection, the request and whether the program has the focus.
It is accepted while a surface with the subject's `owner_peer`, not made by the
session's own connection, stands in the layout; a later one of the same process
replaces it, and no controller generation is taken twice. An owner's Check wants
the stored scope, one of the program's surfaces focused, and a real press since the
program got the focus. `Comp.touched` holds the stripes of the program that has both:
`push_key` and `push_btn` set it for a press in a surface of the program with the focus: no
release, repeat or wheel, and no modifier by itself (`keymap::is_modifier`), since Super
goes past the chord layer to whoever has the focus (S29-785); `interaction_focus` clears it when another
program's surface has the focus or none, and a trusted screen clears it. It is one
field and the program's, not the registration's, since a program may first connect for
the key it was just given. The loop names the seat (`interaction_on_seat`) before it
hands out what a drain brought; were the seat learnt at the next request, that request
would clear a press that came before it. `interaction_sweep` retires
an owner without a tile, and tells terminals and owners of a focus they have lost, an
owner only when it leaves the last of its tiles. It is the FIRST thing `reconcile` does,
before a pass can end early for want of a screen, and it runs before every request is
decided. `focus_sync` at the tail of reconcile is for the clients' own focus events and
has no part in it: it compares with a remembered surface that `retire` clears, so a tile
that closed onto an empty pane used to leave no notice. Of an owner the session hears
FocusGained too, with the leaf (`Owner.told` is the last it heard of), so that the bar
can show the program's mode: when the focus comes, when it goes to another of the
program's tiles, and behind the Decision of a BindOwner that was made with it, for
which `ordered_control` looks at the focus once more. A seat change, a failed journal
or the end of the stream drops every owner, for its registration is also its published
context.
The number (bit 63 set) says the kind before any table is looked at.

## October 1 startup recheck

The fresh merged boot still logs missing `/lib/halcyon/profile` and
`/lib/halcyon/theme.toml`, selecting BuiltIn/Legacy in `system_theme()`.
Warden starts Tapestry before Joey pivots to the pool, so the compositor's
startup namespace does not supply those files. Halcyon's later bundle push
works; it does not make the advertised startup read effective. This remains
an open startup contract issue. Evidence: Astra's
`work/oct1-reconciliation/aux-boot-uart.log`.


## Shared capacity

The pane tree re-exports `libhalcyon::layout::MAX_PANES` (32), the same constant used for interaction controller capacity. No layout, tree capacity or wire value changes.

## The display follows its host (2026-11-11)

`docs/AURORA-CONFIG.md` 3.4 as amended that day. Three things take a mode from
the size the host prefers, by one rule: the boot (`Comp::new`), `mode auto`,
and a display event that is followed (`display_pump`, `follow_display`).

**The rule** is `display::fit_mode` ([[sub-libhalcyon]]) with this compositor's
own test of a size: `mode_in_bounds` (320x200 to 3840x2160, and three
page-rounded buffers of a full-screen surface within the kernel's 64 MiB a
weave) and `mode_can_be_made`, which allocates a screen of that size and one
full-screen surface beside it, holds the two together and releases them: the
least a display of that mode has. On a change the standing screen and surfaces
are still there, so the new is tried beside the old, as the change will have
them. The mode that stands is taken as one that can be made. The host's size is
the mode if it passes; else that size over 2, times 2, over 3, times 3, over 4,
times 4, the first that passes. If none does, the boot takes 1024x768, which it
does not test, and a later asking leaves the mode as it is (`tapestryd: no mode
for a display of WxH; WxH stands`). An explicit `mode W H` is never fitted:
`set_mode` judges it by the same two tests. Its second test was the surface
alone before this section; it is the screen and the surface now, for the verb
too.

The test is made at one moment and reserves nothing. What is allocated between
it and the change can still make the change fail; the change then leaves the
standing mode as it was. And a test that fails for a reason that passes is not
made again by itself, at the boot or at a follow. The display is then at a
fraction of the host's size (at the boot it may be at 1024x768; at a follow
with no fraction that passes, at the mode it had), the asking counts as
answered (`Done`, or `NoMode`), and the display stays so until the host's
display changes or `mode auto` is asked, because the device raises no event
for a size that stayed the same.

Before this the boot took the host's size unchecked. With the device made
3456x2160 the screen came up, every full-screen surface failed
(`t_dma_create_weave(89579520) failed -1`), and there was no console and no
session on it.

**A declared scale, carried to the mode (2026-11-12).** `display` holds the
host's rect as it was last read: by `Comp::new` (the rect the broker started
with; `None` only for a rect with no size), by `follow_display` (`mode auto`,
and a display event while the mode follows the host) and by `display_under_pin`
(a display event while the mode is pinned). All three write it in
`display_read`, and nothing else does: `set_mode` leaves it. A followed
change that fails (`change_mode`: a bind that is owed and refused, a screen
that cannot be made) writes it too, before the change is asked again: the
mode that stood is shown on the display that was read, so the rect is not
lost when every asking fails (round R1 F1). The write is `display_read`'s,
which then goes on as for any display that was read: it binds a composed
screen the device is not known to scan (`composed_bind_holds`) and derives
the scale. So where the change failed by a bind that was not answered, and
the engine answers again by the time the change returns, the standing screen
is bound again there, before the event is said not followed.
`ls-display-stall.exp`'s leg B reads that order; a failed change that reads
nothing says the two lines the other way round, as the compositor did until
f5e8bd028. That the rect outlasts six failed askings is read from the code:
no lever makes six fail. With a
declaration, `Comp::new` and `derive_scale` give
`display::carried_pct(display, mode, declared)` ([[sub-libhalcyon]]): the
declaration times the larger of the mode's two shares of the rect, brought to
the nearest of the five values, whoever chose the mode (`docs/HALCYON-SCALE.md`
3 as amended twice that day). A 5120x2880 display declared at 200 comes up at
2560x1440 with `scale 100 (declared)`, which is what [[sub-lictor]]'s screen for
the same mode is at; 1024x768 asked for by size on a display of 2000x1280 is at
125. The boot line keeps its form, `tapestryd: scale N (declared)`, with the
carried number.

How it came to this. Until the first amendment both callers gave the
declaration whatever the mode, and that 5120x2880 display came up with `scale
200 (declared)` on 2560x1440 while the trusted screen was at one (seen in a
guest; the trusted screen's audit round, F1). The first amendment kept a field
`fitted_from`, the rect a mode was fitted from, which `set_mode` cleared: a
mode asked for by size kept the declaration, on the reading that it is shown a
pixel to a pixel. A host that scales the mode to its window does not show it
so, and QEMU's own window under `THYLACINE_HIDPI=1` (zoom-to-fit) is such a
host: there the session was at the declaration and enlarged again. The second
amendment carries every mode. (The first text here named the Mac app as such a
host too. It is not one: it declares nothing and tells its window in
millimetres, so its scale is the EDID's, which a mode asked for by size has
always followed.)

What this does not do. The carry takes the rect the device told for the
display's own, and takes it that the host shows the mode whole on that rect,
as large as it goes: a host that showed a small mode a pixel to a pixel inside
a rect it went on reporting would have the session too small. A carried scale
is never under 100, so half a display declared under 200 is larger than was
declared. [[sub-lictor]] fits its own screen by its own bound, so where it
keeps a display this compositor halves (3840x2160, 3456x2160), a declaration
of 100 or 125 has the session at twice the trusted screen's size. `set_mode`
asks the device nothing: a mode asked for by size is carried by the rect last
read, and a host that changes its window for the mode says so in a display
event, which is read under the pin (below).

In `display_read` a declared scale is derived again as soon as the device has
taken the bind of the screen, before the EDID is asked: the carry needs the
two sizes and not the millimetres. Until the second audit round on this (G5)
it waited for both, and a host that doubled under a mode that stayed, with the
EDID unanswered, left the session at twice its size. It still waits for the
bind: a read whose bind is not taken leaves the scale that stood until an
asking succeeds. `tools/interactive/ls-display-follow-edid.exp` drives it: the
gate image under a declared 200 for a display of 3456x2160, the host becoming
2000x1277, and the stall lever's third aim (below) on the EDID query the
change ends with. Read in the order said, the scale goes 100 -> 200 first,
then the lever says the query retires past its deadline, the event is said
not finished and to be asked again, and the second asking is followed at 200.
With the scale derived only after the answer the lever's line comes first,
and the scenario fails there. Against a scripted guest it reads as wanted in
17 cases, 15 of them faults. In a guest (2026-11-13, a5f56dd09) it ran green
in the order it reads, the stalled query's own line being `tapestryd: gpu
GET_EDID submit error`, and with the derivation moved after the EDID's answer
it was red with `the EDID's query was reached before the scale changed`. Its
boot's two order checks are one pattern each since round R3 F7: as two, the
wanted line's pattern, listed first, passed a `serving` line said before it
in the same read. The one-pattern form ran green in a guest on ce4243c64.

Tests. The rule, on a host (`own_pct`, `carried_pct` and `nearest_pct`,
[[sub-libhalcyon]]). The boot's use of it and `derive_scale`'s, in a guest:
`tools/interactive/ls-halcyon-scale-fitted.exp` boots a 5120x2880 display
declared at 200, reads the mode line, `tapestryd: scale 100 (declared)` and
Lictor's line of its screen, then steps the scale with Super+= and has Super+0
derive it again: 100, not 200. The writes of `display` and the carry of each
kind of mode, in a guest of the gate image:
`tools/interactive/ls-display-follow-declared.exp` boots a 3456x2160 display
declared at 200 (`scale 100 (declared)` on 1728x1080) and reads the
compositor's line for the scale after each step. A follow to 2000x1280, which
is its own mode: `scale 100 -> 200 (mode)`; a follow that did not record the
rect it read would carry from the boot's and say 125. Then 1024x768 asked for
by size from the console's settings panel: `scale 200 -> 125 (mode)`, by its
768 rows of 1280; kept as declared it would stay 200, and carried by its width
alone it would be 100. Then the host becomes 1600x1000 under the pin: the
pinned line, `scale 125 -> 150 (display)` and `display event N: 1024x768 at
150% on a display of 1600x1000`, with the scanout still 1024x768; not read, it
would stay 125. Then `mode auto` from the panel: 1600x1000, 200, and
`tapestryd: mode auto: 1600x1000 at 200%, following the host`. Then a follow
to 5120x2880, halved, at 100, which is also what shows that the following
resumed. From the leg by size to the end of the leg that asks for auto, a
failure of a leg's own check asks the panel for auto, waits for that line and
says in its report whether the pool is left pinned, because the panel writes
the mode to the pool's `/lib/aurora/config`; a line that must not be said
fails at once and says the pool is left pinned. Not run by this scenario:
the `scale auto` verb, which a session sends at its start
(`ls-halcyon-scale-session.exp`, [[sub-halcyond]]); a follow whose EDID is not
answered (`ls-display-follow-edid.exp`). Run by no test: a read under a pin
whose EDID is not answered; an event that leads to no mode.

`follow_expect` in `tools/interactive/display-follow.tcl`, which these
scenarios share, waits with one pattern that is either the line wanted or the
line for a follow put off by a stall, and takes the one said first. As two
patterns the stalled line was taken wherever it stood in what expect had read,
and a line waited for and said before it went with it: a timeout where the
line had been said. `ls-display-follow-edid`'s scripted guest found it, by a
case that was red before the change and is green after.

**When a change is followed.** [[sub-lictor]] counts the device's display
events and every reply of the broker carries the count; `Gpu::display_events`
reads it from the last reply this client had, of any kind. Two pumps run once
a pass, `bind_pump` and then `display_pump`, after the fence pump and before
the deferred event deliveries, which carry the CONFIGUREs a mode change
queues. Both read the engine's state from `gpu.engine`, which only an
invocation's reply moves (a query's does not); the fence pump invokes the
broker on GPU news, and a change to the engine's state, the display's event
count or the restores that ended blank is GPU news (vote M37), so whatever moved
is adopted by the pass after the news. Between them a stall can begin after the
last reply, so a pump with work owed asks once before acting on an engine that
reads Live (`engine_as_it_stands`, an `Info` invocation): a bind or an asking the
broker refuses before sending is then no attempt, and lengthens no wait. An
engine that reads otherwise is not asked; its end is GPU news (audit, 2026-11-19). `display_pump`
hands the count and the monotonic clock to `display::Follow`, which answers
`Ask` once the count has stood 150 ms, so a train of events is one mode
change, and `Pinned` when an explicit `mode W H` was the last word (the verb
calls `follow.pin()`; `mode auto` asks at once and calls `unpin()` unless its
asking was refused). The clock is the real one. Test-mode freezes the frame
clock and not this one, so under test-mode a display event is still followed
when it has stood 150 ms of real time. While the last reading of the seat was
of an episode the pass waits before it reaches the pumps; in an episode not yet
read, the pumps can run, and Lictor's admission parks what they send until the
seat is back (`gpu_api::admit`), so nothing is followed and nothing is bound
while the trusted screen is up. The event is followed afterwards.

**What following does.** A dead device is not asked (`... not followed, the
device is dead`). A stalled one is not asked either, since nothing asked of a
stalled engine is answered: the event is held (`Follow::hold`), looked at again
every 150 ms, and said once (`... the device is stalled; to be asked when it
answers`). A hold is not counted, because nothing was attempted. The broker
ends a stall itself, by answering again or by declaring the device dead after
30 s. That bounds one stall and not an event: an event is held again for every
stall that is standing when its asking comes.

**What a stall keeps from the display** (`owed.rs`, 2026-12-22) is owed to it. A push,
a flush or a present that a stall refused, or whose answer missed the deadline, left old
pixels up with nothing to draw them again: `upload` dropped its answer. Now each display
command's answer is read (`stall_kept`: `failure_cause` over that request's own span),
and `Owed` keeps what a stall kept. `owed_pump`, once a pass after `bind_pump`, sends it
while the engine is live, at `display::Backoff`'s pace if stalls go on meeting it:
- the rects of the buffer, one by one through `upload`. Never their hull: where the GPU
  composes, the buffer holds no client pixels. `landed` takes out what an upload or a GPU
  compose has drawn since. More than `OWED_RECTS` (32) become a structural pass;
- a flush of the screen as one hull, and one of the resource scanned directly;
- a structural pass whose own push was kept, as another (`geom_sig` moves), since its
  clients' answers may have met the same stall;
- for a client whose present failed on a stall (`Surface::draw_owed`), a CONFIGURE at its
  target, the redraw request. Most renderers try again of themselves; a still image does
  not. `bind_kept` sets the same mark where the present was answered as done and only its
  bind was refused, at all three places that bind an adopted source: a poke's flip, a poke
  that completes a pending switch, and a weave present that completes one.
  `tools/warp/warp-img.exp` drives each behind a stall, on a GL host with Venus.

A pass sends for `OWED_PASS_MS` (500) at most: each push may wait for the cause of the
last stall, and the serve loop has other work. The rest stays owed.

An answered refusal owes nothing: it would be refused again without end. The host tests
of `owed.rs` hold the rects' rules.

With the engine live the pump says `... asking the host`, and
`follow_display` asks the device for its display and answers one of five
things.

- `NoDisplay`: the output is disabled (a host that told 0x0), or the host
  tells a size with a side past 8192, which the broker does not take for a
  display. That is an answer: the mode stands and nothing is asked again
  (`... no display to follow; WxH stands`).
- `NoMode`: the host's size leads to no mode that can be made, and the mode
  stands.
- `Failed(errno)`: the device did not answer the question of its size, or
  `change_mode` did not make the change (no memory for the new screen; a bind
  that was owed and is still not taken; the new screen's bind not taken). The
  mode that stood stands.
- `Unfinished(errno)`: the mode is the fitted one and something after the
  change is owed. Either the device has not taken the bind of the screen
  (`reconcile()` entered the composed state and its bind failed), or the EDID
  was not answered. The scale is derived again only once the EDID is read: the
  millimetres of the display that was say nothing of this one. From the
  change until that answer `edid_stale` stands. `derive_scale` then asks for
  the EDID again if the engine is live, and while it is still not answered it
  gives `scale_derived`, the scale last derived from an EDID that was this
  display's. So a scale reset (Super+0), `scale auto` and an explicit
  `mode W H` made in between derive nothing from the old millimetres over the
  new pixels, and a reset does drop an override. Until round 3 they derived
  from the old millimetres. Until round 4 the answer was the scale that
  stood, which just after an override is cleared is the override's own value,
  so a reset made then changed nothing and answered Ok.
- `Done`: the fitted mode is the mode, the device took the bind of its screen
  where the display is composed, and the scale is the one the EDID gives,
  unless a verb's or a chord's override stands, or the platform declared a
  scale, which `derive_scale` answers before it looks at the EDID: the
  declaration carried to the mode (above). The pump says
  `... followed, WxH at S%`.
- `NoMode`: the rect leads to no mode, and the mode that stood stands. It is
  on the display that is now, so `display_read` is made for it as under a pin
  (below), with the reason `display`; `NoMode(Some(errno))` is what that read
  left owed, and the pump asks again for it as for an `Unfinished`.

An asking that was made and failed, `Failed` or `Unfinished`, is counted
whatever the engine is afterwards. `Follow::retry` asks again up to six times
with waits doubling from 300 ms, 18.9 s in all, each wait running from the
failure (`... not followed (errno E), to be asked again`; `... the mode is
WxH, not finished (errno E), to be asked again`). After the sixth, or with the
device dead, the event is given up (the same lines without their last clause)
and the next one starts afresh. A stall that begins inside an asking is such a
failure. It was held, uncounted, until audit round 2: a device that stalled
inside every asking would then have had the change begun without end, a screen
made and given up each time. When the askings of an `Unfinished` are spent the
mode stays the fitted one; `bind_pump` goes on asking for the bind, and the
EDID is asked for again when a scale is next derived (a reset, `scale auto`, a
`mode` verb) or at the next asking.

An event under a pinned mode changes no mode. The pump says `... the mode is
pinned and stands` and calls `display_under_pin`, which asks the device for
the host's rect and hands it to `display_read`, as a follow does once its mode
is settled: `display` is written, `edid_stale` set, a declared scale derived
again once the bind holds, the EDID asked, and the scale derived again, each
with the reason `display` in `tapestryd: scale A -> B (display)`. `Done` is
said as `... WxH at S% on a display of WxH`. What fails is held, counted and
asked again by the same `Follow` as a follow's asking, and `step` answers
`Pinned` again for it while the pin stands; a rect that was not answered is
said as `... its display not read (errno E)`. Until 2026-11-12 the arm set
`edid_stale` and derived nothing, so a window resized or moved to another
display under a pinned mode kept the scale it had until a reset, `scale auto`
or a `mode` verb derived one. (Until round 4 a reset under a pin derived from
the millimetres of the display that was.)

Whether the EDID was answered is Lictor's to say. Its `query_edid` answers
`Ok(None)` for a device that refuses the command or sends no block worth the
name (the scale is then 100), and an error when the command was not answered.
Until round 2 it answered `Ok(None)` for both, and a stall at that step set
the scale to 100 on a `Done` ([[sub-lictor]]).

**What the device is known to scan.** The device takes a scanout command (a
bind, a blob bind, a disable), or refuses it, or does not answer in time; and
one that was not answered may still be executed (`docs/GPU-DESIGN.md` 4.5.15:
the broker parks its resource until a later one is accepted). From then until
a scanout command is accepted, what the device scans is not known.
[[sub-lictor]]'s proxy keeps that as `Gpu::scanout_unsettled`, for every
scanout command this compositor sends from anywhere in it: set when one was
sent and the broker's stall count moved inside the call, cleared by one that
is accepted, left as it is by a refusal that was answered. A restore of the
seat's that ended on a blank output unsettles it too (R4-F3): the broker counts
those (`Stats::restores_blank`), every reply carries the count, and the proxy
marks the scanout unknown on a reply where it moved.

The command that turns the display off is owed on its own (`Gpu::scanout_off_owed`,
`gpu_api::scanout_off_owed_after`): set when one was not accepted, whatever kept it, and
cleared by any scanout command that is accepted. `scanout_unsettled` cannot say it. A
disable sent while the engine is stalled already is refused before it is staged, so the
count does not move inside it and the flag keeps its value, while the picture that was to go is
still scanned; and `display_disable` has cleared `bound` by then. `bind_pump` sends the
disable again while nothing is meant to be shown, also under a pending switch to direct, whose client
may never draw. Witness: `ls-gpu-stall` leg C.

Round 2 had the compositor keep a flag of its own, set by hand at the three
places that bind a screen. Round 3 found a fourth bind that nobody had marked:
the switch to direct binds a client's buffer while the scanout still reads
composed, and if that bind was not answered and the layout then wanted the
composed state again, the pending switch was dropped without a bind, the
device could scan the client's buffer while the compositor composed into its
screen, and nothing looked again. So the fact is read where every such command
passes, and the by-hand flag is gone.

`bound` (`usr/tapestryd/src/bound.rs`) is what the device is taken to scan: the
resource of the last bind that was accepted, with the surface it is a frame of,
or none after a disable, accepted or not (a disable that was refused has its
resource parked at the broker). The screen and a self-test's image are the
compositor's own and are no surface's. Whether a bind is needed is decided only
through `scans(res)`, which is that resource with the scanout not unsettled. Four places read it so. `composed_bound()` is true when
the display is not composed, or has no screen, or `scans` the screen's
resource. And the three places where the direct state skips a bind, because
the device already scans the resource (a 2D present of the slot that is bound,
a present of an adopted GL source, an image poke), bind when `scans` is false,
so the first present after a bind that was not answered settles the scanout.

Other places read `bound` without the flag, each to decide whether a
resource may be let go or whether a disable is owed: `release_displaced_gen`,
`storage_unbound` (which gates a storage offer's suspend and its abort),
`reconcile`'s Off arm and `retire` (next paragraph),
`gl_evict_res`, the eviction at a context's retirement and at a buffer's
destroy, and the `bound` field a client reads of its image. The field does not
make them safe and does not need to: a resource the device may still scan was
parked by the broker when its bind or its disable was not answered, and the
broker defers its unref until a later scanout command is accepted
(`docs/GPU-DESIGN.md` 4.5.15). What they can get wrong is what the glass
shows.

**A tile goes with or without its pixels.** `retire` reconciles whenever the surface had a
pane, the status bar or the rail, whether or not it has a weave. It did so only inside the
weave's arm: a hidden tile that had given its pixels back left the pane tree changed and nobody
told, so the focus went to a neighbour that was neither drawn, offered its pixels nor sent
TEV_FOCUS until something else reconciled (S29-772; `tapestry-storage`, the leg "a tile
without pixels closes").

**A surface's picture goes with it.** While a surface changes its source (its
client names another buffer, or withdraws the one it had) the scanout reads off
and the old picture stays up on purpose, until the next present binds the new
one. A surface that retires in that window will present nothing more. So `retire`
asks `bound.shows(n)`, whose picture the device has, and disables the display if
it is the dying surface's; it asked the client's present consent before, which by
then names another resource or none, and the picture of a program that was gone
stayed up until something else was bound. A console that has nothing to print
binds nothing. `reconcile`'s Off arm disables for the same reason where the
scanout reads off and something is bound. Where the bind or the disable was
itself not answered, `bind_pump` sends the disable again while the display is
meant to be off, the scanout is unsettled and no switch is pending. `retire`'s own
disable decides only where the surface that is left can be shown directly and has
not presented yet: a composed screen or an empty workspace replaces the picture in
`reconcile`. Witness: `warp-prove img-close` (`tools/warp/warp-img.exp`, a Venus
host): two windows of the display's size on a workspace of their own; the upper
one's image is withdrawn, still up, and off the display once that window is closed.

`composed_bind_holds()` binds the screen again when `composed_bound()` is
false and says `tapestryd: scanout composed (WxH) res N bound, late`. It says
`... bound again: the seat returned to a blank output` instead when the proxy's
`restore_blanked` says a trusted episode's restore disabled the output (the frame
given up at the restore, [[sub-lictor]]). The fence pump's call each pass carries
the count, so that bind comes on the first pass after the seat returns
(`ls-graphical-sak-blank`). An
accepted bind settles what the device scans, because the device takes its
commands in order: a bind sent earlier and never answered was executed before
this one or never will be. Then what the host holds is established again,
because what was pushed while the device did not answer never reached it: a
pending switch to direct is forgotten, and `reconcile()` runs with the
geometry marked changed. Where the layout wants the composed state that is a
structural pass, which repaints the screen, pushes the whole buffer and sends
every client a CONFIGURE to draw. Where it wants the direct state (the one
client shown fills the display), the pass only begins the switch again, with
its request to draw: nothing is pushed, and the screen just bound shows what
the host last held of it, the frame the display showed before the switch was
tried, until the client's present makes the switch. Until round 3 the late
bind was followed by a flush alone in both cases.

It has three callers. `change_mode` begins with it, so no screen is made while
the device is not known to scan the standing one. An accepted SET_SCANOUT has
the broker let go of what it had parked, all but the resource just bound,
except an entry whose deferred free the engine does not take, which stays; so
a change that is begun again and again parks one given-up screen at most while
the engine takes commands. The broker can park 16 and loses track of a 17th.
`follow_display` calls it after the change. And `bind_pump` runs once a pass:
with the engine live, it puts right whichever state shows something.

- Composed and not `composed_bound()`: it calls `composed_bind_holds()`.
- Direct and unsettled: it sends the client a CONFIGURE to draw
  (`tapestryd: scanout direct N is not known to be scanned; its client is
  asked to draw`, said once a stretch), and the client's present binds.
- Off, or still the boot's scanout: nothing. The compositor shows nothing
  then. The device may still show a resource whose bind or whose disable was
  not answered, which the broker keeps parked, until the next scanout command
  that is accepted.

`display::Backoff` paces it. The first attempt of a stretch is made on the
pass that finds it, unless a caller's own attempt has just failed, in which
case it waits 300 ms; after that the waits double to 9.6 s and stay there. A
bind refused before it was sent, because the engine was not live, is no
attempt and lengthens no wait. The pacing starts afresh once nothing is owed.
It does not give up while the engine is live, and a dead engine is not asked.
This covers every way into the state, an explicit `mode W H` included. Until
round 2 only a followed event had its bind looked at again, and a display that
stays composed binds its screen once, so nothing else would have.

`change_mode` is the body `set_mode` had, in a new order.

1. A bind that is owed is asked for; if it is not taken the change is not
   begun.
2. It says what it begins: `tapestryd: mode AxB -> WxH (scanout S)`.
3. The new screen is allocated. A change whose screen cannot be made, which
   may be one nobody asked for, costs nothing.
4. The menu's card is dismissed. This comes before the bind because a dismiss
   retires a surface, and that must find the standing display whole. So a
   change whose bind is not taken has by then closed an open menu.
5. A composed scanout is bound to the new screen before the old one is freed.
   A bind that is not taken frees the new screen and leaves the old geometry
   (`tapestryd: mode rebind failed; old geometry retained`). If the device
   refused it, the device still scans the standing screen and nothing is
   owed. If it was not answered, the scanout is unsettled and the standing
   screen is bound again: by the reading of the display that a followed
   change makes when it fails (`display_read`), where the engine answers
   again by then, and by `bind_pump` where it does not or where a verb asked
   for the change.
6. Held presents are dropped. Only now, when nothing is left that can fail: a
   change that is not made sends no CONFIGURE, and a present dropped for it
   would not be made again.
7. The geometry is committed and `reconcile()` runs.
8. It says what came of it: `tapestryd: mode WxH is up (scanout S)`, or
   `tapestryd: mode WxH is set; the display is not bound to its screen`.

It also runs from the pass now, with no request in hand; nothing in it reads a
connection.

`mode auto` answers Ok for `Done` and for `Unfinished`, and unpins for both:
the mode is the host's, which is what was asked. For `Unfinished` it calls
`Follow::again`, and the pass asks again after 150 ms, with all six askings,
for what is owed. A verb that is taken says `tapestryd: mode auto: WxH at S%,
following the host`. `NoDisplay` is `E_AGAIN`, `NoMode` `E_NOMEM` (with
`Follow::again` when its display's read left something owed), `Failed` its
errno. A verb that is refused left the mode that stood and a pinned mode
pinned; what it may have cost is an open menu (step 4).

**Lines.** `tapestryd: mode WxH for a display of WxH` when the fitted mode is
not the host's size; `tapestryd: mode AxB -> WxH (scanout S)` and `tapestryd:
mode WxH is up (scanout S)` around a change; `tapestryd: display event N:
asking the host`, `... followed, WxH at S%`, `... the mode is pinned and
stands`, `... WxH at S% on a display of WxH`, `... its display not read
(errno E)` with or without `, to be asked again`, `... no display to follow;
WxH stands`, `... the device is stalled;
to be asked when it answers`, `... not followed (errno E), to be asked again`,
`... not followed (errno E)`, `... the mode is WxH, not finished (errno E), to
be asked again`, `... the mode is WxH, not finished (errno E)`, `... not
followed, the device is dead`; `tapestryd: scanout composed (WxH) res N bound,
late` for a bind of the screen made again after one that was not taken (by the
pass, at a change's first step, or by the follow after its change), and
`tapestryd: scanout direct N is
not known to be scanned; its client is asked to draw`; under the stall lever,
`tapestryd: test-latch-dead: the mode's bind retires past its deadline`,
`... the bind of the switch to direct retires past its deadline` and `... the
display's EDID retires past its deadline`; and from the
test of a size,
`tapestryd: mode WxH refused -- screen weave N unallocatable (rc)` and the
same with `surface weave`.

**Tests.** The rule, the timing and the backoff are host tests in
[[sub-libhalcyon]]. Two scenarios run in a guest, both on the gate image (they
log in), sharing their procedures in `tools/interactive/display-follow.tcl`.

`tools/interactive/ls-display-follow.exp` boots a device of 3456x2160 and
wants the mode 1728x1080, then tells sizes as a VNC viewer does
(`tools/interactive/rfb_resize.py`, SetDesktopSize) and wants the mode at
2000x1280, at half of 5120x2880, at the last of a train of three, and at
640x400, and wants a host of no size left unfollowed. For each mode it wants
the lines of the change: `mode AxB -> WxH (scanout direct)`, said before it,
`is up (scanout composed)`, said after it, and `followed, WxH at 100%`, said
last, when the bind and the scale are settled too. Then the scanout QEMU dumps
at that size with more than one colour on it; the console's size in cells from
`/dev/winsize` (10 by 22 pixels a cell), which a console that was never told
of the mode, or never laid itself out again, does not change; and a dump that
differs after a command is typed, which it does not if the device scans a
screen nobody draws into. Every change in it begins from the direct state: the
console is the one thing shown, so the device scans the console's own buffer
before each change and again soon after it, the three readings are of that
buffer, and the change's own bind of a new screen never runs. The lines that
must not be said (an allocation that failed, a bind not taken, an asking that
failed or was left unfinished, a pinned mode, an extinction) are armed once
with `expect_before`, which puts them ahead of the patterns of every wait from
the boot to the shutdown, the shared library's waits included; the redraw
waits for its command's own output, so a line said during it fails under its
own label. Its last follow, to 1280x800, is made with nothing presenting. In
every leg before it the console's cursor blinks, and each blink is a present
whose reply carries the broker's count of display events, so those legs would
pass with the count left out of the news. The last leg first sees the picture
change with nothing typed, then turns the blink off (`aurora-push` of
`cursor-blink off`, session-scoped) and sees the picture stand for eight dumps
before telling the host. Nothing asks the broker between the tell and the
follow, so the count can reach the compositor only as GPU news (vote M37).

`tools/interactive/ls-display-stall.exp` makes a bind go unanswered, three
times, and makes a change from the composed state. It boots with the stall
lever (`thylacine.test-latch-dead`, below and in [[sub-lictor]]): the next
synchronous command is executed and then reported as past its deadline, so the
reply reads the engine live with the stall count moved, which is the state
`scanout_unsettled` is derived from. The lever's display half is aimed by the
host's size (`test_stall_aim_host`, once a size; each shot a `TestStallShot`,
bound to the compositor's connection, so it rides the step's own request and
neither the broker's owed-free pass nor a takeover can take it, round R4): a
display event for a host 797
pixels high stalls the bind of its mode's new screen (the change's own bind
from the composed state, the bind on entering it from the direct state; a bind
that was owed before the change takes no shot), one for a host 787 high stalls
the bind of the next 2D switch to direct, which is the one that follows the
change, one for a host 1277 high stalls the EDID query the followed change
ends with (`StallStep::Edid`, the shot taken in `display_read` after a
declared scale is derived; `ls-display-follow-edid.exp`'s), and one for a host
777 high stalls the next command by which `reconcile` turns the display off
(`StallStep::Off`; leg E: the pump sends it again). A shot is not kept
for another display: a display event for another host clears a pending one,
the next aim clears one that found no step, and so does a change that fails.
Until round R3 F8 an aim whose change ended before its step (the EDID's, when
the bind did not yet hold) could fire at a later display's step. The aim's
state is `tapestryd::display_stall` (2026-11-13): seven mutants, F8's clear
taken out among them, each turn one of its five host tests red. That `follow_display`
hands it every display it asks for is one line of the bin, read and not run:
no scenario asks for a display other than the aimed one while a shot waits.
Its legs:

- A, from the direct state: the bind on entering the composed state is not
  answered. Wanted, in order: `BIND FAILED`, `mode WxH is set; the display is
  not bound to its screen`, `bound, late`, `followed`.
- C: the change is made, the console draws, and the bind of the switch to
  direct is not answered. Wanted: `bind REFUSED`, then `bound, late` before
  any switch is made, then `scanout pending-direct` and the switch. Nothing is
  typed in between. Without `bind_pump`, or without the proxy's flag, the
  switch is still made, by the console's next present of its own (its cursor
  blinks), with nothing having bound the screen meanwhile, and `bound, late`
  is never said: the leg reads which of the two lines comes first. This is
  round 3's finding.
- B, from the composed state (the console's pane split by Super+H): the
  change's own bind is not answered. Wanted: `mode rebind failed`, then
  `bound, late` for the standing mode, then `not followed (errno E), to be
  asked again`, then the second asking makes the change. The bind is the
  failed change's own: it reads the display it was for (round R1 F1), and
  under the lever the stall is over when the change returns. The same read
  is made for a `mode auto` that is refused, so under a declared scale the
  mode that stands may be rescaled for the display that is now although the
  verb answers an error: the display did change, and the mode is shown on it
  (round R2's question). Until f5e8bd028
  the bind was `bind_pump`'s, a pass later, and the leg read it after `not
  followed` and before the host was asked again (round 2's finding: between
  the two the device scans the screen that was given up). The leg fails on
  that older order, so it also knows a failed change that reads nothing. In a guest
  (2026-11-13) the leg is green on the compositor as it is and red at that
  check on one whose failed change reads nothing.
- D, from the composed state with nothing stalled: `mode AxB -> WxH (scanout
  composed)`, the dump at the new size, and a dump that differs after typing,
  which here is read off the composed screen.

The order of two lines is read with one pattern that is either of them,
which matches the earlier; a list of two patterns is taken in the order
listed.

The dumps are taken with `tools/screendump.sh -P`, which hands out a true P6.
QEMU writes each row of its PPM at pixman's stride, the row rounded up to four
bytes, so at a width that is no multiple of four (1118 and 1238 here) its file
is longer than its header says, and the tool takes the padding out
([[sub-substrate-gates]]). The scenario's first run on a guest failed there,
with every line of leg A said in the order wanted.

Not reached by either: a pinned mode under an event (the two calls in the
verbs; `ls-display-follow-declared.exp` has one, above); a stall that is standing when an asking comes, which holds the event
(noted and waited out by both scenarios, made by neither); an EDID that is not
answered, so `Unfinished` by that way, `edid_stale`, and the asking again at
a derivation; the direct state's
repair, where a present of the client's own is what binds; the later waits of
`Backoff`; the adopted GL source and the image poke, whose bind no lever
stalls; a follow across the trusted screen; and the scale a host's millimetres
give (a VNC viewer tells none; measured with the Mac app,
`docs/MAC-RUNNER.md` M-8).

## Purpose

The compositor serves
`/dev/tapestry`, and holds the server half of [[inv-i40]]. Clients hand
it pixels through a shared page (a *weave*) and a 32-byte present
descriptor; it transfers, flushes, and either scans a client's resource
out directly or composes several into its own screen buffer.

Warden gives Tapestry a DMA allowance and a normal seat-client designation.
[[sub-lictor]] owns the physical GPU/input functions and mediates the typed
broker. Tapestry retains surface layout, application contexts and normal
composition, but has no display/input BARs, queues or IRQ authority.

Since the Warp arc it is **also the GPU seam**: when the device offers
`VIRTIO_GPU_F_VIRGL`, tapestryd serves a second tree, `/srv/warp`,
through which a client creates a virgl context, mints GPU buffer
objects, and submits 3D command streams. That half holds [[inv-i45]] —
whose **guest-exposure axis** is what this dossier describes; its host
and v3d axes are reserved and unbuilt respectively, so cite the axis
rather than the bare number.

**Trusted episode boundary:** Tapestry pauses normal hardware requests while
Lictor owns an episode. On the changed generation it releases held keys/buttons
to their original live surface generations, clears modifier/chord state and
forces a complete repaint. Its GPU/input modules are broker proxies; the raw
transport lives in Lictor. Existing resource/present protocol semantics below
remain at the application-facing boundary; references to physical queue execution
belong to [[sub-lictor]]. Pi hardware qualification is separate.

## Contract

**The tree** is `/dev/tapestry`: a global `ctl`, `surface/` (with `new`
as the mint file, then per-surface `ctl`/`weave`/`present`/`event`/
`geometry`), `layout`, and `pane/<id>/`. Surface qids carry bit 40, pane
qids bit 41 — the same template ptyfs and netd use.

**The client protocol**, in the order a client uses it: open
`surface/new` (the mint rebinds the fid onto the new surface's ctl),
write `create W H`, `Tweft` the weave fid for a share id, `SYS_WEFT_MAP`
it, then write 32-byte present descriptors and read the event stream.

**The present descriptor** is version-pinned, names a slot and a damage
rect, and carries additional rects inline when `rect_count ≥ 2` — the
payload already lives in the client's registered buffer, so a separate
slice reference would be redundant indirection.

**The isolation contract (F2):** a surface resolves **only** for the
connection that minted it. Every client attaches its own session — open=
connect on `/srv/tapestry` mints a fresh SrvConn and dev9p session per
opener — so connection *is* client session. Procs that deliberately
*share* a session (fd inheritance, or ops through a login's `/dev/tapestry` mount)
share its surfaces: the Plan 9 shared-mount semantic, capability-coherent
because the session **is** the capability.

**The pane and layout tree is deliberately connection-global.** F2 gates
surfaces; it never gates the shared tree, because the tree is the window
manager's, not any one client's.

### Native application metadata

A hosted surface's `title TEXT` control updates its hosting pane's canonical
`tag` and sends the session a layout event. Halcyon reads that tag for native
applications as well as its own shell panes; there is no second, unread title
store. The surface control remains restricted to the owning connection and
cannot name a different pane. An unhosted surface has no pane title and the
operation returns `EINVAL`.

The layout text marks system-background leaves with an optional `backgrounded`
token after the geometry/weight. This is distinct from `hidden`, which also
covers foreground tabs and zoomed-out siblings. Halcyon's footer excludes
background leaves explicitly; absence of a session PTY does not imply a
background renderer. Gallery and other native graphical clients count as panes.

### The Warp tree — `/srv/warp`

Served only when virgl is negotiated. `ctl`, `caps` (the `GET_CAPSET`
blob), and `ctx/` with `new` as the mint file; a minted ctx exposes
`ctl`, `fence`, and `bo/` (again `new` as mint, then per-BO
`ctl`/`map`/`info`). Warp qids carry bit 42, with bit 39 marking a ctx
node and bit 38 a BO node — the same tag-bit template as the surface
tree, one level deeper.

A client's path is: open `ctx/new` → write its capset and ring count →
open `bo/new` and write a geometry → `Tweft` the BO's `map` fid and
`SYS_WEFT_MAP` it → write command streams to `ctl` → read `fence` for
completions. A `create3d` names the client's process to Lictor as the payer of the
host memory (`lictor::texture::payer`). Past that program's share it is refused as
`E_NOMEM` with nothing made (vote M117; [[sub-lictor]]), and the global `ctl` shows the
share, the whole and the peaks (`tex-share` to `tex-peak-all`). The context's venus half names
the same payer (`WarpCtx::payer`), for the program's share of the device's host-visible window. A `ctx/new`, a
`create3d`, a ring, device memory or a presentable that a stall kept from the device is
`E_AGAIN` (`Comp::mint_errno`): nothing is installed, no refusal is counted, and the
client asks again by the clock, from `bo/new` for a `create3d`, whose record is used up
either way. Device memory or a presentable that names a memory object (`mem_id` not 0) is
`E_STALE` instead when a stall began inside the request (`Comp::export_errno`): the late
create uses up the one export the host gives that object, so its client allocates the memory
anew. Mesa then frees the spent object behind a round trip on the virtqueue, since the late
create still names it (`usr/ports/mesa/test/memory-spent.py`). `lictor::gpu_api::unmade` decides all of these and is tested on the host; the broker's
`Later`, for a request it held back for the client's own work, is `E_AGAIN` in each. So is no
room in the window while another context of the same program waits for its last job
(`Comp::window_errno`, `warp_ids::window_comes_back`, which the host tests; S29-708): the broker hears of
that context's places when the job is done. A
context whose last `create3d` was told `Later` asks for the room first (`WarpCtx::asks_room`,
`TextureRoom`), before the backing is made: it asks many times, and a
backing is a DMA buffer that would be made and thrown away each time. While the engine stands stalled no backing is made for a `create3d` or a ring in guest
memory at all, since a client asks many times. A context's 1024 textures
and buffers are `lictor::limits::CTX_BUFFERS`, which Lictor sizes its ledger by. The
daemon's own objects have a part of that ledger that no client's can fill, and an
assertion beside the caps in `server.rs` adds up those that are alive. Entries whose free is
owed and what an earlier compositor left use the margin above that sum, which nothing bounds;
a part that is full refuses cleanly.
`present-to <surface> <bo>` (Warp-4) is how a GL client
gets its result on screen: the ctx *consents* to displaying one of its
BOs on one surface.

That consent is **pinned to `(slot, gen)`**, not to a slot. A surface
slot is reusable, and a consent naming only the slot would re-arm itself
against whatever surface next occupies it — a client displaying into a
stranger's window by outliving its own.

Bounds: 8 contexts globally, 1024 BOs per context, 8 in-flight fences
per context (`FENCED_SLOTS / 2`), 64 MiB of backing per context.

## Mechanism

The weave lifecycle, which is the spec's state machine as built
([[spec-tapestry-present]]):

| spec | code | what happens |
|---|---|---|
| `WeaveFirst` | `create W H` → `alloc_weave` | `t_dma_create_weave`, or `t_allocate_funded` with a voucher (the kernel-minted share-admissible subtype) + map + **zero** + `RESOURCE_CREATE_2D` + whole-weave `ATTACH_BACKING` |
| `Reweave` | `resize W H <serial>` → `resize_ack` | mint the new generation, displace the old |
| `Map` | kernel-side | the client's `SYS_WEFT_MAP` claims the share **consume-once**; tapestryd never observes it |
| `Submit`/`Complete` | `present` | validate → `TRANSFER_TO_HOST_2D` → `RESOURCE_FLUSH` → `Rwrite`, all inside one dispatch |
| `RetireDisplaced` | `present`'s tail | the first post-fence present drops the displaced generation |
| `Destroy`/`ServerRelease` | `retire` / `release_gen` | the five-step teardown below |

`armed` becomes real **lazily**, at a `Tweft` (`weft_ensure`), and anew at
every one (`share_anew`, 2026-12-25): the last share is disarmed and another
made. The kernel takes a share before it asks whether the program has room
for the mapping, and does not tell this server of a refusal, so an id given
out twice was good for nothing the second time, and a tile whose new pixels
did not fit beside the old stayed blank until it was hidden and shown
(S29-469). A program can so map its own pixels more than once; each mapping
counts against its own bound. The same goes for a GPU buffer and for a
command ring, and the broker does it by itself for the host's memory. netd's
flow rings and nocturned's audio rings keep their one share, because one
mapping alone may drive them. The spec's Map guard is indifferent to *when*
registration happens; it cares only that retire disarms the last share.

The weave is **zeroed at allocation** — a DMA chunk must never leak a
prior occupant's bytes into a client mapping. It is triple-buffered: one
weave carries three page-aligned slots, and a present names the slot.

**The retire ordering** — `retire(n)` and its per-generation twin
`release_gen`, five steps whose order is the whole point:

1. **Quiesce.** Empty by construction (see Concurrency).
2. **`SYS_WEFT_UNSHARE`** — registry removal *before* page free, so a
   claim racing the retire finds nothing and fails closed. This
   discharges `NoStaleMap`.
3. **Scanout release** — forced explicitly, because two reconcile arms
   can leave scanout still naming the surface.
4. **`DETACH_BACKING` + `RESOURCE_UNREF`** — the resource dies before
   its backing.
5. **Unmap + close the weave** — `serverRef` drops. The pages survive
   until the client's mapping ref drops too, or until the kernel reaper
   force-reclaims an orphaned mapping after the compositor dies.

`retire` also clears a `last_focus` naming the slot (a stale one would
suppress the focus-gained event for a *future* surface minted there) and
closes the hosting pane before reconciling.

**The generation fence.** `resize_ack`'s `Rwrite` completes only *after*
the new generation is allocated, and the connection's frame stream is
FIFO — so every present sent after reading that ack validates and blits
against the new geometry. No per-present serial tagging is needed; the
reply ordering carries it. The new generation is minted **first**, so an
allocation failure leaves the current one untouched and the offer
standing for a retry. The displaced generation drains *passively* —
never read again, its last content still displayed, so tearing-freedom
holds — and retires at the first post-fence present. At most one drains;
a second reweave returns `E_AGAIN`. A resize-ack that arrives DURING the
drain is likewise refused `E_AGAIN` and its deferral latched
(`Surface.ack_deferred`); when the drain completes at that first post-fence
present, `release_displaced_gen` **re-offers** the standing configure under a
fresh serial (A-F2, [[chg-2026-09-06-harc-audit-close-r1]]) — because a client
that only drains-and-acks-the-newest would otherwise never re-ack the refused
offer and never learn its new size, a recovery no client implemented and latent
since G-6b.

### The fenced lane

The 3D half cannot be synchronous — a GL job takes as long as it takes —
so Warp-2d added a second lane beside the synchronous ring rather than
converting it. The audited two-page ring is **byte-identical**; fenced
chains get their own DMA region.

**The fence mechanism is borrowed, not built.** Setting `hdr.flags` bit
0 makes the device withhold that command's response until its fence
signals. So the used-buffer notification *is* the fence completion:
there is no fence machinery here, only a label on something the
virtqueue already does.

Slot `i` owns a fixed descriptor pair `(2+2i, 3+2i)`, a request buffer,
and a response header. Completion is attributed by **used-entry id** —
the head descriptor names the slot — never inferred from a ring cursor,
because up to `1 + FENCED_SLOTS` chains are outstanding at once and the
single-in-flight cursor check that the synchronous lane used cannot
survive that.

Three postures govern failure, and they are deliberately different:

| posture | trigger | effect |
|---|---|---|
| `dead` (latched) | any submit/ring failure, or a used entry naming a chain never published | every later submit fails fast — after one, no cursor can be trusted, and a freshly-zeroed response buffer reads as `resp_type=0x0` |
| abandoned | a chain unretired for 30 s | *that slot's bookkeeping* is reclaimed; the engine is **not** declared dead |
| refused (`E_AGAIN`) | every slot in flight | the client retries |

**A slow device is not a dead one**, and the distinction is the whole
design: tapestryd *is* the console, so a false dead-latch costs the
user their machine. That is also why a full lane refuses rather than
blocks — the serve loop must stay live.

Abandonment never frees anything the device might still touch. The
descriptor pair is **poisoned** (retired from the pool, not returned),
the owning context is marked, and every later retire under that context
**leaks rather than frees**. If the device does eventually retire the
chain, that late retire is proof it has finished: the slot un-poisons
and a *vindication* travels back to the seam, which frees the parked
backings. Leaked bytes and leaked *count* are both charged, and both
reset only at that live un-poison — an uncharge is honest only when
paired with the drop that actually frees.

The seam mirrors this. A context whose destroy arrives with fences in
flight is marked `retiring` — **instantly unresolvable to every client**
— and a per-pass pump finishes it once quiesced. Termination is the
driver's: an unretired fence is abandoned within the bound, which
decrements the counter, so the count always reaches zero. A wedged
context does not free its slot either, because `dev_ctx = ctx_base + slot + 1`:
handing the slot on would hand a live device context id to the next
client, and a stale stream would execute against a stranger's context.

**Readbacks park in the broker (operator vote 81, GPU-DESIGN 4.5.13).**
QEMU decodes a `TRANSFER_FROM_HOST_3D` synchronously under its big lock, and on
V3D a readback of a busy BO held that lock for the BO's whole queue, freezing
every vCPU that touched emulated hardware. Lictor now holds a readback, the
client's or the compositor's, until its context's earlier chains retire, and
holds that context's later chains behind it. The seam sees no change in its
counts: a parked chain has its fence id and its slot, and it counts in
`fences_in_flight`, `ctx_fences_in_flight` and the outstanding count
(`fenced_outstanding`) that keeps Lictor's serve loop at its 1 ms pace. Each tag carries how long the chain was parked and
how long it took from publication to retirement. The ctx ctl reports both for
the context's last readback (`readback-parked-ms`, `readback-exec-ms`), and the
warp ctl reports both for the last landed compositor readback
(`rb-last-parked-ms`, `rb-last-exec-ms`); a refused readback reports neither,
since it ran for no time. Any chain parked behind an abandoned chain of its
context, and every parked chain on a dead engine, is released (`released` on
its tag). A released chain is not a completion and is never counted: counted,
the dense `fence_signaled` would pass the abandoned fence ahead of it, and paid
at a later vindication it would resume a stream that lacks the released draws.
A released client chain instead raises `WarpCtx::released`, which ends the
context's fence stream for good: both fence-file readers answer EOF,
`warp_fenced_admit` and `verify` refuse with E_IO, and the compose path treats
the context as poisoned. The ctx ctl reports `released N`, after the prefix a
client parses (a client learns of it from the EOF). Device liveness
stays `fence_poisoned`'s, so the vindication still un-poisons and reclaims, and
destroy takes the ordinary path. The latch takes effect only at the next
pump, so a chain admitted in between from the older view reaches Lictor, which
keeps the same latch at the release and releases that chain too (sub-lictor). A
compositor readback is counted `rb_dropped` by `comp_readback_retired`, before
`cost readback-wait` (a completed readback's sample), and `gl_adoption` already
refuses the poisoned context, so the reserved slot is not held for every other
surface. The test build's warp ctl census prints a `fenced-parked` row per
parked chain (slot, fence, ctx, ring, rb, comp, parked_ms) after the
`fenced-held` rows (Lictor's `fenced_held` returns both, as `gpu_api::HeldRow`).

### The coherent ring lane

Warp-6 V-3a adds a third client transport beside the synchronous ring and
the fenced lane: a **coherent shared-memory ring**, one per `ring_idx`
(0–63; Venus allocates one per VkQueue). It is a weft-shared GUEST blob —
`t_dma_create_gpu_bo(GUEST)` + `t_weft_share`, the client claims it with
`SYS_WEFT_MAP` — so both sides read and write the same pages with no
per-op syscall. No new kernel primitive: it rides the BO + weft + blob
machinery the earlier Warp arcs built.

The blob opens with a control header at offset 0, four SeqCst words:

| off | word | writer | meaning |
|---|---|---|---|
| `0x00` | `head` | **guest** | producer index |
| `0x08` | `tail` | host | consumer index |
| `0x10` | `idle` | host | 1 = pump parked; the guest kicks iff `idle==1` |
| `0x18` | `seq`  | host | monotone completed-seq feedback |

The CS ring proper lives past `WARP_RING_HDR` (`0x40`). A ring is capped
at `WARP_RING_MAX` (1 MiB) and refused if zero, unaligned, over-max, at a
`ring_idx >= 64`, or duplicating a live index (`wring_mint`). Mint zeroes
`head/tail/seq` and parks `idle=1`. The Tweft share is lazy — minted at
each `Tweft` (`share_anew`) and disarmed at teardown
BEFORE any backing free, so a client's live mapping survives via the #847
dual count (`wring_teardown`). Rings issue no device fences at V-3a (no
submit lands, the device never DMAs a ring blob), so no wedge posture
applies to their retire.

**The qid tag.** A ring node is tagged `WARP_RING = 1 << 43` in the qid
`path`. This bit took two wrong picks first — `1 << 37` sat *inside* the
30-bit id field (bits 8..37), so `warp_id` read the tag back as an id;
`1 << 40` aliased `SURF_FLAG` — and the fix is now guarded by a
`const _: () = assert!` proving all six Warp tags (`WARP_BO`=38,
`WARP_CTX`=39, `SURF_FLAG`=40, `PANE_FLAG`=41, `WARP_FLAG`=42,
`WARP_RING`=43) pairwise disjoint and clear of both the id field and the
file-kind field. Two of the three encoding bugs were invisible to `make
test` and surfaced only on virgl, because a 2D device SKIPs `ctx/new`.

**The doorbell (`wring_kick`, [[inv-i9]]).** Writing `ring/<ridx>/kick`
sets `idle=0` and drains `[tail, head)`, echo-acknowledging each slot
(V-3a lands no device submit — the drain is a pure echo; V-3b's Venus
path replaces it with `gpu.submit_3d`). Each drain advances `tail`, and
`wring_complete` bumps `completed_seq` into the `seq` word. Two guards
make the loop sound:

- **The re-scan** is the register-then-observe half of [[inv-i9]]. After
  the loop finds nothing new it publishes `idle=1`, then *re-reads* head;
  if the guest advanced head in that idle-publish window (having elided
  its own kick because it observed `idle==0`), the re-scan catches it,
  re-clears `idle`, and continues. No advance is lost between the guest's
  head-store and the host's park.

- **The drain cap** (`WARP_RING_MAX_DRAIN_PER_KICK` = 4096) bounds one
  kick's passes. `head` is client-writable shared memory and tapestryd is
  single-threaded, so a multi-threaded client can advance head on one
  thread faster than the serve thread drains and pin it forever — a
  box-wide DoS, and tapestryd *is* the console. At the cap the kick
  publishes `idle=1` and breaks; both the direct drain and the re-scan
  `continue` re-enter the same gate, so it bounds every path. Found at
  round 2 as a live [P1]: round 1 had deferred it on the premise "the
  guest is blocked on the kick RPC so head is fixed", which names the
  wrong actor — the *kick caller* blocks, but the client's *other threads*
  own the head mapping.

**The contract the cap adds** ([[inv-i9]] guest obligation, round 3).
Breaking at the cap skips the post-drain re-scan, so for any advance still
pending (`head > tail`) at the cap the host drops its half of register-
then-observe. A ring client that blocks on `ring/<ridx>/fence` therefore
MUST re-check `idle` after its last head advance and re-kick if
`idle==1`; the host does NOT rescue a capped-out advance (fence
read/poll deliver on `completed_seq`, frozen at the cap). LATENT at
V-3a — the only client is the single-threaded prover, whose drain-to-
stable loop honors it, and a malicious client only strands *itself*. The
robust host-side rescue (a follow-up drain the serve loop runs after
servicing other conns) is OWED at V-3b, where the Venus ring is
doc-conformant and pipelined and this echo drain is gone anyway; it needs
a self-reschedule the V-3a serve loop lacks (tracked in the V-3b ring-kick
rescue design note + `docs/WARP-V3-DESIGN.md` section 4).

**Feedback + fence.** `wring_complete` publishes `completed_seq` into the
blob's `seq` word — the guest's zero-syscall poll fast-path — and the
blocking `ring/<ridx>/fence` reader learns the same value via
`poll_ring_fences` (coalesced at `reported_seq`).

### The HOST3D map-blob substrate (V-3b-1a)

Warp-6 V-3b (Model B) needs a ring that *virglrenderer* consumes, and that
demands a **host-allocated** blob (the coherent ring above is `blob_mem=GUEST`,
the opposite backing). Three `gpu.rs` methods build it — the substrate on which a
later rung mints Venus's real command ring:

| method | command | request | response |
|---|---|---|---|
| `create_host3d_blob(res, ctx, flags, len)` | `RESOURCE_CREATE_BLOB` `0x010c` | HDR+32 | `OK_NODATA` |
| `map_blob(res, offset) -> map_info` | `RESOURCE_MAP_BLOB` `0x0208` | HDR+16 | `OK_MAP_INFO` `0x1106` |
| `unmap_blob(res)` | `RESOURCE_UNMAP_BLOB` `0x0209` | HDR+8 | `OK_NODATA` |

`create_host3d_blob` sets `blob_mem=HOST3D` (`0x0002`), `blob_id=0`, and
`nr_entries=0` — the host allocates the storage, so there is **no guest
`mem_entry`** and the request is HDR+32 (the GUEST `resource_create_blob` is
HDR+48: same fixed fields at the same offsets, plus one 16-byte `mem_entry`). The
`ctx_id` rides the header; QEMU passes it straight to virglrenderer. `map_blob`
does `memory_region_add_subregion(&hostmem, offset, mr)` host-side, so the blob's
bytes surface at `hostmem_base + offset` — the PA a guest then maps via the V-2
`SYS_BURROW_FROM_HOSTMEM` — and returns the `virtio_gpu_resp_map_info` cache
word. That word is read at `RESP + HDR` (`+24`), which `submit_and_wait`'s
header-only zero (`0..24`) does not cover, so `map_blob` **pre-zeroes `RESP+24`
before submit** (the `get_capset_info` residue rule): a short-writing device then
reads as cache `0`, never a prior response's bytes.

**The venus-context requirement ([[inv-i45]], proven on GL 2026-08-24).** A
`HOST3D` `blob_id=0` `USE_MAPPABLE` blob is the **vkr (venus renderer) shm path**
(`vkr_context.c`: `blob_id==0 && blob_flags==USE_MAPPABLE`), and virglrenderer
serves it ONLY under a **capset-4 (venus) context**. A create under a virgl
context or device-global is refused (`RESP_ERR_UNSPEC` / `EINVAL`). So the ring
is minted under a venus context tapestryd owns — the [[inv-i45]] scope is the
host-side resource context, and tapestryd still forwards raw venus command bytes
without parsing them.

**The init self-test (`host3d_probe`).** Runs pre-Server, after `blob_probe`, so
no client resource or context is live. It skips *out loud* — a positive
`host3d-map skipped (...)` line, never silence — when `F_RESOURCE_BLOB` is
unoffered, when `shm_region(1)` is absent (no hostmem BAR), or when CONTEXT_INIT
was not negotiated. Two arms settle the context question: **Arm A** (a venus
capset-4 context, then torn down) creates + MAPs the blob — the positive, and the
Model B substrate; **Arm B** (device-global, `ctx_id 0`, a distinct offset) is
the **negative control** whose refusal proves the venus-ctx requirement is real,
not incidental to Arm A. Each arm's order is create → map → unmap → unref, and
the resource is unref'd before Arm A's ctx is destroyed. Because a HOST3D blob
has no guest backing, there is no `Dma` to unmap under a live host reference (the
`blob_probe` SF1 hazard does not arise here); a refused unref leaks only a
never-reused host resource id, bounded to one context's worth.

**Host prerequisite.** virglrenderer's venus renderer forks the
`virgl_render_server` binary (`/usr/libexec/virgl_render_server`) to service
HOST3D shm resource ops. Debian's process-mode `libvirglrenderer1` ships no such
binary, and without it `get_blob` returns a bare `EINVAL` with no fork-fail log —
the silent-failure signature that made the first proof a multi-boot hunt. thyla-pi
was provisioned with it (built from virglrenderer 1.1.0 source, installed
additively — it does not touch `libvirglrenderer.so`). Any fresh venus GL host
needs the same.

### The hostmem guest-map (V-3b-1b)

V-3b-1a's `map_blob` places a HOST3D blob in the hostmem BAR host-side; V-3b-1b
guest-maps it so tapestryd (and later, via weft, the client) can reach those
bytes. The allocator of that time was a page-aligned **bump** allocator over
`shm_region(1).length`, handing out non-overlapping byte offsets relative to the
region window base — the SAME frame `map_blob(res, O)` uses, so a blob mapped at
offset `O` is guest-reached at `O`. `hostmem_map_probe` allocates an offset,
creates + maps a HOST3D blob under a venus ctx, then calls
`PciDev::burrow_from_hostmem(1, O, len, cache)` — `cache` the **host-dictated**
attribute (`map_info_to_cache(map_info)`, CACHED on KVM; never a guessed WC, the
GPU-DESIGN 6.2 honored-exactly rule the V-3b-1b F1 fix established) — the
[[inv-i45]] hardware authority is the held KObj_PCI claim; the kernel resolves
`bar.pa + window + O` and maps RW into tapestryd's burrow-attach window, and
round-trips a `u32` sentinel through the returned VA. The sentinel is a **same-address, same-core**
write-then-read — ARM coherency round-trips it with no barrier — so a MISMATCH
means the VA does not alias the BAR; it proves guest ACCESS only, not
host-visibility (virglrenderer polling the ring is V-3b-1c/2, deliberately not
claimed). Cleanup mirrors the probe discipline: `unmap_blob` exactly once per
mapped path (skipped on a map/burrow refusal that left nothing mapped),
`resource_unref` unconditional; the mapped guest VA leaks until proc exit
(bounded, one page at init — a dedicated unmap is the V-3b-1c-1 ring teardown,
below). The allocator was bump-only at V-3b-1b; V-3b-1c-1 makes it persistent and
reclaiming (the engine section below). The `SYS_BURROW_FROM_HOSTMEM` client binding itself
(`t_burrow_from_hostmem` + `T_CACHE_*` + `PciDev::burrow_from_hostmem`) landed in
libthyla-rs — V-2 built the syscall but left the wrapper to V-3.

### The persistent ring engine (V-3b-1c-1)

V-3b-1b's guest-map was a one-shot probe. V-3b-1c-1 makes it a reusable ENGINE —
the substrate the client-claimable Model B ring (V-3b-1c-2) and the venus-stream
forward (V-3b-2) build on. The window's offsets come from a persistent
`Gpu.hostmem: Option<Window>` (sized once from `shm_region(1)`; lictor's
`window.rs`), **first fit over the gaps in a sorted list of places**: `drop_host3d_ring`
gives a retired ring's offset back, and a freed extent joins its neighbours, so a
persistent daemon that mints and retires rings and device memory of every size ends
with one free extent again. A free takes a place off the list, so it never needs memory;
one that is not there, with that size, is refused.

The engine is Lictor's since the device moved there ([[sub-lictor]]); what follows
describes it at its source. The compositor holds a `HostObject`, a resource id and a
size (`proxy/hostmem.rs`), and its `mint_host3d_ring` returns one already cleared.

The lifecycle is a reusable pair. `mint_host3d_ring(res, ctx, len) -> HostRing`
composes alloc-offset → `create_host3d_blob` (under a venus ctx) → `map_blob` →
`burrow_from_hostmem` (host-dictated cache), with **full error-path unwinding** at
each of the three failure points (offset → resource → subregion), so no half-minted
ring survives; a `u32::try_from(size)` guard fails a `len` that page-rounds past a
u32 rather than truncating the wire size to a 0-byte create. `drop_host3d_ring`
is the inverse (detach → unmap → unref → reclaim), and **logs** a device refusal
because a swallowed one surfaces later as a bogus `reuse=false`, indicting the
free-list for a teardown fault.

**`HostRing` is deliberately NOT `Copy`, and `drop_host3d_ring` takes it BY VALUE**
— the holotype F1 catch. A `Copy` handle + a by-ref drop + an unvalidated `free`
compose into a silent double-free: two copies each drop the same ring, `free`
pushes the offset twice, and two later mints hand ONE hostmem offset to two
clients' rings — cross-client aliasing, no log line, live the day 1c-2 adds a
second retire path (a death reaper AND a close verb, the shape tapestryd already
has for BOs). The move-only handle makes the double-drop a compile error; a `free`
oob/overlap guard (rejects an extent past the bump watermark or overlapping a freed
one) is the belt to that suspenders. The reusable lesson: a resource handle that
is `Copy` is a double-free waiting for a second caller.

**The engine proof** (`hostmem_ring_probe`, init-time, single-threaded): mint TWO
rings under one venus ctx (the allocator must hand DISTINCT offsets, `0x0`/`0x1000`),
write an **offset-derived** sentinel through each guest VA, then **re-read BOTH** —
if a host/kernel defect aliased the two backings onto one PA, one write clobbers the
other and the re-read mismatches, so the probe witnesses PHYSICAL distinctness, not
merely distinct allocator offsets (holotype F2 — the 1b probe proved only the
latter). Tear both down, then re-mint and assert the freed offset is REUSED (the
free-list). One verdict line, emitted only on the four-way conjunction:
`hostmem-ring MAPPED+ROUNDTRIP x2 (off_a=.. off_b=.. cache=CACHED) teardown+remint-reuse OK`;
else `hostmem-ring FAIL (...)`. The `venus-verdict` gate anchors on the `x2`
success line (a FAIL line — any property false — is rejected), and
`test-venus-verdict.sh` proves the discrimination without a boot, including a
`reuse=false` FAIL-line leg so a lifecycle regression cannot ride an absent-token
check. GL-VERIFIED on thyla-pi KVM/V3D 2026-08-24. What is NOT here: the ring is not
yet a client-claimable `/srv/warp` file — the weft-share of the hostmem burrow
(`WEFT_BIND_HOSTMEM`), the per-client venus device-ctx, and the `warp-prove`
cross-Proc leg are V-3b-1c-2.

### The server host3d-ring path (V-3b-1c-2a)

The 1c-1 engine minted rings internally (the probe). V-3b-1c-2a wires it into the
`/srv/warp` SERVER so a HOST3D ring is a first-class ring flavor under a client's
warp ctx — the tapestryd half of the client-claimable ring (the weft-share client
CLAIM + the `warp-prove` cross-Proc leg are 1c-2b). Four pieces, all in
`server.rs` bar a one-line `gpu.rs` wrapper and a `main.rs` call:

**The per-client venus device-ctx.** `WarpCtx` gains `venus_ctx: Option<u32>`,
**lazily** created on the first host3d ring mint (`wctx_venus_ensure` →
`gpu.ctx_create_venus`, capset-4) and destroyed with the warp ctx in
`wctx_finish` (condemn-slot-on-refuse, before the `dev_ctx` destroy — else a
reused slot could re-mint the venus id into a live host ctx). Both destroys go
through `warp_ctx_destroy_id`: one a stall refused before staging or met
(`failure_cause` says `Stall`) is owed (`warp_ctx_destroy_owed`,
`warp_ctx_venus_destroy_owed`), not final, since Lictor leaves the id
destroyable; only an answered refusal or a dead engine is final, and an
answered refusal condemns the slot for good, an owed venus one included. A
create a stall met (`wctx_mint`, `wctx_venus_ensure`) owes its id a destroy
too, its dev slot condemned meanwhile, and so do the vindication's destroys,
since no later vindication of that ctx comes. While that debt stands the connection that
asked gets no other slot (`warp_ctx_slot_asker`, `warp_ids::waits_for_its_own`): it is told
`E_AGAIN`, or one client asking again through many stalls would take them all. A create's or a destroy's
failure is read on that reply's own span (`Gpu::stalls_begun`, the count as
the broker began the request), as Lictor reads it, so a stall the broker met
between two requests never has the seam owe a destroy for an id Lictor
released. `warp_destroy_owed` runs them from
`warp_service_fences` once the engine is live, and a completed dev destroy frees
the slot (and a vindicated slot's parked backings). A slot is minted again only
once no destroy of it is owed, the venus one included, and `wctx_mint` never
reissues a pub a slot still carries (live, condemned or owing a destroy;
`warp_ctx_slot_pub`, `warp_ids::next_ctx_pub`), because Lictor's
released-stream record names the pub.

An earlier compositor may have left objects in use (vote M108; [[sub-lictor]]).
`Comp::new` reads where to start from the proxy (`Gpu::first`): the resource and
public context sequences start past the leftovers (`warp_ids::seq_base`), and every
fixed device-context id (a slot's, its venus one, `COMPOSITOR_CTX`, the probes') is an
offset from `Comp::ctx_base`, the next multiple of `CTX_BAND` (0x1000), so an offset
reads the same in every id. With nothing left all three are the usual ones and nothing
is said. Host tests: `a_compositor_with_nothing_left_behind_starts_where_the_first_one_does`,
`every_id_a_compositor_uses_lies_past_what_an_earlier_one_left`.

The warp ctl reports the gauges
`ctx-owed`, `venus-owed` and `slots-condemned`, and the monotone `gpu-stalls`,
`owed-incurred` (each debt once), `owed-ran` and `destroy-failed`, which a
recovery inside one serve pass cannot hide, and Lictor's owed frees as
`frees-owed`, then monotone `frees-incurred`, `frees-paid` and `frees-leaked`,
then `frees-retiring`, then monotone `frees-stood-down` and `frees-parked-first` ([[sub-lictor]]). A BO destroyed on a poisoned ctx still
sends its device frees: the broker takes the unref as a debt and pays it once
the chain retires, the same proof the vindication frees the parked backing's
guest half on, and once the chains already on the device that can reach the BO
retire and the device answers a repeat in time (a later chain that could reach
it parks until the free is paid, except for one window after the device was too
slow to answer the repeat of a free that ctx holds), so the uncharge there is
honest within that delay, however busy the ctx is kept; the readback leg's
TAKEN, BUSY, APART and LIFT arms witness it. The test-mode
`warp-defer-frees on|off` has the broker pass over the owed frees and retires that
the device ctx the caller's streams go to can reach (the broker bounds the arms),
which the BUSY, APART and LIFT arms and `ring-xproc`'s second owed retire use. The test-mode
`warp-keep on|off` has the caller's own context stay on its way out once it is told to go, with no work of its under way,
until `off` or the connection's end (`Comp::wctx_kept`; one in the whole system, and `on` needs a live context): `warp-hold`
cannot, because a retire ends the hold first. `ring-xproc` asks beside such a context for more than its program's share of
the window (S29-717). The test-mode bo ctl verb `stall-repay` aims one stall shot at
the broker's next repeat of that BO's free, should it be owed (the broker bounds
the shots, twelve a boot, each gone in two seconds), which the YIELD, APART and
LIFT arms use. The test-mode `warp-stall-create`, `warp-stall-destroy`,
`warp-stall-free`, `warp-stall-mint` and `warp-stall-release` verbs arm one stall shot at
the caller's own next create (of its GL ctx; the venus create is not aimed), its own
ctx's destroy, the free of the next BO it destroys, the device create of the next BO,
device memory or presentable it builds, or the detach of the next import it withdraws
(`TEST_STALL_SHOTS` per boot, one connection at a time), which the readback leg's CREATE,
DESTROY, FREE, MINT, LINK, AGAIN, YIELD and APART arms use, and `ring-xproc`'s last phase
on a Venus host. A resource create that a stall failed is the
broker's to free, not tapestryd's; an attach that a stall failed
is detached by tapestryd, and a detach whose answer was lost is the broker's to
make up once the resource is freed ([[sub-lictor]]). Until then the broker holds the pair
linked and refuses to link it again, so a consent's refused attach is detached and asked
once more (`link_res`). The
free is the last command a BO's retire sends, so the proxy sends the shot
just before it (`Gpu::test_stall_at_next_unref`). A client that mints
only V-3a guest-blob rings pays no venus ctx. Section 0.6 ratifies one venus ctx
per client (V-3b-2's forward reuses it, no rework). The id is a **dedicated band**
`WARP_VENUS_CTX_BASE (0x200) + slot`, pinned disjoint by a `const _` gap assert +
a `conv_attempt` `debug_assert`; the compose probe's `COMPOSE_PROBE_CTX` sits
above the band, pinned by its own `const _` assert. The band matters because the recon's first
choice — `COMPOSITOR_CTX + 1 + slot` — **aliases `CONV_PROBE_CTX_BASE`
(`COMPOSITOR_CTX + 1`)**, the conv-probe throwaway ids: an enumerate-mirrors catch
found by grepping every `ctx_create*` id before writing, not after a collision.
Temporally the conv throwaways are destroyed before any client mints, so the
alias was latent; the disjoint band + the assert make it structural.

**The HOST3D ring flavor — ADD, not replace.** `ring/new` accepts
`"<bytes> <ridx> host3d"` (a bare `"<bytes> <ridx>"` stays the coherent guest-blob
ring; an unknown third token is rejected). `wring_mint` gains `host3d: bool` and,
after the SHARED validation + the I-32 backing-budget + the ridx checks (so a
host3d ring is bounded EXACTLY like a guest-blob ring), branches to
`wring_install_host3d` — mint via the 1c-1 `mint_host3d_ring` under the venus ctx,
install `WarpRing { dma_fd: -1, host3d: Some(hr), .. }`. A venus-ctx or engine
failure fails the mint CLEAN (the engine unwinds its own partial state; a venus
ctx created-then-mint-fails is cleaned at `wctx_finish`).

The client numbers its rings, its memory and its images, and the answer to a mint
tells it whether the number is free again. `E_NOMEM`, `E_AGAIN` and `E_STALE` say that
nothing stands there, which holds because `wring_mint`, `wmem_mint` and `wimg_mint` look
for a duplicate before the budget. `E_INVAL` is the duplicate, and the number stays taken.
After any other failure Mesa writes `destroy` to the slot's `ctl`, and a full write or
`E_NOENT` frees the number (`slot_mint` and `slot_reclaim` in its `warp_client.c`;
`usr/ports/mesa/test/ring-index.py` asks all three over a made-up server). A ring that
the client cannot map is destroyed the same way.

**Teardown routes to the engine.** `WarpRing` gains `host3d: Option<HostObject>`;
`wring_teardown` moves the non-`Copy` token into `retire_host3d_ring` and `return`s
BEFORE the guest-blob `res_unref` / `dma_fd` path, so a host3d ring's resource is
unref'd exactly once (by the engine) — the type system forbids a second drop, and
the early `return` forbids a double-unref. `dma_fd: -1` and `va: 0` are safe at every
reader: `wring_weft_ensure` asks the broker for a host3d ring's share, `wring_kick`
refuses one, and the guest-blob detach is past the early `return`. `wring_teardown` is the SOLE ring-free path
(`wctx_finish`'s loop), so no free bypasses the host3d arm.

**The kick fail-closed guard** — the self-audit catch. Because the flavor is
client-reachable via `ring/new` at 1c-2a (not only the self-test), a client can
create a host3d ring AND `kick` it; `wring_kick` reads the V-3a `WARP_RING_OFF_*`
control header, which a host3d ring does NOT carry (its memory is Venus's format).
Un-guarded, a kick would write V-3a control words into a Venus page — bounded by
the round-2 drain cap and contained to the client's own ring (no UAF, no
cross-ctx), so not a soundness hole, but wrong. `wring_kick` now rejects a host3d
ring `E_OPNOTSUPP`; the real host3d kick becomes `gpu.submit_3d(dev_ctx, ridx, cs)`
at V-3b-2. (The `map` path already fails cleanly via `wring_weft_ensure`; the
`fence` read blocks with no completions, which is the fence contract, not a bug.)

**The boot self-test** (`warp_host3d_selftest`, called from `serve()` before
READY, self-skipping like the gpu probes) mints a warp ctx under a synthetic conn
(`u64::MAX` — unreachable by the `wrapping_add(1)`-from-0 conn counter, and torn
down before the accept loop), mints a host3d ring, writes a sentinel through one
mapping and reads it through the next, and finishes the ctx — exercising the venus-ctx create/destroy, the ring
install, and `wring_teardown`'s host3d arm end to end with NO client. One line:
`warp host3d-ring venus-ctx=<id> MAPPED+ROUNDTRIP teardown OK` (only on a
successful round-trip; a mismatch → `FAIL`, a 2D/no-blob/no-venus device →
`skipped`; 1c-2b inserts a `refcount=` field before `teardown OK`, below). It asserts the SERVER WIRING, not host distinctness — 1c-1's
`hostmem_ring_probe` already proves the physical host-backing. The `venus-verdict`
gate gains a server-path leg (the `venus-ctx=` line present on the test boot,
absent + a `skipped` line on the 2D control); `test-venus-verdict.sh` proves the
discrimination without a boot (28/28), including a `FAIL` sabotage.

Audit (holotype-reviewer Fable 5 max, family diversity): 0 P0 / 1 P1 / 1 P2 / 3
P3, all fixed; GL-verified on thyla-pi KVM/V3D. **F1 [P1] was the author's miss**:
the venus destroy sat below the `wctx_finish` leak-arm return, and the vindication
recovery un-poisons the slot destroying only dev_ctx — a wedged-then-recovered
slot leaked its venus ctx AND permanently lost host3d (EEXIST on re-mint). The
self-audit reasoned the leak arm was "consistent with dev_ctx" and stopped at the
boundary of the changed function; the bug lived one call away in the vindication
path it never opened — the whole-system-stewardship failure mode, closed by a
context-independent reviewer. Fix: destroy venus in the leak arm too (quiesced by
construction here), skip the vindicate stamp on a refused destroy. F2 [P2] the
recycled-hostmem zero above. Two gate-instrument lessons this rung: the no-boot
28/28 tests the VERDICT, not the CAPTURE — the real venus boot found
`boot-probe.sh`'s `tapestryd: gpu`-only filter dropping the `warp` self-test line
(broadened to `gpu|warp host3d-ring`); and F4, "teardown OK" was keyed on the
sentinel alone until it was made to read the poisoned flag — an assertion is not
an observation.

### The client-claimable ring and observe-and-reap retire (V-3b-1c-2b)

1c-2a left two things dead: a client could `ring/new` a host3d ring but not
**claim** it (the weft-share fell through), and its teardown lifetime was unsolved.
1c-2b closes both. The claim is the kernel's [[sub-kernel-weft]] F1 arm
(`WEFT_BIND_HOSTMEM`); `wring_weft_ensure` has the broker share the host3d ring's
hostmem burrow (`Gpu::share_host3d_ring`; `wmem_weft_ensure` likewise for a
device-memory blob), so a peer Proc can map the ring's GPA.

The hard half is the retire, and the problem is structural: a host3d ring's host
bytes are a QEMU subregion tapestryd owns, which lives **outside** the kernel's
#847 dual count — so the kernel cannot keep tapestryd from freeing an offset a
client still maps, the way it keeps a shared Burrow's pages alive. The prior art
settles what tapestryd *can't* do: Fuchsia's VMO and Genode's dataspace keep
device-memory lifetime in the kernel precisely so no userspace free races the
refcount; Thylacine can't, because `unmap_blob` is a controlq op only tapestryd
issues. So the next-best is to make tapestryd **observe** the count before it
frees — `image.c`'s cache-eviction check (`handle==1 && mapping==0`) lifted to
userspace across a new read-only syscall.

`retire_host3d_ring` reads `t_hostmem_refcount` ([[sub-kernel-syscall-dispatch]]'s
`SYS_HOSTMEM_REFCOUNT`, which returns [[sub-kernel-burrow]]'s `burrow_total_refs` —
`handle + mapping` under `v->lock`) **after** the caller has disarmed the weft
share, and reclaims the offset (`drop_host3d_ring`) only at count `== 1`: the only
reference is tapestryd's own map, no client map AND no client holding the
transferred claim pin. At count `> 1` it **parks** the ring on `Gpu.hostmem_parked`
with its VA still mapped; `reap_hostmem_parked` reclaims parked rings whose count
has dropped back to 1, run at **mint** (reclaim-before-alloc, so offset pressure
drives reclaim exactly when a new mint needs the space) rather than the completion
pump (mint runs in the serve-loop request context, where the controlq teardown
`drop_host3d_ring` issues is established-safe; the pump is not). `drop_host3d_ring`
is now reachable *only* through retire/reap, never directly on a client-shared
ring.

**Two audit rounds, both dirty, both on the reap predicate — the surface's whole
difficulty is that predicate.** Round-1: the reap first keyed on `mapping_count==1`
alone, which misses a client that has **claimed** but not yet mapped —
the kernel's claim transfers the registration pin (a *handle* ref) before
`burrow_share_into` bumps `mapping_count` in the same `SYS_WEFT_MAP`, so a
mapping-only read frees the offset under a pending map (a cross-client alias). The
citation named `image.c`'s gate but dropped its handle half — *the* half that
excludes the in-flight mapper. Fix: return the **sum**, which the pin lifts to `>=2`
during that window. The generalizable lesson: **a lifecycle predicate ported across
actors** (the kernel cache holds a HANDLE; tapestryd holds a MAPPING) **must
re-derive which refcount half carries the safety**, not transliterate the visible
one. Round-2 caught that the sum was itself two lock-free loads (closed kernel-side
by `burrow_total_refs` reading both under `v->lock` — see [[sub-kernel-burrow]]).
Round-3 came back clean (4 P3, all prose). The reap loop is bounded (per-pass cap;
the parked list strictly shrinks; a mint under pressure loops reap+alloc while a
pass reclaims), and a crashed client's ring is reclaimed at the next mint because
Proc death drops the mapping.

The self-test line reads `warp host3d-ring venus-ctx=<id> MAPPED+ROUNDTRIP refcount=3
teardown OK`. The `refcount=3` is `burrow_total_refs` observed while the self-test has
the ring mapped: Lictor's mapping, the self-test's, and the pin the self-test's file
holds. A fourth would be a mapping that outlived its file. `teardown OK` is the retire
taking its `==1 → drop` path in Lictor, seen from here as `hostmem_park_count`
standing still. The client-claim cross-Proc reproduction
(`warp-prove ring-host3d`) is a tracked follow-on; the SUBMIT_CMD forward is
V-3b-2.

## Data structures

`Surface`: the current `Weave` (handle, VA, size, optional share id),
its resource id, `w`/`h`/`slot_stride`, an optional `old_weave` for the
draining generation, `owner_conn` + `gen`, a bounded event queue, and
the state (`Minted` → `Woven` → `Live`).

Bounds — F9: 8 surfaces globally, **4 per connection**, dimensions ≤ the
display (the weave is tapestryd's own DMA allocation, so the client's
page budget does not bound it), 8 connections, 32 fids, a 128-entry
per-surface event queue, 64 rects per present.

The 8 connections are one pool over both roots (`MAX_CONNS`), of which at most
4 are warp (`MAX_WARP_CONNS`). Each login's `/dev/tapestry` mount ([[sub-newns]])
holds one until the last process with its namespace ends. A connect at a full pool is accepted and closed
at once, so the client sees EOF instead of waiting on the kernel's handshake
deadline; a warp connect at a spent warp budget waits, because that listener is
not polled. Both are said on the console in every build, each at powers of two
(the refusal with the counts; the spent budget by spell, since a client can
open and close a spell at will). The serve pass services the connections that
hung up **before** it accepts, and a connection whose handle reports the
hang-up is torn down in that pass whatever its last bytes held, so a client
that closes one connection and opens another gets the slot it just left;
accepting first refused it at a full pool. A connection stands for as long as
any fid of its session is open, a BO's `map` fd included, not only its root.
The pool is first-come with no bound per peer: one client can take every free
slot (the C-6 leg's REOPEN arm does), and the others are then refused.

`Comp` holds the surfaces, the pane `Layout`, the `Gpu`, the scanout
mode (`Off` / `Direct(n)` / `Composed`), and the mapping window (`va`, a
`VaWindow` over `[WEAVE_VA_BASE, WEAVE_VA_TOP)`: first-fit, a range returned only
after its detach succeeded).

The `tevent` record is 24 bytes, version-pinned; pointer MOVE packs
surface-**relative** coordinates, never absolute screen ones.

`WarpCtx`: owner connection, public and device context ids, the declared
capset and ring count, the fence bookkeeping, the two failure flags
(`fence_poisoned` / `stream_rejected`), the leak accounting
(`leaked_bytes` + `leaked_count`), the health probe, the `present_to`
consent, and a heap row of 1024 BO slots allocated at mint.

`WarpBo`: a kernel-minted GPU-BO DMA chunk attached as the backing of a
device-global 3D resource and shared to the client by `Tweft`. The
share is minted at each `Tweft` and **disarmed at retire before any backing is
freed** — the same ordering as the weave.

Two counters deserve care. `fence_signaled` is a **dense per-context
completion count**, deliberately not the device-global fence id: they
usually move together, which is what makes treating them as one number
space so easy and so wrong. And the fenced-write ledger
(`rx` / `minted` / `again` / `err`) exists so a client's own count of
successful writes can be reconciled against the server's at quiescence —
`rx - minted - again - err > 0` names an answered-without-dispatch path
that no single counter would reveal.

## Concurrency

Single-threaded, like its siblings. The interesting property is not a
lock but a *shape*:

**Every present is handled synchronously** — validate, transfer, flush,
reply, all inside one 9P dispatch — because `gpu.rs` submits a
two-descriptor chain and waits. So the in-flight present set is
**provably empty at every retire decision point**, and the spec's
`ServerRelease` guard (`intransfer = 0`) holds by construction rather
than by a drain.

**This is the single most important thing to know before touching this
subsystem.** A pipelined controlq — the obvious performance lift — does
not make the guard *false*; it makes it **unimplemented**, silently,
with the model still green. Any move that way must land a real drain
first.

**That lift has since happened, and the guard survived — by exclusion,
not by a drain.** Warp-2d pipelined the controlq for fence-bearing 3D
chains, which is exactly the move above. It is sound here because
**presents were left out of it**: a present still submits and waits
inside one dispatch, so the in-flight *present* set is still provably
empty at every retire decision point. The pipelined present path remains
unbuilt.

So the property to check before touching this is now narrower and
easier to break. It was once "the controlq is synchronous", which one
glance at `gpu.rs` confirmed. It is now "**presents** are synchronous",
while the file plainly contains a non-waiting submit path — and a future
edit that routes presents through the fenced lane for the obvious
throughput reason would look like using existing machinery rather than
like removing a guard. The two lanes are one type and one call away from
each other. Anything moving a present onto the fenced lane still owes
the real drain.

Deferred event reads use the ptyfs shape: park a `PendingRead`, deliver
from `poll_events` at the loop top, with four cancel sites (conn death,
clunk, `Tversion`, `Tflush`).

## Invariants enforced

[[inv-i40]] — the retire ordering above (`NoStaleMap`, `NoTornScanout`),
the reweave fence (`ReweaveOrdered`, `DisplayedBacked`), and the
completion-not-submit recycle gate (`RecycleGate`).

[[inv-i5]] and [[inv-i34]] — the gather grant confers exactly the
matched nodes' own bdfs and INTIDs; the allowance is never fabricated
per axis.

[[inv-i1]] — the F2 owner + generation gate at every surface-qid
consumer.

[[inv-i45]] — the Warp seam: a client's GPU authority is bounded by the
context it minted, and no device state or guest backing is freed while
the device may still be using it. Enforced by the slot poisoning, the
leak posture, the `(slot, gen)` consent pin, and the deferred retire —
all described above. **The wikilink dangles on purpose**: I-45 is named
by the audit-trigger row, by `GPU-DESIGN.md`, and by the source itself,
and it is absent from `ARCHITECTURE.md` §28. See Caveats.

The Warp seam's health signal has **two independent failure axes** and
reading one through the other has already caused a defect:

- **`fence_poisoned`** — a chain of this context never retired. Says
  nothing about whether commands *ran*.
- **`stream_rejected`** — the host renderer latched this context's
  command stream off. Submissions are still accepted and their fences
  still retire *normally*; simply nothing executes. Sticky, mirroring
  `glGetGraphicsResetStatus` and `VK_ERROR_DEVICE_LOST` — the remedy is
  recreate, never retry.

A context can be perfectly healthy on the fence axis while executing
nothing at all, which is why a fence-based liveness check cannot detect
it. The detector is a health probe: two 1×1 resources the client can
never name, one holding a fixed value and one the target of a copy.
They are kept **out of** the per-context BO array deliberately — every
client-facing resolve walks that array, so membership would be exactly
the reachability that lets a client forge a healthy verdict, or
manufacture a rejection against a context that is fine.

The probe is rate-limited to **one per context per compositor tick**.
It costs three synchronous device round trips on the dispatch thread and
a client triggers it, so an ungated version is a fresh denial-of-service
lever against the console — the fenced lane has admission control for
precisely this reason and the synchronous slot bypasses all of it. One
per tick is the cadence the design intends anyway, so the bound costs
the intended use nothing and caps the whole machine at 8 probes a frame
regardless of what clients do.

**The untrusted edge** is `present`, and it validates the version word,
`rect_count ≤ 64`, the **exact** payload length for the declared count,
the slot index, and **every rect before any pixel work**, in `u64`
arithmetic so `x + w > surface_w` cannot wrap. Validate-all-then-act is
the same discipline as ptyfs's ctl grammar, for the same reason.

**The global-ctl authority gate is default-deny**: `is_ungated_ctl` is a
denylist of exactly `release` (its F2 arm already limits it to the
caller's own surfaces), so every *future* global verb is gated by
construction. An allowlist would silently ungate a verb added without
touching the gate line. That inversion is the design and must survive
any edit.

**The determinism verbs have a gate of their own** (operator vote 136,
#880; TAPESTRY.md 18.6). `test-mode on`, `test-mode off`, `tick` and
`probe-screen` (`is_determinism_ctl`) admit a conn only if
`peer_may_drive_determinism` holds: the live peer is the console
renderer, or its session owns the console (`SRV_PEER_FLAG_CONSOLE_OWNER`)
and its principal is a user principal. `test-mode on` stalls every
surface's FRAME clock; `probe-screen` reads a texel of the composed
screen (a GPU readback on a 3D screen) and says it on tapestryd's
console, up to 64 per tick, returning nothing to the caller. So the
person at the keyboard is the narrowest party that still includes the
in-guest battery. Who that is depends on the image: on the shell (`ut`)
image login makes the user's shell the console owner, and the battery
runs from it; on the Halcyon session image no session owns the console
during a graphical session (login grants ownership only to `ut`), so
there only the renderer is admitted. The flag is keyed on the session,
which is why the principal half exists: it refuses a SYSTEM or `none`
process inside the console session. No user-reachable path puts one
there today (spawning as `none` needs CAP_SET_IDENTITY, and spawn
cannot stamp SYSTEM at all), so that half is reviewed, not witnessed:
no runtime leg or mutant constructs it. The peer is read fresh per
write, like `peer_is_renderer`, and the check runs before any verb arm,
so a refused caller sees E_PERM in every build and the stripped build's
E_OPNOTSUPP reaches only admitted callers. That does not hide the build
shape, and is not meant to: the ctl read prints `test-mode on|off` only
when the feature is compiled in, and `release` -- the only ungated
write verb besides the reads, matched as the whole word or `release
<surface>` (`is_release_ctl`), never as a prefix -- answers E_OPNOTSUPP
in a stripped build. Every refusal counts (`Comp.determinism_refusals`,
the whole boot), and tapestryd says one only when that count reaches a
power of two -- `tapestryd: determinism verb refused: conn N (principal
P) is neither the console renderer nor the console owner (K refused so
far)` -- the rule its connect-refused path already follows. So a client
that reconnects in a loop adds a line per doubling, never a flood, and
cannot silence the log either: the next power of two always speaks, with
the total. The witness is tapestry-battery's `--not-console-owner` child
in `ls-gfx-panes`: the probe is admitted and `released` meets the
renderer gate (E_PERM: only `release` and `release <surface>` are
ungated), then the child calls `setsid`; the same conn's probe,
`test-mode on` and `tick` are refused while the ctl read stays at
`test-mode off`, and `tick` on five fresh conns is refused too. Those
are the boot's first eight refusals, so the scenario requires the lines
to carry exactly 1, 2, 4 and 8.

**Determinism mode ends with the conn that turned it on.**
`test-mode on` records its conn in `Comp.test_mode_conn`; when that conn
retires, `retire_conn` runs `test_mode_end` (every hold released, the
clock running again, the owner cleared) and says `tapestryd: test-mode
off: conn N that turned it on closed`. Before this, a battery that died
with the mode on left every surface frozen until an admitted conn said
`test-mode off` -- and on the Halcyon image only the renderer is
admitted, and it never does. A later `test-mode on` from another
admitted conn moves the ownership to it, so it is the conn that LAST
turned it on whose close ends it. The line is said during that conn's
teardown, so it can interleave with a prompt login prints at the same
moment; it appears only when a conn dies with the mode on, where it is
the diagnostic. The witness is the battery's test-mode owner leg: a
second conn turns the mode on and closes, and the ctl read must say
`test-mode off` within 3 s.

A build with the `test-mode` feature says `tapestryd: test levers
compiled in` just after `serving`. build.sh's `TEST_LEVERS` verdict keys
on that text in the binary, both as built and as staged into the ramfs:
present in every image but production, absent from the production
build, which compiles the feature out ([[sub-substrate-build]]).

## Error paths

Any `gpu` submit failure latches `dead` — fail fast, never the
zeroed-response cascade (below). Present errors surface as `EIO`;
resize-ack "not now" verdicts as `EAGAIN` (stale serial, also when no offer
stands any more, or a prior
reweave still draining), which the client answers by draining events or
presenting a frame and re-acking.

`alloc_weave` rolls back fully on every failure path — the DMA close,
the unmap, and the resource unref each unwind what preceded them.

**The never-drop set (R2-F4).** `FRAME` coalesces globally — at most one
queued per surface, its tick refreshed in place (a back-of-queue-only
check let interleaved KEY/FRAME streams accumulate, the G-3 F3 fix).
Relative pointer motion coalesces by **summation**, not replacement,
because replacing deltas loses motion. Steps of the wheel sum too, while the
modifiers are the same (`pointer::add_steps`), into the last unread ones that
only droppable events follow -- a hand turns the wheel and shifts the mouse at
once, and steps between moves would each stay an event of their own -- on
every surface: a touchpad sends 60 to 120 a second, and as events of their own
128 of them over a client that was not reading wedged its surface; for a tile of
halcyond that ends the session. `CONFIGURE` coalesces wholesale —
only the latest serial matters. On overflow with a non-droppable event
pending, `pointer::room` says which entry goes: a MOVE that a newer one
follows before any button or wheel step, else the oldest FRAME or REL, else
the oldest MOVE that only the wheel acts at. A MOVE that a button acts at
stays, and so does the newest one: a press was delivered without its place
when its own MOVE was the oldest entry (S29-437). Holding the wheel's MOVEs
back too would let motion halve the wheel steps a slow client survives
(S29-450). A droppable event that finds no room is itself dropped. If nothing may go
for a control event the client is dead or stalled and the surface **wedges**
(force-retire and close). It never blocks and never drops a control
event for a live client.

## Performance

Direct scanout is the zero-copy fullscreen path: the client's own
resource is scanned out and a present is transfer + flush on it.
Composed mode blits the damage into tapestryd's screen buffer at the
pane's content rect, which copies — so the screen resource references no
client weave, which is exactly what makes the post-fence retire safe.
Triple buffering keeps the client a frame ahead. Damage is per-rect;
`rect_count == 0` means full-surface.

The synchronous command engine is the cost side of the quiesce
construction: one IRQ wait per GPU command.

## Prosecution

- The **retire order** is the invariant: unshare before any backing
  free, resource before backing, scanout off before the resource dies. A
  reordering reopens `NoStaleMap` or `NoTornScanout`.
- **Every** surface-qid consumer must carry the owner + generation gate
  — walk, readdir, open, read, write, `Tweft`. A missed gate is a
  cross-client screen scrape.
- Present validation stays validate-all-before-any-pixel-work, in `u64`.
- The gather grant: every conferred bdf and INTID must be some *matched*
  node's own.
- The global-ctl gate stays a **denylist**.
- **The completion authority is the used ring, never the ISR bit**
  (#31). VIRTIO orders the device's `used.idx` write before its
  notification, but a wake proves only that *some* notification-ish
  event arrived: irqfwd collapses INTx edges, and a level re-fire or
  config event can latch a stale pending event — routine under a live
  display backend. The pre-fix shape (break on the first `ISR_QUEUE`
  wake, read `used.idx` once, fail if behind) turned that benign timing
  into a *permanent* engine desync: `seq` diverged from the device's
  avail consumption, and every later command re-published a consumed
  avail index and read its own zeroed response buffer as `resp_type =
  0`. The wait must never break on the ISR alone; the dead latch must
  stay one-way.

## Seams

- **`h_walk` accepts `P9_NOFID` as a newfid and silently rebinds a
  newfid that is already in use.** Its two siblings reject both — netd
  because they *are* its `net-4d` F2 fix, ptyfs by inheritance. Bounded
  and self-inflicted here (tapestryd's fids carry no refcount, so a
  clobbered binding leaks nothing), but it is the guard that carries
  ptyfs's `HupAtMostOnce` argument. Task #47.
- **The weave-mapping VA window reuses what is freed (CLOSED 2026-09-16).** It
  was a bump allocator ("a free list is a v1.x seam"). The I-8 review's F1 showed
  a divider drag walks it into the exec stack, and the bump was never the real
  bound: no detach below 4 GiB ever succeeded. See "Every detach below 4 GiB was
  refused" below.
- A session peer can close or steal focus from another client's pane.
  The v1.0 trust boundary is the per-territory `/srv`: `/srv/tapestry`
  lives in the driver's territory and only the trusted boot chain
  connects. A per-client ACL is the Halcyon-era seam.
- A tapestryd crash resets its virtio devices — scanout blanks until a
  restart re-inits ([[haz-driver-panic-dos]]).
- **The placement-claim mint is owner-gated (H-4b-2, CLOSED).** H-4b-1 minted
  on emptiness alone (an interim "any peer" rule); H-4b-2 narrowed it to the
  leaf's OWNER -- Renderer anywhere / a session iff `owner_principal == p` /
  a Client never -- per HALCYON.md 13.7's "a session-owned empty leaf's
  claim". The placement-DoS residue this bullet warned of is closed: a
  foreign same-display peer can no longer re-mint under the restore tool's
  tokens (it does not own the leaf). See "The Session actor" note below.

## The look goes with the session (2026-12-30)

`Comp.bundle` is what the display is carved and painted by, and `own_bundle` what it
has with no session at it: `system_theme()`'s at the start, then whatever the console's
renderer pushes. `apply_theme` takes a push from either. The renderer's is the display's
own, and is put on at once unless a session's is in force (`look_is_a_sessions`); in a
restart of the compositor the two come in no order. `look_back` puts `own_bundle` in force
again where the seat changes hands, as `keymap_back` does with the keys: in
`session_departed` (`session off`, `retire_conn`) and at a takeover. Both ways go through
`wear`, which owes the redraw fan and retires a bar or a rail that no longer fits; the
reconcile after it is the caller's. The scale stays: it is the seat's
(docs/HALCYON-SCALE.md 4). So does the word on motion, which each session says anew.

Two things were wrong when the bars of a departed session stood around the login's page,
and each has its cure. Under Instrument `pane::workspace` leaves the rows of both rails out
with nothing on them, so with the session's profile the console's leaf never covered the
display and `fills` was false for good: the bundle goes back. And `calc_geom_sig` reads
leaves only, so a rail that retires under Instrument moved nothing and its pixels stayed:
`retire` moves the signature itself, and the pass paints the strip. The second holds in a
living session too, whose rail went and has no memory to come back.

The console gets its last size only after that, and login reads `/dev/winsize` once for a
page. Nothing orders the two. A login that is first draws its page for the smaller screen,
a row or two too high, until the next page; ls-people measures the time between them.

Witnesses: ls-people (the picture after a logout, and the page's place), the logout of
ls-halcyon-session-instrument (the console's own scanout), ls-gfx-card-lost (the strip of
the lost disks at row 0 after a logout), and the battery's leg in ls-gfx-panes: a session
that is taken over and one that says `session off`, each after the push of an Instrument
bundle.

## Caveats

- **The system tier is read from a root that never has it (2026-09-21, OPEN).**
  `system_theme()` (`main.rs`) reads `/lib/halcyon/profile` and
  `/lib/halcyon/theme.toml` once at startup, and every boot says `profile
  built-in (no /lib/halcyon/profile)` -- on images whose pool carries both.
  `joey` spawns warden (and so this process) BEFORE it pivots to the Stratum
  pool (`usr/joey/joey.c`, the warden spawn well above `t_pivot_root`); a
  territory is cloned at spawn, so this process's root is the ramfs for life
  and the path exists only in the pool. The compositor agrees with the image
  only because every halcyond resolves the bundle itself and PUSHES it before
  it mints chrome (`theme applied (renderer push)` / `(session push)`), and the
  default pre-login console (aurora) draws no compositor chrome -- so the
  legacy built-in is in force only while no session has the display. Cures, undecided:
  bake both files into the ramfs too; re-read on the first renderer connect;
  or delete the tier and name the push as the only channel (then HALCYON-THEME
  3.4 changes with it). A gate must never read this boot line as "the profile
  in force". Whoever makes the tier readable has to say first what a console
  that draws no rails gets: with the system's Instrument profile in force it
  would stand between two empty strips from the boot on.
- **`h_version` replies `9P2000.L` to any proposal** and sets
  `version_done` unconditionally, where ptyfs replies `unknown` for an
  unsupported version. Inert — the only client proposes `9P2000.L` —
  and the same shape as the `h_walk` seam above: a template guard that
  did not come across.
- `parse_dec` accepts leading zeros, so `surface/007` and `surface/7`
  name the same surface; readdir emits only the canonical form. (ptyfs's
  twin rejects leading zeros for exactly this reason.)
- A pane qid carries only the low 24 bits of the pane id while the
  `layout` file parses the full `u32`. They agree for the first 2^24
  allocations; past that the paths diverge into a miss, never a
  cross-pane alias. Bits 8..40 are free below the pane flag, so widening
  is cheap if it ever matters.
- The hold flag (deferred device-visible push, for deterministic tests)
  is stripped to `E_OPNOTSUPP` in production builds. Pixel work still
  happens in-dispatch even when held, so tearing-freedom is unaffected
  by which build is running.
- **[[inv-i45]] names three axes and only one is enforced.** The
  guest-exposure half is what this dossier describes; the host half is
  *reserved, not enforced* — virglrenderer does the bounding and is
  documented trusted — and the v3d half is unbuilt. Cite the axis, not
  the bare number. (Until main's `5da054e4` there was no §28 row at all
  and the only definition was headed "(proposed)" while calling the same
  bound enforced 360 lines earlier, which is how the ambiguity arose;
  `tools/check-invariants.py` now fails the build if that registry drifts
  again.)
- **The fenced lane's test hold is in every image but production.** The
  crate's default features include `test-mode`; only the production
  build (`TEST_LEVERS=n`, vote 136) passes `--no-default-features`. In
  the images that keep it, `/srv/warp`'s `ctl` is mode 0666, so the verb
  that stalls a context's fence completions is reachable by any client.
  The design answer there was not to gate the caller but to make the
  power proportionate: a client may hold only **its own** context's
  fences, which it could already achieve by simply not reading them. An
  earlier revision held globally, which was an unprivileged box-wide
  denial of service. Until vote 136 no build stripped the feature, so
  this hold shipped in production too.
- The abandonment bound is 30 s of wall clock, which means a genuinely
  hung host renderer strands a context's backings for that long before
  anything is reclaimed, and leaks them permanently if the device never
  retires. That is an accepted risk recorded in `GPU-DESIGN.md` §9.2,
  not an oversight — the alternative is declaring a slow device dead,
  and the console is what dies with it.

## Provenance

The Tapestry G-arc: the kernel weave share (G-2), the compositor and the
orphaned-weave reaper (G-3), the console renderer role (G-4), the pane
tree + resize generations + the interaction layer (G-6), and the display
config surface (cfg-3). Swept into the vault by
[[chg-2026-08-02-server-sweeps]], which mints [[inv-i40]] and
[[spec-tapestry-present]].

## Tests

In-guest: the per-boot pattern gate drives the full path with a liveness
double-dump; `ls-gfx` drives QMP-typed input through the whole loop
asserted on the serial tee; `ls-gfx-live` covers the VNC live-display
leg; `ls-gfx-panes` (33 legs) covers the G-6 pane tree and,
since H-4b-1, the placement claim (one leaf minted twice, focus moved off
it: the stale token falls back to focus placement and never steers into
the leaf, the live token lands in it, `claim=nothex` is E_INVAL raw).
Since H-4b-2 the battery is a `Session(michael)` actor, so the whole 33/33
run also proves the Session path REGRESSION-safe (the claim leg still
mints -- the battery owns the leaf it split -- and the pane-tree negative
still refuses `michael -> SYSTEM` with E_PERM); the POSITIVE cross-process
mutual-authority witness is owed at H-4b-3's restore tool;
`ls-gfx-mode` covers the display-mode verb and its authority gate. The
`test-mode` cargo feature strips the determinism surface to `E_OPNOTSUPP`
for production, and both variants compile. One test lever rides the kernel
command line instead of the ctl, because it is global and permanent:
`thylacine.test-latch-dead` makes tapestryd, once it serves, arm the broker
to stall the GPU engine when a 97x89 surface retires; the global ctl
says `test-latch-dead armed` only once the broker has accepted it, and
`tools/interactive/ls-gpu-dead.exp` asks that state, then watches the compositor survive a
dead engine -- the retirement refused, the ctl still answered
([[sub-lictor]]). The word is not tapestryd's to vouch for: the broker reads
the command line itself and refuses an arming whose word it does not find, and
tapestryd names the word by the broker's constant and matches it with the broker's
own function (`lictor::gpu_api::TEST_LEVERS_WORD`, `bootarg_declared`). The two
still read the file separately (tapestryd in one read, the broker to its end). A
refusal marks two readings that disagree one way: tapestryd found the word and the
broker did not, and both say so. Where only the broker finds it, tapestryd never
asks, and nothing is armed or said.
The same arming lets tapestryd aim one stall at a
composition health step (below), two at bring-up, and three at binds of the
display's, each a connection-bound shot sent just before its step
(`ls-display-stall`, in "The display follows its host"). `thylacine.test-latch-chained` arms the
broker the same way (`Request::TestArmChained`) to make each of the next two
trusted takeovers wait on the device twice in series, and tapestryd says
`test-latch-chained armed` on the console once the broker accepts it
(`tools/interactive/ls-graphical-sak-chained.exp`). `thylacine.test-latch-restore`
arms `Request::TestArmRestore`, which has the next trusted episode's restore refuse
its rebind of this compositor's frame, and tapestryd says `test-latch-restore armed`
(`tools/interactive/ls-graphical-sak-blank.exp`). `thylacine.test-gpu-sever` arms
nothing in the broker: at the create of a 61x53 surface tapestryd has the proxy
lose its transport (`Client::test_sever`, which keeps the descriptor open, so the
broker sees no hang-up and sends no news) and make one call over it, so the
client latches through its own transport-error path. tapestryd says
`test-gpu-sever armed`, and its global ctl lists the lever until it fires
(`tools/interactive/ls-gpu-sever.exp`, and `ls-gpu-set-aside.exp`, which needs two
deaths of one boot: the loop's exit line, with no seat or news
failure before it, then the ctl no longer answering). `thylacine.test-bringup-death`
arms nothing in the broker: tapestryd ends just before READY for as long as the broker
offers the Venus capset, so warden restarts the pair, and the restarted Lictor offers none
(`tools/warp/warp-pair-restart.exp`). `thylacine.test-episode-death`
arms nothing in the broker either: at the first reading of the boot's first seat
generation as exclusive, tapestryd waits 1.5 s and panics. It says
nothing, before or as it dies (`last_words::withhold`, called first thing in `rs_main`): an episode freezes the console for every process but
the attached one, so a line would hold the dying compositor until the episode ended
(`tools/interactive/ls-graphical-sak-client-death.exp`). The battery and its expect
scenario (`usr/tapestry-battery/src`, `tools/interactive/ls-gfx-panes.exp`)
are UNOWNED -- their reference lives in `docs/reference/139-tapestryd.md`
(the gate paragraph); the coverage sweep is
[[seam-tapestry-battery-unowned]].

The V-3a coherent ring is proven on the GL host by `warp-prove ring`
(`tools/warp-host.sh ring`), virgl-only — a 2D device SKIPs `ctx/new`, so
`make test` proves only non-regression. Its legs: the round-trip (map +
doorbell + feedback + fence); the F2 rejections (zero / unaligned /
over-max / `ridx>=64` / duplicate index); the [[inv-i45]] ownership gate
(a second conn's LIVE ring, one variable away from the negative — a
regression that ignored `owner_conn` is caught); the [[inv-i9]] re-scan
discrimination (delivered by default / lost under the `ring-noscan` buggy
lever / recovered when re-enabled); and the round-2 F1 drain-cap bound (a
512 KiB ring, `ring-inject 1 5000` past the 4096 cap, one kick bounded
then all drained across re-kicks with no work lost). `usr/warp-prove/src`
is UNOWNED — its reference lives in `docs/reference/149-warp.md`; the
coverage sweep is [[seam-warp-prove-unowned]].

## Referenced by

[[spec-tapestry-present]] · [[inv-i40]] · [[sub-ptyfs]] ·
[[sub-kernel-weft]] · [[moc-userspace]].

## The create-time door has NO lower bound on a client-declared backing (2026-08-18)

Deliberate, and it was briefly otherwise. The C-6b audit close added a brace to
`wbo_create` refusing a `B8G8R8A8_UNORM` declaration whose backing could not
hold its base level. The follow-up round removed it: its premise is
contradicted by this project's own Mesa winsys, in a comment at the line that
picks the size (`usr/ports/mesa/patches/0006-*.patch:1511`) --

> The seam refuses unaligned or zero backings; the driver's staging-path
> textures legitimately ask for size 1.

Mesa declares one byte on two paths that keep the true width/height (staging,
`alloc_size = 1`; MSAA, `total_size = 0`) and the winsys rounds it to a page.
So "512x512 declared, 4096 offered" is byte-for-byte BOTH the read-overrun
attack shape and an ordinary staged or multisampled texture. **The declaration
carries no information that separates them** -- only the reader can, by whether
it is about to read the backing.

The lower bound therefore lives at the READ gate, `gl_adoption`: exact
(`b.size >= b.w * b.h * 4`, and adoption already pins `b.w == s.w && b.h ==
s.h`, so it is the reader's geometry), re-evaluated at retire through
`same_adoption`, and on the only path that reads a BO backing with foreign
geometry. A host-only resource never adopts, so it never reaches the read.

**Do not re-add a create-time floor.** The failure it caused was invisible to
every gate: the staging arm depended on a virglrenderer capset bit nothing in
this tree measures, and the MSAA arm refused every multisampled BGRA target
above 32x32 outright. A gate proves what the system DOES; an over-refusal
shows up only as something a client can no longer do.

## The trial context: where a buffer is first named (`on_trial`)

The device answers every resource create with OK, including one the renderer refused and
one it found no memory for, so a buffer that was built may name no resource, or one
without storage. A command that names such a buffer ends the context it runs in. In the
compositor's own context that is every client's GPU composition, for the compositor's
life. So a surface's slot and a consented buffer are first named in `TRIAL_CTX`: linked
there, copied from into the texture sentinel, and unlinked. A new screen makes its round
trip there. `COMPOSITOR_CTX` links each only when the pixels came back. A look that failed
ends the trial context at most. `trial_ready` destroys that context, makes it again and
has it copy the compositor's own mark, because the device's OK does not say that a context
was made; then `on_trial` asks the resource once more, and only a second failure is a
refusal. A buffer refused so is passed over from then on (`WarpBo.comp_refused`), because
a `create3d` is once per buffer.

The link in `COMPOSITOR_CTX` is not witnessed itself; the device's OK stands for it, and
the health verify catches a context that ended. The shape rule (`WarpBo.composable`)
stays, because it is about what the blit was measured for and not about what exists. The
census counts refusals as `trials-refused`, and the readback leg's SHAPE arm builds four
buffers the renderer refuses, has each meet the trial, consents to one again, and then
imports a sound one.
GPU-DESIGN 4.5.10b.

## `import_skip_said` -- the one-shot half of the import rate limit

`comp_import_bo`'s `!composable` arm carries BOTH a per-tick rate limit
(`WarpCtx.import_tick`) and a per-ctx one-shot latch (`import_skip_said`),
because the tick limit alone still permits `clock_hz` 60 x `MAX_WARP_CTXS` 8 =
~480 synchronous console lines a second from ordinary unprivileged clients --
the same magnitude, in the same file, that `verify_diag_arms` exists to answer.
`comp_attach_refused` carries the rate; the latch carries the report.

## The device feature offer is reported, not discarded (2026-08-18, Warp-6 V-0)

`Gpu::init` reads both feature dwords during negotiation, uses **one bit** of
the low one (`VIRTIO_GPU_F_VIRGL`), and discarded the rest. The value was in a
register and then gone.

That mattered the moment Warp-6 opened. "Does this host offer
`VIRTIO_GPU_F_CONTEXT_INIT`?" is the question that decides whether a **Venus
context is reachable at all**, and it had no answer short of writing a new
build.

It is now one line per boot:

```
tapestryd: gpu features lo=0x3000001b (virgl=1 edid=1 uuid=0 blob=1 ctxinit=1) hi=0x00000101
```

Measured, and **identical on thyla-pi (KVM/V3D) and thyla-gl (TCG/lavapipe)**:

| device | `lo` | virgl | edid | uuid | blob | ctxinit |
|---|---|---|---|---|---|---|
| `virtio-gpu-pci` (default 2D dev device) | `0x30000002` | 0 | 1 | 0 | 0 | 0 |
| `virtio-gpu-gl-pci` | `0x30000013` | 1 | 1 | 0 | 0 | **1** |
| `+venus=on,blob=on,hostmem=256M` | `0x3000001b` | 1 | 1 | 0 | **1** | **1** |

`0x30000000` is `VIRTIO_RING_F_INDIRECT_DESC` + `VIRTIO_RING_F_EVENT_IDX`;
`hi=0x00000101` is `VIRTIO_F_VERSION_1` + `VIRTIO_F_RING_RESET`.

**The trap this closes.** `ctx_create` writes `context_init = 0` under the
comment *"F_CONTEXT_INIT not negotiated"*, and the device honours that field
**only** when the feature is negotiated -- which this driver never offers back.
So selecting a capset by writing it into `context_init` today would write into
an **ignored** field, collect `RESP_OK_NODATA`, produce an implicitly-virgl
context, and report success. Any future capset-selection work is a
**feature-bit** change first; the field-only version is a false pass.

**The constraint it exposes.** `VIRTIO_GPU_F_RESOURCE_BLOB` appears only with
`blob=on`, and the default dev device offers neither it nor virgl, so blob work
cannot be exercised on the local dev loop at all -- the same shape as #166's
inert-hostmem-under-HVF constraint.

The line is emitted before the `virgl` gate, so it reports on **every** boot
including 2D ones, and it prints before any hang in later init -- which is what
made it useful on a host where tapestryd later gave up.

## The placement claim -- one-shot, minted on read, spent by create (2026-09-02, H-4b-1)

HALCYON.md 13.7 makes PLACEMENT a capability: `host()` auto-splits the
FOCUSED leaf, so a layout restore -- which must land each spawned child in
the leaf the saved tree names -- cannot be built on the focus path. H-4b-1
lands that primitive alone; the authority model is untouched (the Session
actor is H-4b-2, the restore tool H-4b-3).

**The token lives on the pane, not the surface.** `Pane.claim_token:
Option<u128>` (`pane.rs`) is set only on an EMPTY leaf and cleared the
instant the leaf is hosted (`host`, `host_into`) or freed (`close`: the root
collapses to `None`, every other pane is dropped), so a claim can never
steer a surface into a leaf that already holds one -- the occupancy rule is
structural, not a branch that could be skipped.

**Mint = the offset-0 read of `pane/<id>/claim`** (`PFK_CLAIM`, the ninth
pane file; handled in `h_read` BEFORE the immutable `pane_read`, because
minting mutates). 16 CSPRNG bytes (`libthyla_rs::rand::fill_bytes`) become a
`u128`, `Layout::mint_claim` stores it (refusing a non-empty leaf itself),
and the read returns `{:032x}\n`. The text is pinned to the fid by
`read_text_snapped`, so a client reading to EOF spends ONE mint; a seeked
first read mints nothing and reads EOF; a later offset serves the pin
whatever the leaf holds by then (the emptiness gate applies at mint only).
A container is E_NOENT (no tile), an occupied leaf E_PERM (its placement is
taken), a CSPRNG failure E_IO. **Last mint wins**: a second read re-tokens
the leaf and the first token is stale.

**Spend = `create W H claim=<32 hex>`** (the surface ctl's create arm).
Syntax first: exactly 32 hex digits, and `claim=` beside any role but
content is E_INVAL for every peer -- judged BEFORE the renderer gate; past
the gate the typed `Host` enum (`Content { claim, takes_focus } | Chrome { bind } | Menu
| Status`, which replaced the three loose create parameters) cannot carry a
claim on a never-hosted class. At the host step, after the weave allocation
(a failed alloc spends nothing), `Layout::consume_claim` finds the EMPTY
leaf whose live token matches, clears it (one-shot), and `host_into` hosts
there -- never splitting, never moving focus (the restore tool arranges the
whole skeleton, then sets focus once). **A token naming no live empty leaf
-- stale, spent, or never minted -- FALLS BACK to `host()`**, the focus
placement, exactly as 13.7 says: the child passes an opaque cookie and must
never fail to create because its placement hint went stale under it. The
fallback is `say!`-ed, so a restore whose claims all miss shows in the log
instead of silently landing on focus. (An earlier draft failed loud with
E_INVAL; that contradicted 13.7 and would have made a ported program die on
a stale hint -- corrected before landing.)

**Who may mint, at this stage: any peer.** The mint gates on emptiness alone
-- today's empty-leaf rule (an all-empty subtree is anyone's; anyone may
`close` an empty), and a claim is strictly weaker than the close every peer
already holds over the same leaf: it can never take a tile that holds a
surface. The scripture's tightening -- the leaf must be SESSION-OWNED --
lands with `owner_principal` recorded at split (H-4b-2), when the mint
narrows to the reader's own empties. Until then the residue is a placement
DoS by a same-display peer (re-minting under the tool's tokens, or closing
its empties -- the latter possible today already), never an authority
breach.

**Witness**: the battery's placement-claim leg (ls-gfx-panes) -- one leaf
minted twice, focus moved off it, the stale token falls back (its surface
lands, never in that leaf, which stays `surface none`), the live token lands
in it; `claim=nothex` is E_INVAL raw. libtapestry gained
`Surface::open_claim[_on]` (`Mint::Claim(u128)` -> ` claim={:032x}`).

## The Session actor -- session-wide mutual pane authority (2026-09-02, H-4b-2)

The authority KEY changed. Before H-4b-2 every non-renderer peer was one
`Client(stripes)` actor, keyed on the kernel per-PROCESS tag, so two
processes of ONE user were mutually walled. That makes layout RESTORE
impossible: the restore tool and the programs it spawns are different
processes of the same user, and the tool arranges tiles the spawned programs
then occupy. H-4b-2 adds a third identity `Actor::Session(u32)` keyed on the
kernel's durable per-Proc PRINCIPAL.

**The 3-way `actor()`** (per authority write): `peer_is_renderer` ->
`Renderer` (the environment, acts anywhere); else `peer_principal` in
{SYSTEM, NONE, INVALID} -> `Client(peer_stripes)` (system daemons, the
unauthenticated, and unknown peers stay per-PROCESS, mutually walled --
deliberate: the boot chain must not collapse into one session); else
`Session(peer_principal)`. So only a real user principal earns the ratified
same-principal mutual authority (a program running as you may
close/refocus/rename/claim your OTHER tiles) -- strictly weaker than the
same-owner process kill I-26 already grants; the console (SYSTEM) and other
users (another principal) stay protected. `Conn.peer_principal` is cached ONCE
at `Conn::new`, unlike renderer-status (which `peer_is_renderer` re-reads per
write because the SAK can revoke it): a running Proc's principal is immutable.

**Ownership carries the principal.** `Surface.owner_principal` is set at mint
from the minting conn. An EMPTY leaf carries `Pane.owner_principal` too,
stamped at SPLIT from the splitting actor via `actor_owner_principal`
(Renderer and Client -> 0 = the environment, unclaimable by any user session
and untouched by the reap; Session(p) -> p). BOTH empty children of a split
are stamped, not just the new one (Fix A, `f6e306ae`): 13.7's plural "empty
leaves record an owner_principal at split", and the layout-restore precondition
-- a session building a whole tree from the environment root (owner 0) must own
EVERY leaf it builds, or it could claim only one child of each split. Bounded to
empty leaves (an occupied original keeps its surface's ownership -- the field is
inert there); an empty leaf is already anyone's to mutate (13.6), so
re-stamping one confers nothing beyond the close every peer already holds, and
it never touches a leaf hosting a surface. The three authority checks gained
`Session(p)` arms keyed on `owner_principal` (`actor_owns_subtree`: every
hosted surface == p, vacuous-true on an all-empty subtree, same as Client;
`actor_hosts`: the leaf's surface == p). `actor_names` now also lets a session
NAME an EMPTY leaf it owns -- the restore tool tags a leaf at claim time,
before its spawned child hosts a surface (acme's tag-before-`win`); an empty
leaf hosts no surface so `actor_hosts` is false, and an empty leaf's owner is
its recorded `owner_principal`, not a hosted surface.

**The claim mint is now owner-gated** (this closes the H-4b-1 seam). The
offset-0 read of `pane/<id>/claim` mints only on a leaf the reader OWNS:
Renderer anywhere / `Session(p)` iff `pane_owner_principal == p` / a Client
never (owns no empty leaf). E_PERM otherwise -- the same code as an occupied
leaf, both "this placement is not available to you". A claim stays strictly
weaker than the close every peer holds: it can never take a tile that holds a
surface.

### The creator reservation -- H-4d closes the claim race (2026-09-05, H-4d-1)

Owner-gating the claim still left a SAME-principal race: under a session the
compositor is the user's rio and fills every empty leaf it owns, while the
restore tool -- the *same* principal -- is mid-build splitting a skeleton. Last
mint wins, and no mark made AFTER the split (a tag, a claim) can close it,
because the compositor's reconcile runs per `TEV_LAYOUT`, per split. H-4d-1 marks
the leaf AT the split: `Pane.creator_conn`, stamped on BOTH empties by a ctl
split (a chord split stamps none), released at that conn's `retire_conn`. The
claim mint then answers **E_AGAIN** -- not E_PERM -- to any OTHER conn of the
same principal while the creator lives ("the leaf IS its principal's, just not
yet"); the Renderer (the environment) is never held off. **The claim-LESS create
respects the reservation too, keyed on the PROCESS** ([[chg-2026-09-06-harc-audit-close-r1]]
A-F3): `Pane.creator_peer` sits beside `creator_conn`, and `host_for(n, conn,
peer)` treats a focused empty leaf another live process reserved as occupied, so
`host()`'s focused-leaf fallback cannot take a restore tool's tagged leaf out
from under it. Keyed on the peer, not the conn, a program that splits on one conn
and hosts on another (the battery's control conn + its per-surface conns) still
fills its own leaf; the first ls-gfx-panes run caught the conn-keyed version in
the tabbed leg. The release fans ONE
`TEV_LAYOUT` to the declared session so the retry is prompt (no geometry change
at a release). rio's rule: a window a program creates is that program's, not the
menu's -- so a restore tool's skeleton is never filled by its own session
compositor mid-build. The paired decision -- a session's tagged empty leaf
becomes a terminal tile whose tag IS its command line (`kaua-term cols rows
<argv>`), the compositor being the user's rio since KT-1 -- lives on the halcyon
side (docs/reference/150/151); the tapestryd half is the reservation + the menu
authority checks' `Session(p)` arms admitting the declared session.

**The reap.** `reap_session_empties(principal)` closes a departed session's
empty scaffolding when the principal's last live conn that has acted is gone:
one that has created a surface or landed a layout or pane write (`Conn.acted`,
asked through `holds_layout_of`). A login's `/dev/tapestry` mount is a conn of its
user until logout and usually only reads, so counting it would put the reap off
until then (vote M104). A program that has connected but created nothing does not
count either: if the restore tool gives up on it and exits, its leaf closes, its
claim goes unmatched and its surface takes the focus placement, as one that
connects after the tool exits always has. `retire_conn`
(at teardown) already closed the dying conn's OCCUPIED leaves (`retire` closes
each retired surface's hosting leaf), so the reap only touches leftover empty
leaves stamped with that principal -- never another principal's tiles, never
the environment's (owner 0). The root never leaves; a reaped root-leaf is
handed back to the environment. Main's TWO conn-removal sites do the last-conn
check: `conns.remove(i)` first (so `conns` holds only the survivors), then
`!conns.iter().any(|o| o.holds_layout_of(gone))` -> reap. The guard rejects
the sentinels, so a system/renderer/unknown death no-ops.

REGRESSION-SAFE by construction: a single-process user is unchanged (stripes
and principal both uniquely identify it). The NEW mutual authority is first
exercised by H-4b-3's restore tool (the real second same-principal peer),
where the positive cross-process witness lands; the batched holotype over
H-4b-1..3 is at that arc close.

## The owner file + the H-4b arc audit close (2026-09-02, H-4b-3b)

H-4b-3b landed the restore TOOL (`halcyon layout restore`, in the halcyon
crate -- not this surface) and added one tapestryd file for its SAVE side:
`pane/<id>/owner` (`PFK_OWNER`, read-only, in the RO pane-file set). It reports
the tile's kernel principal -- a hosted leaf's surface `owner_principal`, or an
empty leaf's recorded `owner_principal` (0 = the environment); a container is
E_NOENT. Ungated (a principal id is no secret; the `layout` dump is already
ungated). The save tool reads it to mark each tile it must NOT respawn (the
console = SYSTEM, another user); the tool's classifier is fail-CLOSED (owner 0
and an unreadable owner are BOTH treated as the environment's).

The batched holotype over H-4b-1..3 CLOSED here: **0 P0 / 0 P1 / 0 P2 / 2 P3,
NOT dirty** (Opus fallback -- Fable was out of credits; a finished fallback
round is closed; the prosecutor re-derived every load-bearing claim from code,
and a parallel self-audit found 0). F2 [P3] (a fail-OPEN arm in the halcyon
tool's env classifier -- owner 0 treated as respawnable) was FIXED on the
halcyon side (the pure `owner_is_env`). F1 [P3] is a tapestryd-adjacent SEAM
worth recording here: **empty-leaf `owner_principal` gates the claim MINT but
NOT the structural verbs** (`close`/`split`/`move`/`mode`) -- `actor_owns_subtree`
is vacuously true on an all-empty subtree (the ratified 13.6 "an all-empty
subtree is anyone's"), so a co-resident `Session(other)` or a `Client` can
`close` an in-flight restore's empty scaffolding before it is filled. HARMLESS
at v1.0 (one session; trusted system daemons; a hostile same-user program is
`Session(self)` which owns its own empties); no escalation, no hosted-tile
degradation, no crash. The fix (block a subtree containing a FOREIGN-owned
empty leaf) refines the ratified 13.6 rule and lands with the multi-seat seam.

## The keyboard's layout (2026-12-30; TAPESTRY.md 18.4)

`main.rs` keeps the keys' state (`Mods`, [[sub-lictor]]'s `keymap.rs`) and with it the
layout in force. Which one that is comes from `lictor::follow`, a copy of which each
owner of the keys has in its own process: the layouts of `/lib/keymap` are read out of
the boot image where they are asked for, and the Mac's has a thread that waits at
`/srv/mac`, on a machine whose command line says that there is one. The loop hears of a change by a pipe in its poll (`layouts`) and sets the
layout before it drains the keyboard, so a batch of keys goes by one layout.

`keymap <word>[ both]` in `ctl` chooses (`Comp::choose_keymap`). It is gated and budgeted as
`theme` and `scale` are: the console's renderer, or the declared session that hosts. The
compositor reads the text first and then gives Lictor the same word (`Request::Keymap`).
If either refuses, the former choice stands in both, and the writer gets `E_INVAL` for a
word that leads to no layout and `E_IO` for a Lictor that did not take it. `keymap_back`
goes back to `system` when the session that chose has the seat no longer: at `session off`, at
a takeover by another, and in `retire_conn`. A compositor that starts
says `system` first, for Lictor may still have the choice of one that is gone.

What a KEY event carries: the raw code as the keyboard sent it, the rune by the layout,
and a mask in which the right Option key is no Alt where the layout has a third level.
A chord goes by `Mods::chord`, the US key that has the letter printed on this one; which keys
were swallowed is kept by their own codes (`chord_down`), for the layout may be another when
they come up. An accent sends a KEY with the rune 0, and the letter after it has the rune of
both, if it goes to the same surface (`keys_go_to`, `Mods::at`). A swallowed chord drops it.

What is in force stands in `ctl` (`keymap_line`, made by `choice::InForce::line`), and
what may be chosen in the file `keymaps` (`follow::known`: the Mac's, then the boot
image's, read once). A change of either the layout or the Option keys' part goes to the
declared session as a LAYOUT event (`keymap_is`), and it reads `ctl` again.

Only a layout that somebody chose is said on the console (`tapestryd: keymap CZ`). One
that came by itself is not: it can come while login prints its prompt. A refusal always is.

## The `motion` verb -- a preference the compositor cannot read for itself (2026-09-16, I-8c-3a)

`Comp.motion` decides whether tapestryd's OWN transitions run
(HALCYON-INSTRUMENT 10 + 9.5 as amended). It is the fifth member of the
apply-authority gate's seat set, beside `menu`, `tag ... status`, `scale` and
`theme`, and it is there for the reason `theme` is: the preference lives in
`/env/HALCYON_MOTION`, in the USER's environment, which this process is not
entitled to read. **tapestryd reads no file of a person's** -- that is what
9.5's "the compositor following" resolves to here, and it is why the channel
is a verb rather than a second reader of the same lever.

It defaults ON, which is 9.5's own default and therefore the right posture
under the console renderer, where there is no session and so no preference to
forward.

**Not a layout verb, and so not budgeted like one.** `scale` and `theme` take
`layout_verb_budget` because they move metrics and force a carve; `motion`
moves no geometry and forces nothing. It only decides whether transitions the
frame clock already drives are allowed to run.

**The parse lives in [[sub-tapestryd]]'s lib, not in `server.rs`.** Same
reason as `track_glow`: the bin has no host witness, so a verb parsed there
could widen or narrow its vocabulary unmeasured. `pane::motion_word` accepts
exactly `1`/`on`/`0`/`off` and REFUSES everything else -- deliberately NOT
`libhalcyon::motion::admitted`'s rule, where absence and an empty word both
mean ON. That default exists because a user who has written no file has stated
nothing; reaching this verb at all means the seat HAS decided, so an
unrecognised word is a sender bug and is answered `E_INVAL`.

**The clock conjunct does not travel with the word.** `motion::admitted` folds
the user's word with a live `monotonic_ns` sample, but the session forwards
`motion::stated` -- the word alone. The two readers do not share a clock
substrate: halcyond animates against `monotonic_ns` deadlines and tapestryd
against its own `Instant`-paced frame tick, so forwarding the folded verdict
would hand the compositor one process's clock fault dressed as the other
process's user preference.

**Said on a change only.** A session re-forwarding the default at every login
would otherwise print a line per login saying nothing happened. The
DISCRIMINATING witness is therefore halcyond's side: `motion 1 forwarded`
prints only on `Ok(())`, so it reports that the gate admitted the verb and the
parse accepted it -- a missing gate conjunct says `refused E_PERM` instead.

## `split_flash` -- the flash's geometry and fade, before its wiring (2026-09-16, I-8c-4a)

`pane::split_flash(pane, amber, pct, elapsed_ms) -> Option<SplitFlash>` is the
whole of section 10's split flash that can be decided without a screen: the
kit's `.split-flash { inset: 5px; border: 1px solid var(--amber); background:
rgba(213,154,66,.04) }` faded by `animation: flash .25s ease-out forwards`. In
the lib for the reason `track_glow` and `menu_effects` are -- `server.rs` is
bin-only and has no host witness -- and landed BEFORE the wiring on the
I-8b-3a precedent, so the wiring chunk has no geometry left to get wrong.

**One rect carries both inks**, because the kit draws them on one element, and
**both fade together**, because `opacity` animates the element and not its
background. A version fading the fill while the border held is a different and
entirely plausible picture that no endpoint check would catch -- both agree at
0 ms and both are gone at 250 -- so the witness pins the RATIO the two inks
hold across the whole span.

**The fill is section 10's literal and the border is the TOKEN.** Section 10
says only the fill is a literal, so the border takes the theme's `amber`; the
sabotage that swaps in the literal trips the witness.

**The degenerate guard runs before an unsigned subtraction.** `Rect` is all
`u32`, so a pane narrower than two insets would WRAP rather than clamp; the
check is `pane.w <= inset * 2` before the subtraction, not a clamp after it.

**Not built, and recorded as a choice**: the kit's keyframe also carries
`transform: scale(.99)`. Section 10 states the fill, the border and the
duration and NOT the scale, so it is omitted deliberately rather than missed.

## What a compositor-side TRANSITION would need, surveyed (2026-09-16, ahead of I-8c-3b / I-8c-4)

Four of section 10's five transitions are the compositor's, and all four want
the same mechanism, which does not exist yet. Surveyed before opening the
chunk so the next one starts from facts rather than from section 10's
paraphrase -- which was wrong twice in one day about what it was even
describing (see `9187455e`).

**What is already here, and is more than expected.**

- `Comp::frame_tick` is a real wall-clock tick, 60 Hz by default, with
  `drag_apply()` already inside it -- the exact shape a tween advance takes.
  Test-mode freezes it and the `tick` ctl verb drives it, so a transition is
  deterministically steppable from a gate.
- `Surface.shown_slot` remembers the slot a client last presented, and
  `prefill_from_shown` already loops `visible_hosted()` blitting each one back
  into the screen buffer via `blit_composed_pixels(n, slot, x, y, pw, ph, _)`.
  That IS the restore primitive a translucent overlay needs, and it takes a
  destination rect, so it also serves an EASED destination.
- `compose_geometry` builds `ComposeOp { src, dst, clip }` from the leaf's
  `content` rect and already carries a scale arm (`place::nearest_src` /
  `scaled_clip`) for `src != dst`. Animating a leaf's composited rect is
  therefore a new USE of this, not new machinery.
- `Comp.motion` (I-8c-3a) is the gate on whether any of it runs.
- `paint_cartoon(&Cartoon, clip)` (I-8b-2) runs cartoon's executor straight
  over the screen buffer, so `Op::RectAlpha` + `Op::Rect` give the flash its
  fill and border with nothing new.

**The restore already exists as a PAIR, and that was the last unknown.** A
transient per-frame overlay needs RESTORE-then-BLEND-then-PUSH, because a
blend is not idempotent (the I-8b-3c finding). Two intermediate readings of
this were wrong and are recorded so nobody repeats them: it is NOT
`prefill_from_shown` alone (that restores only what clients presented, never
what the compositor paints itself -- the pane ground, the frame, the
separator), and the gap is NOT that `paint_instrument` takes no clip.

The answer is the structural-repaint arm inside `Comp::reconcile`, where the
geometry signature changed:

```
self.paint_chrome();      // everything the compositor paints
self.prefill_from_shown();// every visible client's last-presented slot
self.geom_sig = sig;
self.screen_flush_full();
```

That pair restores the whole screen buffer from current state, and the
CONFIGURE fan is a SEPARATE step after it -- so calling the pair alone
repaints without fanning, which is exactly the property a transition needs and
the property `comp_repaint_pending` lacks. So a flash frame is
`paint_chrome()` + `prefill_from_shown()` + `paint_cartoon(flash ops)` +
`screen_push(flash_rect)`, with an expiry frame that is the same minus the
blend. Nothing new is needed; the cost is one structural-repaint-sized buffer
rebuild per frame for the effect's duration (~16 at 250 ms), pushing only the
flash rect.

**The trap that is already set.** `main.rs` drops the effective tick to
`IDLE_HZ` unless the host is `frozen`, has seen input within `IDLE_AFTER_MS`,
or `Comp::animating()` is true -- and `animating()` measures PRESENT pressure,
not compositor-side motion. A transition started by a VERB rather than by a
click (a `workspace` switch, a restore tool's split) during an idle stretch
would therefore run at the idle rate. The condition set is incomplete the
moment the first compositor transition exists, and widening it is part of that
chunk, not a follow-up.

**The throttle's witness is a test-build line (2026-09-21).** Each rate change
says `tapestryd: idle-throttle A -> B Hz (quiet_ms=.. animating=.. dyn=..)`;
`ls-gfx-throttle` reads it. It fires on every quiet second and again on the
input that ends it, and a console renderer mirrors every daemon line into the
transcript the operator is typing into (kernel #76), so it sits under
`cfg(feature = "test-mode")` with the other levers rather than in every build.
It reached `main` unconditional in the 09-17 aux merge and turned `ls-halcyon`
red there: the gate's row arithmetic assumed no line lands between a command's
output and the keypress that follows it
([[sub-substrate-interactive]], the authoring rules).

**The chunk owes THREE gates, not one, and that is what sizes it.** Widening
the tick condition so a verb-started transition does not run at `IDLE_HZ`
changes exactly what `tools/ci-idle-gate.sh` measures -- the residual-2 idle
cost, re-measured at 7.2 % mean and defended by that gate. So the wiring owes
a bake, `ls-halcyon-session-instrument`, AND the idle gate, with
`THYLACINE_IDLE_STRICT` set, because the idle gate's default 80 % threshold
catches spins rather than throttle regressions (its own audit F4). A
transition that leaves the compositor awake at 60 Hz when nothing is animating
is precisely the regression that gate exists for, and it will not be visible
in the session gate at all.

**What must NOT be reached for.** `comp_repaint_pending` looks like the frame
hook a transition wants, and is not: `frame_tick` consumes it with a full
`reconcile()`, which fans redraw CONFIGUREs to every client. Sixteen of those
in 250 ms is precisely the CONFIGURE storm section 10's amendment refuses.

## Backgrounded-leaf tiling, structural transparency, and the hosting-fan defect (2026-09-05, KT-1.5d-3 F2)

**Context the dossier lacked.** Since KT-1.5d-1b a SESSION (a logged-in
principal's per-user halcyond, `Actor::Session`) taking the display
BACKGROUNDS the console renderer's leaf (aurora): no FRAME, no composite, no
CONFIGURE, no scanout. d-1b decided that from VISIBILITY (`vis -> bg_now`)
AFTER `recompute`, so the backgrounded leaf still consumed a tiling column --
a multi-tile session tiled into N+1 columns (ls-gfx-session measured two
session tiles summing ~836 of 1280 px).

**F2 (i), tiling exclusion.** `reconcile` decides backgrounding from the TREE
before `recompute` (`hosted_leaves`, owner-based, visibility-independent)
into `Pane.backgrounded` (`apply_backgrounded` clears stale flags each pass);
`layout_pane`'s Split arm zero-rects a backgrounded leaf -- KEPT visible so
the post-recompute vis/bg/scanout accounting is untouched -- and the
foreground siblings divide the full rect (all-bg container guard). A
session-less display yields the empty set: the console path is byte-identical.
Two tiles now sum 1264/1280.

**F2 (ii), structural transparency (operator-ratified).** A backgrounded leaf
is transparent to a session's structural ops: `actor_owns_subtree(Session)`
skips it -- GUARDED on >= 1 owned non-backgrounded surface, else a session
could close an aurora-only subtree; an all-empty subtree stays vacuously
owned -- and `tab_cycle` / `visible_strips` / the `layout_pane` Tab arm
(`Next::Tab`, resolved outside the `&mut` borrow) skip it: never a segment,
a cycle stop, or the shown child. THE TWO-FLAGS TRAP: the skip keys on the
LEAF tree flag (`is_bg_leaf`, via `subtree_hosted`), never on
`Surface.backgrounded`, which is visibility-derived and CLEARS the moment a
tab hides the leaf (that re-exposure E_PERM'd `tab next` until re-keyed).

**F2b, the pre-existing hosting-fan defect (found 2026-09-05).** A reconcile
is structural iff `calc_geom_sig` changed, and the signature folded only each
visible leaf's `(id, content rect)` -- WHERE, never WHAT the leaf shows. A
hosting into an ALREADY-split empty leaf (an explicit `split` then a spawn;
the H-4b `host_into` claim placement; `host()`'s focused-empty-leaf arm)
changes no rect, so the pass ran NON-structural (the focus-only chrome
branch), the CONFIGURE fan never fired, and the new surface had no standing
offer (`offered == None`): it never learned its pane size and its first
`resize` ack answered E_INVAL. Masked since G-6 because every gate hosted via
`host()`'s SPLIT arm (a new rect) and the production clients pre-size to the
pane. FIX (state-based): the signature folds the hosted surface INCARNATION
`(slot, gen)` (sentinel for empty), so hosting / unhosting / a same-slot
rehost are structural on every placement path with no per-caller poison
(the `frame_tick` `geom_sig.wrapping_add(1)` is the action-based shape this
avoids). Test-mode logs every resize-ack rejection with its discriminant and
the deciding state -- the client sees one Rwrite error; only that line
separates stale / no-offer / echo-mismatch / draining.

**Prosecution.** Any reconcile-consumed input the signature still omits (a
leaf's role/status/tab-visibility that changes what the pass must do); the
incarnation's `gen` read racing a retire inside one pass; the sentinel
`u64::MAX` colliding with a real `(slot, gen)` (slot 0xffffffff, unreachable);
the transparency guard's vacuous-empty edge; the Split arm's all-bg
fallback; `host()`'s shape-keyed split flipping SplitH once aurora is
excluded (the flat `[aurora, A, B]` root that exposed the ownership model).

**Tests.** `ls-gfx-panes` is the regression test for F2b (the battery's
explicit pre-split + B's resize leg fail 3/3 without the fold); its move leg
now orders panes by the layout text's child order, because a zero-rect leaf
cannot be ordered by rect. `ls-gfx-session` carries the F2 geometry leg (two
session tiles must sum >= 85% of the display width; witness captured THEN
spawn, in sequence -- expect matches by arm ORDER). The battery + scenarios
remain [[seam-tapestry-battery-unowned]].

## The declared seat: the display handoff as an act, the takeover rule, and the KT-1 audit's compositor fixes (2026-09-05, rounds 1-2)

**The trigger was wrong (round 1, C-F6).** d-1b backgrounded the console
renderer whenever a leaf's `owner_principal` was a real user -- and
`principal_is_session` is true for EVERY logged-in user, so any user program
that drew a window from the console shell (DOSBox, tapestry-demo, the
battery) put the console to sleep: a default-boot behaviour change shipped
under a "byte-identical console path" claim. The handoff is now an ACT of the
session compositor: `session on` on its own ctl conn before its first surface
hosts (`global_ctl`, Session-principal-gated; the renderer and every sentinel
peer are E_PERM). `Comp.session_conns` holds at most one `(conn, principal)`;
`has_session_tree` is true iff the declared conn hosts a leaf
(`hosted_leaves`, visibility-independent), and only then does `bg_tiling`
collect the sentinel-principal leaves. A user window never backgrounds
anything; a session-less display is the empty set, byte-identical.

**The seat is held while it hosts (round 2, C2-F1 + B2-F5; round 3, F6).**
Round 1 made the slot first-come with no takeover, and halcyond died on a
refusal -- so any Session conn that had written `session on` (a same-user
program; an orphan of a previous user, which the getty loop never kills) held
the seat until it died, and login's "exit is logout" turned every later
graphical login into the C-F12 re-prompt loop. Now `session on` takes the
seat over from ANY holder that hosts nothing (an idle declaration holds no
display; a crashed compositor's conn is retired -- and un-declared -- as soon
as its EOF is serviced, so a restart never needs more than halcyond's retry
budget), and a holder hosting leaves keeps it against every newcomer, the
user's own programs included (round 2 let a same-principal newcomer take a
LIVE holder over; round 3 F6 showed that steals the user's own compositor's
seat -- its mint cap drops, it hears no `TEV_LAYOUT`, and it never
re-declares -- so the exception is gone), answering E_BUSY with a log line
naming the holder. The client half: halcyond retries a refused declaration
through `DECLARE_TRIES` (25 ms apart) and then runs UNDECLARED -- its tiles
tile beside the console like any user window, the surface cap is the
ordinary one, and `session up ... (undeclared)` says so -- never exiting into
the login loop; and it re-issues `session on` once its first surface hosts,
taking THAT verdict as `declared`, so an idle re-claimer in the declare ->
first-mint window cannot leave it running undeclared while mislabelled. The declaration
clears in `retire_conn` AFTER the retire loop (C2-F2): a crash with N tiles
keeps the console backgrounded through the N-1 intermediate reconciles and
lands one transition to `Direct(console)`; the last retire already sees a
declared conn hosting nothing, so the end state is identical to `session
off`'s.

**`TEV_LAYOUT` (kind 10; round 2, B2-F6).** A structural pass whose change
touches no hosted surface -- a split of an EMPTY leaf -- fans no CONFIGURE
(nothing hosted changed size) and no FOCUS (no surface gained it), so the
conn that claims empties learned of them only at an unrelated event. The
structural branch now pushes `TEV_LAYOUT` (`value` = the layout epoch) to ONE
surface of the declared conn (`session_notify_surface`, the lowest slot it
owns; one event per change, not one per tile); it COALESCES in `push_event`
like CONFIGURE and FOCUS (the newest epoch subsumes every unread one -- it is
pushed at every structural pass whoever caused it, so a foreign client's
window churn against a momentarily non-draining session must never fill the
queue; round 3 F2); a wedged push retires that surface like any other fan
target. Session-less displays emit none.

**The compositor's other round-1 fixes.** `close` runs `actor_owns_subtree_all`
-- a Session owns a subtree for the DESTRUCTIVE verb only if every hosted
surface in it is its own, so the transparent (backgrounded, SYSTEM) console
leaf blocks a `close` of any container holding it (C-F2, a P1: the console
renderer received TEV_CLOSE and exited); `split`/`focus`/`zoom`/`tab`/`move`
keep the guarded transparency. `foreground_leaf_count` (visible AND not
backgrounded) drives the inset decision and the Direct predicate additionally
requires the lone foreground leaf's CONTENT rect to equal the display rect
(C-F3/C-F4: Direct was chosen against an inset layout because the zero-rect
leaf counted; a session going 2 -> 1 kept a ring). `is_bg_subtree` (a leaf:
its flag; a container: non-empty and all children bg) replaces the one-level
`is_bg_leaf` at every child filter (C-F8). `Surface.backgrounded` is DERIVED
from the tree flag each pass (`bg_now` = the surfaces of `bg_tiling` leaves;
C-F10 -- the two-flags trap the F2 section names is dissolved). A declared
conn mints up to `MAX_SURFACES_PER_RENDERER`, the pool grew by `2 *
MAX_PANES` so the bound is exact (C-F5: the 4-surface cap dead-keyboarded the
fifth tile). `exec_chord` stamps a chord-split leaf with the focused leaf's
owner only when that is a real Session principal, else 0 (C-F9);
`surface_target` is None for an empty content rect (C-F13).

**Prosecution.** The declaration's authority (Session-principal only; `off`
clears only the caller's entry; a repeat `on` is idempotent); the takeover
rule's two arms vs a holder mid-teardown (its surfaces retiring while the
newcomer declares -- `conn_hosts` reads the live tree); the intermediate
retire passes with the conn still declared (a wedge-retire re-entering
`reconcile`); `TEV_LAYOUT`'s target when the declared conn's lowest slot is a
surface being retired in the same pass; `actor_owns_subtree_all`'s vacuous
all-empty subtree (the H-4b F1 deviation, unchanged); the Direct conjunct vs
the status carve; `session_conns` never exceeding one entry on any path.

**Tests.** ls-gfx-panes: the undeclared control (the console leaf keeps a real
column while a user client hosts two surfaces) and the declared control (the
battery's own conn writes `session on`: the same leaf reads the ZERO rect, a
`close` on the container holding it answers E_PERM with the leaf undisturbed,
`session off` restores its column) -- the one-variable pair. ls-gfx-session:
`session declared by conn N` precedes the first present; caps-probe; the zoom
survival, lone-tile and 1264/1280 geometry legs. Unconstructed: the takeover
arms (a second conn of one principal; a foreign holder), a crash with >= 2
tiles, a Tab container of only backgrounded leaves.

## The PRESENTABLE -- a display object the server never maps (2026-08-26, Warp-WSI W-3c-1)

The vkQuake/WSI arc's first new object class on the warp seam: a venus
swapchain image registered for the compositor to scan out, NOT for the guest
to draw into. `ctx/<id>/img/{new,<handle>/{info,ctl}}` -- `new` takes
`<handle> <w> <h> <format> <stride> <mem_id>`, validates the display shape
against the compositor's accept set (stage 0: B8G8R8A8 only), and registers a
`WarpImg`; `info` reports the accepted shape + `bound` + `mem`; `ctl` takes
`destroy` only. `create_presentable` (gpu.rs) mints it as a HOST3D blob --
AMENDED by measurement at W-3c-1 round 2: virglrenderer REFUSES
`USE_SHAREABLE` on a HOST3D blob, so the mint is `USE_MAPPABLE` and the
guest-invisibility comes from the server NEVER MAPPING it, not from a share
flag. `set_scanout_blob` (gpu.rs) binds it.

**The class is defined as much by what it LACKS.** No guest mapping, hence no
weft share, no hostmem offset, no reclaim park, no #847 dual count. Its I-7
lifetime hazard runs the OTHER way from a mapped BO's: the DISPLAY holds the
reference, so a retire must not race the scanout. `wimg_teardown` is therefore
ORDERED -- unbind (via the existing `gl_evict_res`, reused not
re-implemented) BEFORE `resource_unref`. That order is `specs/tapestry_present.tla`'s
W-3b presentable-class `PUnbound` conjunct as code, whose `buggy_punbind_skipped`
cfg proves the omission violates `NoTornPresentable`. The unbind issues
UNCONDITIONALLY, never gated on the per-object `bound` flag: `gl_evict_res`
self-guards on the authoritative `Comp.bound`, so a redundant no-op is
free while trusting a second copy of the fact costs the display (the
#230/#847 by-meaning discipline).

`MAX_WARP_IMGS_PER_CTX` = 16, folded into `ctx_backing_total` so the I-32
holistic cap covers the class; `WARP_IMG` = `1 << 45`, a new qid tag under the
existing 8-way disjointness `assert!` (WARP_CTX/BO/RING/MEM/IMG + SURF + PANE
+ FLAG). `warp_img_selftest` proves it with four arms -- `shape=` (three
refusals one variable away, the accept-set discriminator), `mint=`, `bind=`,
`unbind=` (the ORDERING witness: destroy WHILE BOUND, observe `bound` empty
again -- the modeled bug's ABSENCE, not a generic teardown success). The
AUDIT-TRIGGERS row the W-3a closer deferred to this chunk was added here.

## The generalized present source -- Bo | Img (2026-08-31, Warp-WSI W-3c-2)

W-3c-2 gave present-to two source families. Context (JOURNAL run 6): the
run-5 "a presentable is not blittable" measurement was of the blob_id=0
STAND-IN class (an SHM fd, categorically untypeable by vrend's
`pipe_resource_set_type`, which takes DMABUF only -- a blit on it raises
ILLEGAL_RESOURCE -> `ctx->in_error`, the measured `compose=noreadback`). The
REAL class (blob_id names a VkDeviceMemory) has virglrenderer's designed
cross-context path; the composed arm is resequenced to W-3d and NO scripture
was narrowed.

The mechanism: `enum PresentSrc { Bo(u32), Img(u32) }`; `WarpCtx.present_to`
becomes `Option<(slot, gen, PresentSrc)>`. BOTH families are PUB-keyed -- the
verb resolves an img HANDLE to its pub id at consent time, so a freed handle's
later tenant can never inherit a consent (pub ids monotonic, never reused --
the pin `gen` gives the surface half). `enum AdoptSrc { Bo, Img{stride} }` +
`GlAdopt.kind`; `gl_adoption` gains the img arm (geometry vs the CURRENT
surface incarnation -- the display-MODE half of the accept set, discharged
per-use where the bind is chosen). `Comp::direct_bind_adopted(n, g, w, h)` is ONE
copy of the family dispatch (SET_SCANOUT for Bo, SET_SCANOUT_BLOB at the
declared shape for Img -- the spec's `PPresentBind`; a post-bind full flush
per #57 on both).

**Every composed-machinery consumer is HARD-GATED to `AdoptSrc::Bo`, and the
gate is MEMORY SAFETY, not sequencing.** `comp_rb_pump` (its readback DMA
writes into `g.va`; an img adoption's va is 0), `comp_readback_retired`'s
`same_adoption` (plus a KIND PIN: img and bo pub sequences are independent, so
a bare pub compare could false-match across families after the consent
changed), and the composed present arm. `comp_import_bo` /
`comp_release_bo` / `comp_replay_deferred_imports` are Bo-only (an img consent
imports nothing until the W-3d compose arm -- no compositor-side
representation to witness yet). `wimg_destroy` gains the consent-clear arm
(clear `present_to` + `res_stale` + `gl_retarget` BEFORE the take+teardown). A
composed-mode surface whose consent names an img is LOUD once per ctx
(`note_img_composed_deferred`) and the pane shows its own 2D weave until W-3d.

**Seam (owed, load-bearing).** `wimg_teardown`'s `PDrained` conjunct: the
Direct adoption creates NO pinflight member (the standing binding is tracked
by `Comp.bound`, completed inside one dispatch). THE W-3d COMPOSE ARM IS
THE FIRST PINFLIGHT PRODUCER AND MUST LAND THE DRAIN IN `wimg_teardown` IN THE
SAME COMMIT (`tapestry_present_buggy_pdrain_skipped.cfg` is the counterexample;
a green suite between the two proves nothing). Constraint carried for the
compose arm: vkr's `mem->exported` is ONE-SHOT (a memory exports once), so one
blob mint per VkDeviceMemory -- the registration must adopt, or the map and
present paths coordinate on a single mint.

## The W-4 present windows: the text pin, the double-paint census, the latency instrument (2026-08-31, Warp-4)

Mechanisms server.rs grew across the W-4 comparison arc (which INVERTED the GL
vs VK verdict: GL 44.8 / VK-linear 47.6 / VK-blit 51.3 fps).

- **`text_snaps: Vec<(fid, gen, bytes)>` -- a per-fid generation pin for the
  REGENERATING text files** (P_CTL / P_LAYOUT / W_CTL). An offset-0 read
  snapshots the composed text on the Conn; later offsets serve the pin, so one
  open reads one generation (the r7-F6 splice fix -- a naive re-compose per
  read tore a multi-read consumer). Cleared at `fid_clunk`, `teardown`, AND
  `drop_all_fids` (the r8-F1 sibling-omission find: the third clear site the
  first two implied).
- **The double-paint fix (the PokeBind/PokeFlush census).**
  `direct_bind_adopted` flushes INTERNALLY on success, so `img_poke_complete`'s
  rotated-poke arm must NOT flush again. The `Cost` census splits it:
  `PokeBind` = the WHOLE rotated paint (set_scanout + internal flush),
  `PokeFlush` = same-image re-pokes ONLY. Under a rotating swapchain the steady
  state is ALL PokeBind. `img_poke_complete` calls `release_displaced_gen`
  (the retired generation's resources) then charges the right census.
- **The latency instrument.** `poke_hist_bind[8]` / `poke_hist_flush[8]`,
  buckets `<2 <5 <8 <11 <14 <20 <30 >=30` ms, read as two tctl rows -- the
  instrument that proved the ~10 ms host pacing quantization (0/3796 steps
  under 8 ms, run 5). A measured number, with its lane named.
- **`warp_stall_watch`** -- one warp-watch line per live ctx carrying the
  identity fields `conn=` / `surf=` (surf = the surface whose `gl_src` names
  the ctx, `-` if none; an orphan reports `surf=-`), plus `pass`/`fparked`/
  `rparked`/`inflight`/`sig`/`rep`/`again`/timeline/`poisoned`. The mint say
  carries `conn=selftest` for the u64::MAX self-test conn.
- **The hostmem budget split.** `ctx_guest_backing` / `ctx_hostmem_backing`
  are separate axes (the round-7 F4 correction: hostmem has its own
  `WARP_CTX_HOSTMEM_MAX` bound, not the guest cap). `ctx_hostmem_room` answers for a
  mint, and refuses every one while the context's fence is poisoned: what it destroys
  then stays in the window and in Lictor's ledger until the poison clears, and is
  charged here no more.

## The menu -- the one ephemeral surface the compositor grabs and tears down (2026-09-02, H-3c THE GATE + its audit close)

The obj verb menu: a `Role::Menu` surface (`create W H role=menu`, no bind,
NEVER hosted, never focusable). The create and the `menu ` verbs are the
renderer's OR -- since H-4d -- the declared session compositor's, gated
`session_declared && conn_hosts` ([[chg-2026-09-06-harc-audit-close-r1]] A-F5):
the user's rio summons the menu over its own tiles, but an idle declarer that
hosts nothing is refused (else it could float a menu, take the grab, and force
Composed with no tile of its own). `Comp.menu:
Option<MenuState { n, gen, rect, fx }>` is the ONE placed menu -- `fx` being
the region its section-10 EFFECTS cover, kept separate from `rect` for the
reason the census below states, and `Rect::ZERO` under the legacy profile
where those effects are not painted.
`MenuState::heal_rect()` is what a dismiss must repair: `fx` when it exists
(it contains `rect` by construction), the card alone otherwise. Gated global verbs:
`menu place <surface-id> <x> <y>` (authority -> syntax -> a non-menu surface
E_NOENT -> owned by the caller's PROCESS via `owner_peer == peer_stripes`
E_PERM; clamp; replace; forces Composed; redraw CONFIGURE) and `menu dismiss`.

**THE GRAB.** `key_event` (Esc press = compositor dismiss + swallow the
release/repeats), `ptr_route` (MOVE/SCROLL menu-relative; then the surface that
holds the pointer, "A press holds the pointer" below), `ptr_btn` (press
outside = click-away: dismiss, press AND release swallowed; a press inside a card
that has no frame yet, or whose place on the display a stall still owes
(`Owed::owes_at`), is swallowed as well, for nobody can aim at it; the no-menu arm =
click-to-focus on a focusable unfocused hosted leaf, press passed through),
`chord_key` (dismiss before `chord_action`). The swallow bookkeeping is the
audit-close restructure: `Comp.menu_swallow_btn` is GONE, replaced by
`key_owner: [u64; KEYCODE_SPAN]` and `btn_owner: [u64; BTNCODE_SPAN]` (packed
`slot+1 | gen<<16`; `OWNER_SWALLOWED` = 0xffff) -- a press records its target
(`owner_pack`), a release/repeat follows it iff the gen matches, drops if
retired, live-routes only when unrecorded. `chord_down` widened to
`[u64; KEYCODE_SPAN/64]` (was `[u64;4]` & 0xff -- aliased codes >= 256).
`ptr_btn`'s click-away marks `OWNER_SWALLOWED` AFTER `menu_dismiss` (the old
order let retire's arm clear the record -> the release leaked). A repeat (value
2) never runs a chord; which event is one is judged below, at the seat, for a
keyboard that says "down" again ([[sub-lictor]]).

**COMPOSITOR-OWNED DISMISS** = `retire`'s menu arm (unplace first,
`menu N dismissed (<reason>)`, `menu_heal` at the tail -- *since 2026-09-16
`menu_unplaced`, a plain upload of what the card reached; the card is laid on
at upload and never stored, see "Nothing freezes"*), reached by EVERY path
including ctl `destroy` / `retire_conn` / WEDGE. `menu_heal` targets the
intersection: `paint_borders(false)` + strip intersections pushed, tag-bar
headers + empty-leaf BG_COLOR filled (`placement_rect` = the crop),
same-size CONFIGURE to intersecting hosted + `visible_chrome` surfaces.
`menu_reassert` composes each `shown_slot` over any screen write under the
menu (`screen_push` before upload, `screen_flush_rect`/`_full` after) -- and
since I-8b-3c the SAME two entry points also SUPPRESS the effect ring, via
`pane::menu_push_allowed`, so the once-painted backdrop and shadow are never
re-blended over;
`reconcile`'s structural repaint runs `prefill_from_shown()` after
`paint_chrome()` (every visible hosted surface's `shown_slot` composed;
GL adoptions and held slots skipped), and its Off/Direct `want` arms gained
`&& self.menu.is_none()`. The `ctl` read reports `menu none | n x y w h`.
Closed list: `memory/audit_h3c_closed_list.md` (0/1/0/5 + 5 self-found, DIRTY).

## fid_clunk: the minted-never-created surface reaped on its ctl clunk (2026-09-02, H-3c-2 audit close)

`fid_clunk(&mut self, comp, fid)` (was fid-only; `h_clunk` threads `comp`).
After the fid + its held replies drop, if the fid was a surface CTL fid
(`is_surf && surf_fk == FK_CTL`) whose surface is owned by THIS conn at THIS
gen and still `SurfState::Minted` (created server-side by the `surface/new`
mint but never `create`d), and NO OTHER fid of this conn names the same path,
the surface is retired (`comp.retire(n)`, say `surface N minted, never
created, its ctl clunked: retired`). The client-side twin is libtapestry's
`fail_created` (it says `destroy` on a post-mint failure); this is the
compositor's backstop for a client that clunks without it. The three text-pin
clears (`fid_clunk` retain, `teardown`, `drop_all_fids`) live alongside.

## The status bar -- the display carves a strip (2026-09-02, H-3d)

`Role::Status` (a surface role only). `Surface.is_status`; `Comp.status:
Option<StatusState { n, gen }>`. `create(.., is_status)` refuses (E_INVAL,
BEFORE the weave allocation) when a bar exists or `w != disp_w || h !=
status_h || disp_h <= status_h`; on success registers `Comp.status`, says
`status bar N created (WxH); the display carves H`, `reconcile()`. The ctl
parse: `role=status`, no bind, renderer-gated.

`status_rect() -> Option<Rect>` = `{0, dh - status_h, dw, status_h}` while a
bar is registered and the display is taller than the unit; `surface_target`'s
status arm (gen-pinned) resolves to it; `visible_chrome` / `compose_geometry`
classify `is_status` as chrome. **`reconcile`: `layout_h = dh - status_h`
while a bar exists is passed to `recompute` ONLY** -- every other height use
stays the DISPLAY's; shadowing `dh` bound the scanout at 1280x780 (the found
bug). The Off/Direct `want` arms require `status.is_none()`. `paint_borders`
fills the strip `status_bg` (Daylight token 6) at structural repaints;
`retire`'s status arm clears `Comp.status` before the reconcile (say `status
bar N retired; the display returns`). The global `statusbar` file
(`P_STATUSBAR` = 6; walk/readdir/read) reports "x y w h", zeros with no bar.
The halcyond-side chrome (`status.rs`/`statusset.rs`, OSC 7 + the cmd mark)
and libutopia's `cwd_report`/`mark_cmd` are not vault-owned here.

## The strip that says both disks are gone (2026-12-29, votes 49 and 50)

`docs/BOARD-CARD-LOSS.md` has the design. `Comp::disks_gone` starts false and `disks_are_gone` turns it, once and for good; it forces a structural pass, for with a rail alone no pane would move and nothing would be
painted. `pane::workspace` divides the display: the strip's rows come off the pane tree's area alone, directly under the top rail (Instrument) or at row 0 (Legacy), and `workspace_area` is the one place that asks
it. So the tree, a zoomed leaf and `surface_at` all leave the strip room, and nothing the pointer hits is under it. `recompute_legacy` used to carve at the origin whatever its area said, and takes the whole
rectangle now, as the Instrument carve does. With the disks there both answers are what they were.

`paint_strips` paints it last, from `card_notice::strip` ([[sub-cardfs]]): a picture for each scale, so the compositor still has no font and no text. It is among the rects that a focus-only repaint pushes. The display is
composed for it even with nothing else to show, except where it never showed anything of ours (`Scanout::Boot`); its rows keep a leaf off Direct by themselves. It is no surface: no owner, no bind, no event.

What a display shows, nothing, one surface alone or everything composed, is `pane::show`, from how many surfaces and leaves there are, whether a menu, a bar or a rail is up, the strip, and whether the one surface covers the
display; `reconcile` only asks it. Its host test goes over every case, and seven planted faults were each seen (2026-12-29, by hand). To compose for the first time takes a screen, 3.9 MiB at 1280 by 800, and there may be no
memory for it. Then the display stays as it is, `screen_owed` keeps the time, and `frame_tick` makes a whole pass again after a second (`SCREEN_AGAIN_MS`), for a menu or a bar as for the strip. Until round 60 nothing came back to it before the next change of the layout. In a guest (2026-12-29, 8091b71da): with a compositor that finds no memory three times the strip comes behind the third refusal, with one that does not ask again it never does, and `ls-gfx-console-card-lost` is red for that.

Two host tests hold the division and the moved carve, over both profiles, tabs, stacks and zooms, with the pointer asked over every row of the strip; seven planted faults were each seen (2026-12-29, by hand).

`disks_are_gone` is called from the serve loop, behind the reading of the seat and only in the normal phase, when `Watch::card_lost` says so ([[sub-lictor]], `news::CARD`). The fact is the watch's and not the
pending bit's, for it is told once. The compositor says one line of it, when the display is composed and behind the repaint, since a console may hold its writer. Three scenarios read the pixels, `ls-gfx-card-lost`, `ls-graphical-sak-card-lost` and `ls-gfx-console-card-lost`,
with a loss that a test build of Lictor makes up. All three passed on the Mac on 29 December 2026 (b26863f80): no pixel of the session's or the console's strips off, one and two of the trusted screen's by one level of a colour.

## The #56 patchwork latch re-keyed on slot rotation (2026-09-05, the fullscreen-zoom fix)

The operator's Cmd+F report (aux 0048), run to ground at `adt-zoom-r1`
([[fnd-zoom-r1-f1]], P1). The #56 patchwork latch keyed on damage COVERAGE --
`if !rects_cover_full(&rects, w, h) { s.patchwork = true }` (one-way) -- as a
PROXY for the property it exists for: a client that ROTATES weave slots leaves
a slot stale outside its damage, so scaling one slot composes half-stale
frames. Aurora satisfies both. DOSBox-X (an SDL single-slot client: slot 0 IS
its framebuffer, complete by construction) presents partial rects as a matter
of course (the menu bar, the four overscan borders, changed scanline bands),
satisfied only the proxy, and was latched an accumulator -> `placement_rect`
CROPPED it at the content origin instead of letterboxing: native at the pane's
top-left in its tile, native at the display corner on black when zoomed. The
class is [[haz-latch-keyed-on-proxy]] -- a latch keyed on a proxy fires on every
class the proxy covers and the property does not, permanently (the latch is
one-way), and the doc even named the exemption ("the SDL class never latches")
the predicate never checked.

The fix keys the latch on the PROPERTY, observed directly: `Surface.slots_
presented` is a bitmask of the slots ever presented (surviving reweaves, never
cleared), and the latch trips only on partial damage AND `slots_presented`
naming two or more (aurora latches at exactly the same present as before -- its
second present is always a second slot; a single-slot client never trips). It
says `surface N patchwork latched (...)` once when it does. Because a
letterboxed compose then serves partial presents, each partial present redraws
only its damage's PROJECTION through the scale rather than the whole scaled
rect per rect (a 70 Hz cursor blink, or DOSBox's four overscan rects, would
otherwise rescale a display-sized rect per rect): `ComposeOp.clip` carries the
projection (`libhalcyon::place::scaled_clip`, host-tested against
`nearest_src`, the exact mapping `compose_cpu` samples by, so a clipped compose
is pixel-identical to a whole one with no seam); `compose_cpu` composes and
pushes only `op.clip.intersect(op.dst)`, while the GPU path keeps its whole-op
blit. `letterbox` moved to `libhalcyon::place` so the battery's sample points
derive from the compositor's own function ([[sub-libhalcyon]]); the client-side
single-slot declaration is `Surface::set_single_slot` ([[sub-libtapestry]]).
FIT vs FILL was not a fork -- aspect-fit is the existing letterbox policy
(640x417 -> 1227x800, 26 px pillars).

**Prosecution.** The bitmask surviving a reweave (a resized surface keeps its
rotation history, so a rotating client re-latches correctly after a resize);
the one-way latch vs a client that presents one slot then rotates (it latches
at the first second-slot partial present, not before); the clip's pixel-identity
to a whole compose (the `nearest_src` host test); the GPU path unchanged (whole
blit). **Tests.** `ls-gfx-panes` `singleslot`: a single-slot client
(`set_single_slot` + thyla_tap's discipline) zoomed shows the compositor's own
`letterbox 640x400 -> 1280x800 @(0,0)` line (the latch line a FAIL arm), the
partial present's pixel through the 2x scale, the untouched frame's pixel at
three-quarters (black under the bug); then the one-variable control (rotation
on -> the second partial present latches at `slot 1 of slots 0b11`). The
real-DOSBox re-run (aux's `dx-fullscreen-repro.exp`, the fixture on aux-3) is
owed to aux after the merge. Landed `f25781ad` ([[chg-2026-09-05-fullscreen-zoom]]); the prosecution notes
rode AUDIT-TRIGGERS row 42 to the next tapestryd round -- the H-arc round-1 audit
below, which discharged the deferral (A-F1 + A-F4).

## The H-arc audit close, round 1 (2026-09-06)

The batched H-arc round-1 audit ([[adt-harc-r1]]: three Fable 5.1 prosecutors in
parallel over the zoom fix + H-4c + H-4d-1 + H-4d-2a/2/3, `839a966f`; 0 P0 / 2 P1
/ 0 P2 / 11 P3, clean by count, every finding fixed at the close) landed six
compositor findings on this surface. The zoom section above anticipated this
round (its "next tapestryd round" deferral); A-F1 + A-F4 discharge it.

**A-F1 [P1] -- the composed GPU arm serves the letterbox re-key's partial
presents** ([[fnd-harc-r1-a1]]). `Surface.res_stale[WEAVE_SLOTS]` marks a slot
whose host copy never received the full frame (a fresh generation, a hide, a
CPU-arm present, a GL adoption, a failed compose). Once the #56 re-key made the
letterbox arm serve a single-slot client's PARTIAL presents, the composed GPU arm
blitted a stale slot WHOLE by a scaled op -- compositing bytes no present carried
(the witness tokens, the pre-hide frame, undefined texture). The fix mirrors the
direct arm: a stale slot's first transfer expands to the FULL surface
(`vec![(0,0,w,h)]`), not the damage rects; and the slot un-stales after ANY
successful GPU transfer whatever the coverage -- the second half, because keying
the un-stale on `full` would re-mark every partial present and fire the expansion
on every subsequent one. A failed compose re-marks stale (the host copy then
holds only that present's partial damage).

**A-F2 [P1] -- the draining resize-ack re-offer** ([[fnd-harc-r1-a2]], the
mechanism recorded in "The generation fence" above). Pre-existing since G-6b: a
resize-ack arriving while a reweave still drains is refused `E_AGAIN`, and a
client that only drains-and-acks-the-newest never re-acked it, so the surface
never learned its new size. `Surface.ack_deferred` latches the refusal;
`release_displaced_gen` re-offers the standing configure under a fresh serial when
the drain completes (test-mode `resize-ack N re-offer WxH after the drain`; a
wedged re-offer retires the surface).

**A-F3 [P3] -- the creator reservation keys on the PROCESS** (recorded at "The
creator reservation" above). `Pane.creator_peer` beside `creator_conn`;
`host_for(n, conn, peer)` treats a focused empty leaf another live process
reserved as occupied for a claim-LESS create, so `host()`'s focused-leaf fallback
does not take a restore tool's tagged leaf out from under it.

**A-F4 [P3] -- floor the bars at the latch flip.** When the #56 latch flips
(letterbox -> crop) under a Composed display with no structural pass to repaint
the pane, the first frame's scaled projection outside the native rect would
persist until the next structural repaint. `floor_bars_around(n)` fills the four
bands around the surface's current placement with `BG_COLOR` and flushes (a no-op
off Composed, when hidden, or with no screen buffer).

**A-F5 [P3] -- the menu seat requires hosting** (recorded at "The menu" above).
`role=menu` and the `menu ` verbs are the renderer's OR the declared session
compositor's, gated `session_declared && conn_hosts`: an idle declarer that hosts
nothing is refused, so it cannot float a menu, take the grab, and force Composed
with no tile of its own.

**A-F6 [P3] -- the test coverage.** `ls-gfx-panes` gained scenario 2a (the
draining re-offer: an ack mid-drain -> `E_AGAIN` -> the server re-offers after the
drain) and a partial-FIRST single-slot client E (its first present is partial, so
the slot is stale -- the witness for A-F1's full-surface expansion). The battery +
scenarios stay [[seam-tapestry-battery-unowned]].

OWED (from the peer close): the GPU-path witness for A-F1 on the GL host, and
aux's real-DOSBox-X re-run. Folded from [[chg-2026-09-06-harc-audit-close-r1]]
(the KT-1 inheritance: the peer's `no-dossier-change` deferred the vault prose to
this track; the UI + beacon-relay half landed in [[chg-2026-09-06-harc-r1-fold-ui]]).

## The delivered close chord -- Super+Q asks before it acts (2026-09-15, I-7b)

`ChordAction::Close` is no longer performed here. `exec_chord` DELIVERS it to
the registered rail's owner (`deliver_chord(3, id)`, the [[sub-libtapestry]]
`TEV_CHORD` kind) carrying the FOCUSED PANE's id in `value` -- only the
environment knows whether that tile has a job running, and only it owns the
HALCYON-INSTRUMENT section 14.5 dialog that asks. The owner then closes by verb
under its own authority, WITHOUT section 6.5's final-tile protection, which
Super+Q deliberately does not carry: it is the structural act, and the only
reading under which a pane holding a retained tile can be removed at all.

The id rides in `value` rather than being re-derived by the owner because the
owner's view of focus comes from the `layout` file it may have read a wake ago;
the compositor's is authoritative at the instant the chord fires.

**`deliver_chord` now REPORTS whether the owner actually has the chord**, and
the close arm is the only caller that reads the answer. With no rail -- the
legacy profile, or a seat whose rail is not up -- or onto a rail whose event
queue was too full to take it (which retires the rail), the compositor closes
the pane itself, exactly as it did before I-7b. Not so in a declared session under
Instrument for 5 seconds after its rail went (`rail_went`, `chords::closes_unasked`; S29-519, bounded by S29-545): the owner may be making another,
nobody can say whether the tile runs a program, and the chord is refused
with `chord close refused: pane <id> and no rail to ask on`. A session that never had a rail, or does not bring it back, loses nothing but the question. The picker (1) and help (2) chords have no such fallback BY
DESIGN: both live only in the environment, so a false there is said and
dropped, unchanged.

Ground truth: `usr/tapestryd/src/server.rs` (`exec_chord`'s `Close` arm and
`deliver_chord`); the code vocabulary is pinned in the `TEV_CHORD` contract
comment in `usr/lib/libtapestry/src/lib.rs`. Witnessed in-guest by
`ls-halcyon-session-instrument`'s I-7b legs -- `tapestryd: chord close -> rail
owner`, then the confirmation dialog, then a Cancel that keeps both the tile
and its job.

**Never a system surface's pane (2026-11-13, operator vote on round R3's F9;
HALCYON-INSTRUMENT 9.5 as amended).** Before either the delivery or the
fallback, the `Close` arm asks whether the focused pane's subtree
(`Layout::subtree_surfaces`) hosts a system surface (`Comp::system_surface`: a
live surface whose owner is not a session principal, as the console
renderer's is), and if so refuses: `tapestryd: chord close refused: pane <id>
hosts a system surface`, with nothing delivered and nothing closed. With no
rail, the fallback used to close the console's pane at a login prompt: aurora
was sent a close and exited, and the boot had no login prompt again (guest run
2's probe, 2026-11-13). A pane of session surfaces, or an empty one, closes
as before. During a session the console's leaf is backgrounded (no rect, not
visible), so neither a Super+arrow nor a click focuses it; the refusal is
asked first there too, and that case is not driven. The environment's own
`close` verb is unchanged: a session closing such a pane was already refused
(`actor_owns_subtree_all`). Witnesses: `ls-halcyon-login-close` (session
image: the boot's prompt and the one a logout returns to, each followed by a
login) and `ls-gfx-console-close` (gate image, after a login on the serial
line); and before any guest, a scripted guest of nine cases, each fault red at
its own text. In a guest (guest run 3, 2026-11-13, a4810d031, QEMU 10.0.2 with
HVF): both green, and with the refusal taken out the session scenario is red at
the first prompt, reading `tapestryd: chord close: no rail` where the refusal
was due.


## The delivered history chord -- Super+K forgets a tile's history (2026-09-25, TC-1b)

`ChordAction::History` (the `history` action name; by default Super+K, keycode
37, the Cmd+K of Terminal and iTerm2, and K was free) is DELIVERED like the
picker and the reference: `exec_chord` sends `deliver_chord(4, id)` with the
focused pane's id to the registered rail's owner, which forgets that tile's
history ([[sub-halcyond]]). Unlike the close there is no fallback on a false:
the compositor holds no transcript, and nothing but this chord may delete one.
So with no rail (the legacy profile, or a seat whose rail is not up) the chord
is said (`tapestryd: chord history: no rail`) and dropped. `deliver_chord`'s
name match is now exact: 1 picker, 2 help, 3 close, 4 history, 5 inspect,
anything else `unknown`. `ChordAction::Inspect` (`inspect`, 2026-12-24) goes the
same way as history and has no default key: the environment's own is
Ctrl+Shift+Escape, which reaches the tile as an ordinary key. There is
deliberately no verb for the history: a program able to write one could
delete the record, which HALCYON 14.13 forbids.

Ground truth: `usr/tapestryd/src/chords.rs` (the action, its name both ways,
the default table) and `server.rs` (`exec_chord`'s `History` arm). Witnessed
in-guest by `ls-halcyon-lantern` leg 7 ([[sub-lantern]]).


## The pointer path's witnesses -- a lost press could not be told from a swallowed one (2026-09-15, the I-6 hunt)

`ptr_btn` had one say on its way in (`ptr btn ... -> chrome`, and only for a
chrome or rail target) and none at all on the arms that decline to act. The
`code != BTN_LEFT || drag.is_some()` swallow returned silently; a `track_at`
MISS fell through to the general routing silently; and an event that never
reached the compositor is silent by definition. `hover_update` compounded it:
its witness was gated on `now`, so a pointer LEAVING a track said nothing
either, and the motion after a press was as quiet as the press.

The consequence is a documentation-worthy property of this service rather than
a mere gap: **three different faults produced a byte-identical log.** Four
successive readings of the I-6 divider stall (the compositor emitting a hover
say and then no `drag start` for the press that followed) were each refuted by
ground truth without any of them being separable from the others -- not for
want of reasoning, but because no arm of the press path could report. A
hypothesis set that cannot be discriminated by the instrument is not a
reasoning problem.

**The witnesses now in the tree** are `#[cfg(feature = "test-mode")]` only; no
production arm changed. `tapestryd: ptr btn code C P at X,Y drag D menu M
track T` sits at the TOP of `ptr_btn`, before any routing decision: absent, the
event never reached the compositor; present, the fault is past that line and
`drag`/`menu`/`track` name the arm that took it. `divider press swallowed
(btn C drag D)` speaks for the formerly silent swallow. `divider hover left at
X,Y` speaks for the crossing off a track.

**The eventq low-water mark** is read at the top of `InputDev::drain`, BEFORE
the recycle and BEFORE the nothing-new early return, because the device can
only deliver into descriptors this driver has published and it has not yet
consumed: `avail_idx - cur_used` is exactly what the transport had to work with
while the serve loop was away, and the ring is as deep as `eventq::depth` chose. At zero it had none, and
an event it could not place did not arrive -- a guest-side fact that holds
whatever the transport chooses to do with such an event.

**The slow-pass say** belongs with it because of a property of this loop worth
stating plainly: the input devices are POLL-MODE and are NOT in the pollfd set,
so nothing about an arriving event wakes the serve loop. The drain interval IS
the pass period -- bounded by the frame tick, so <= ~67 ms at `IDLE_HZ` -- and a
HELD pass is therefore the only condition under which the eventq can run
out of descriptors between drains. `serve pass took N ms` names such a pass.

**Calibration (the control that makes a future firing mean something).** On a
healthy run -- `ls-halcyon-instrument` PASS, 42 legs, 89 s -- `ptr btn code`
fired 32 times while `input eventq LOW`, `serve pass took` and `gpu command
never retired` fired ZERO times. Those three are nowhere near their thresholds
in normal operation, so a future occurrence is signal rather than noise. The
healthy shape of the leg that has been failing reads:

    divider hover pane 2 track 0 at 994,404
    ptr btn code 272 1 at 994,404 drag 0 menu 0 track 1
    divider drag start pane 2 track 0 at 994,404
    divider drag end pane 2 track 0 esc -> 687:580

Reading the next occurrence: no `ptr btn` line means the event never arrived,
and the eventq/slow-pass says then state whether a held pass starved the ring;
a `ptr btn` line carrying `track 0` means the press arrived and `track_at`
disagreed with the hover that had just fired; `drag 1` means a stale drag
swallowed it.

Ground truth: `usr/tapestryd/src/server.rs` (`ptr_btn`, `hover_update`),
`usr/tapestryd/src/input.rs` (`drain`), `usr/tapestryd/src/main.rs` (the serve
loop's pass clock). The defect these were built for is OPEN and intermittent;
the green run above is a verdict, not a diagnosis.

**SUPERSEDED IN PART (2026-09-16): the top-of-path `ptr btn code` say is gone,
and the witness it was stands only where the compositor consumes the edge.**
That say broke the legacy console gate's click leg on every run from
`bd06c0ef` on, and the mechanism was MEASURED rather than argued. The console
renderer mirrors every console write into its own transcript, and a say is a
console write. So the press witness, printed before `push_btn`, reached
halcyond by the drain while the press itself was still in transit on the
ring.

A test-mode dump of halcyond's open block at the press showed the
`tapestryd: ptr btn c...` line already laid, with the frame current (`seq ==
laid`). One extra 17 px line moved the addressed run past the gate's one-line
compensation.

An earlier attempt had printed the say AFTER the push, and it was recorded as
refuting the mechanism. It could not refute it: the drain and the ring are two
channels, and the order tapestryd writes to them does not order their
delivery.

**The rule now:**
- Every arm that consumes an edge, or can deliver it nowhere, says so where
  it decides:
  - the drag start and end, both swallows, the double-click and the
    click-away (as before);
  - `ptr btn code C P at X,Y -> nothing` for a targetless press (NEW);
  - `ptr btn code C 0 ... release dropped (owner gone)` (NEW).
- A header's `-> chrome` routing say stays. Gates key on it, and a header's
  hit test reads its own surface, never the transcript.
- An edge delivered to a CONTENT surface or to the placed menu is the
  RECEIVER's to witness, after its hit test: halcyond's console says
  `halcyond: click at X,Y -> <ty ref>|no run`, and a session tile says
  `halcyond: tile N click -> menu|no run`.

The partition keeps the reading above: a press nobody witnesses never arrived.
It also removes the observer from the path it observes. The calibration counts
above (`ptr btn code` 32 times on a healthy run) describe the retired say.

Gates on the change: `ls-halcyon` PASS 49/49, `ls-halcyon-instrument` PASS
42/42 (its header legs still read `-> chrome`), both first attempt.

## The live workspaces -- one root each, and the traversals that had to be re-judged (2026-09-15, W-1a)

`Layout` grew `workspaces: Vec<Workspace>` (a live root plus a remembered
focus each) and `active`. The notable choice is what did NOT happen: `root`
was not kept as a stored field synced to `workspaces[active].root`. It became
an ACCESSOR and the field was deleted, because the one failure a switch must
not have is leaving a stale root behind, and a value that is never copied
cannot go stale. Deleting the field also handed the blast radius to the
compiler, which is why this is worth recording: a grep for `.root` had
reported thirty-odd sites, but it MISSED line-broken calls (rustfmt splits
`self.panes` from `.iter()`) and mis-attributed three `Conn.root` hits on an
unrelated type. The compiler found exactly 34 in the lib and exactly ONE in
the server.

**What actually had to change, and what came free.** `recompute`'s first pass
already marks every pane hidden and zero-rects it before walking from the
root, so an inactive workspace goes dark with no new code -- and because that
pass also clears `dividers`, `track_at` cannot match an inactive track either.
The real work was the d-1b dormancy predicate: `apply_backgrounded` now also
stamps every inactive root's subtree. It is stamped THERE rather than by the
caller in `reconcile` because only the tree knows its own roots; a
caller-supplied set would be a second copy able to drift.

**The traversals that are safe only by construction.** Most whole-pool scans
filter on `visible`, which pass 1 clears for inactive roots -- `visible_strips`,
`visible_leaf_count`, `foreground_leaf_count`, `visible_hosted`, and
`neighbor_dir` via `live_ids`. That is a real invariant and should be stated
rather than rediscovered: *an inactive root's panes are invisible and
zero-rect after every recompute.* The scans that do NOT filter on visibility
are the ones that needed judging one at a time: `hosted_leaves` (feeds the
d-1b session test, correctly spanning workspaces), `find_hosting` /
`surface_at` / `find_claim` (a surface lives in exactly one leaf, so global is
right), `live_ids` (the 9P `pane/` listing and `ctl`'s `panes` count stay
GLOBAL on purpose -- those are resource and addressability facts, while the
`layout` dump is the active root's; do not later "reconcile" the two), and
`slot_of_id`, which is where the bug was.

**Two defects this found.** The zoom resolves by id through the global
`slot_of_id`, and `recompute` never checked the target belonged to the active
root -- so a zoom made in one workspace would still match after a switch and
fill the display with another workspace's pane. Guarded by `in_active_root`,
and the switch clears the zoom as well, since `zoomed_id` is one field and a
carried-over id would put a number in the `layout` header that the carve
refuses to honour. The worse one: `close_inner`'s root arm freed the WHOLE
pane pool, commented "the subtree was the whole tree" -- true with one root,
and with nine it annihilates every other workspace and leaves `workspaces`
pointing at freed slots. It now frees only that root's descendants, reading
the children BEFORE the kind is replaced. The regression test is
sabotage-measured in both directions.

**The channel and the bound.** The `layout` header carries `workspaces N
active K`, ONE-BASED to match the pane ids beside it and the `01`..`09` the
rail paints; the per-pane rows stay the active root's, so the H-4b file-walk
is unchanged. `MAX_WORKSPACES` = 9 PARTITIONS the existing `MAX_PANES` = 32
pool -- workspaces add no resource ceiling, which is the honest I-32 story.

Ground truth: `usr/tapestryd/src/pane.rs`, `usr/tapestryd/src/chords.rs` (the
eighteen chords; `action_of` PARSES `workspace-N` / `move-to-N` rather than
listing eighteen arms, so the render and parse directions cannot drift), and
the two `exec_chord` arms in `server.rs`. Host-tested at 48 (41 before).
The `workspace N` ctl verb and the battery leg landed in W-1b, below.

## The workspace verb -- two homes, and why the second one is right (2026-09-15, W-1b then W-2b)

W-1a gave the tree live roots but only one driver: `Super+N` on the
compositor's own key path, intercepted ABOVE the event stream. A 9P client
cannot inject that, so the acceptance battery had no way to exercise a switch.
The verb exists to be that driver. **It was built twice, and the second
placement is the one to read.**

**W-1b put it on `ctl`, reasoning from the design's phrase "the seat class,
like `scale`".** Two defects followed, both found by the gate rather than by
the compiler or the host suite (`server.rs` carries no inline tests). First,
`global_ctl`'s cfg-3 apply-authority gate is DEFAULT-DENY with one
hand-written conjunct per exemption, and the new verb had none -- so it was
reachable by the RENDERER ALONE and the declared session compositor could not
switch at all. Second, once a conjunct was added the leg still failed
identically: every conjunct is `conn_id`-scoped, and the battery holds TWO
sessions (its own driver session plus libtapestry's per-client ring), so
declaring on one and acting on the other is correctly refused. Both failures
presented as the same flat `rc -1`, because the harness's raw write path
collapses every errno.

**The lesson that survives from W-1b, because it generalizes:** in that
handler authority comes BEFORE syntax, so reading a verb arm's body proves
nothing about whether the verb is gated. `scale`'s arm carries only
`layout_verb_budget()` -- not because it is ungated, but because its authority
was decided thirty lines above it.

**W-2b moved it to the `layout` file, authorized by PRINCIPAL**
(operator-ratified after an architecture review). `actor_may_switch` admits
`Renderer`, or a `Session(p)` where p owns a hosted surface anywhere in the
tree; `Actor::Client` is refused. Four things drive that, and they are worth
keeping because the surface-level analogy to `scale` is genuinely seductive:

1. **The reader and the writer must be the same file.** The `workspaces N
   active K` header is rendered on `layout`, and halcyond parses it from
   there. A verb on `ctl` changing state that only `layout` reports is the
   split a 9P-heritage system exists to avoid.
2. **`zoom` is the controlling precedent.** It has a workspace switch's exact
   blast radius -- one leaf fills the display, every other tile vanishes --
   and it is authorized on `layout` by owning ONE tile.
3. **The session model already grants strictly more.** A same-principal
   program may `close` the user's tiles: destructive and irreversible.
   Refusing it a reversible view switch is non-monotonic in blast radius.
4. **The `scale`/`theme` seat gate does not transfer.** Those are seat-scoped
   because two painters -- the compositor's chrome and the session's content
   -- must agree on one rendering contract, so exactly one party may decide
   it. There is no second painter for which workspace is shown: the tree is
   the compositor's alone and every client re-reads `layout`.

Principal scoping also dissolves W-1b's second defect by construction: a
client with several conns has one principal, so declaration and act can no
longer disagree.

**The bound and the dispositions.** ONE-BASED at the door (`0` or
`> MAX_WORKSPACES` is `E_INVAL`); switching to the active workspace is
idempotent, not an error; and a SKIPPED number or an exhausted pane table is
the TREE's refusal, returned as `E_INVAL` rather than a silent success that
would leave the caller believing it had switched. Syntax first, then authority
-- this file's convention, and the inverse of `ctl`'s.

**The witness is tile PRESENCE, not a pixel.** The `layout` per-pane rows are
the active root's, so a live tile must LEAVE those rows while another
workspace is up and come back when its own returns. The battery asserts the
header at each step (`1 1` -> `2 2` -> `1 1`), the dormant tile's absence in
between, the refusal of a skipped number, and the vanish of the empty
workspace on the return. Gated: `ls-gfx-panes` PASS 48 s, one attempt.

**What the E2E CANNOT witness, stated so it is not mistaken for coverage:**
the authority axis. Refusal needs either a non-session principal or a session
hosting nothing, and the battery is michael and hosts a tile -- it can
construct neither. W-1b's "an undeclared client is refused" control was
DELETED rather than left to pass for the wrong reason.

Ground truth: `layout_cmd`'s `workspace` arm and `actor_may_switch` in
`usr/tapestryd/src/server.rs`; the leg in `usr/tapestry-battery/src/main.rs`;
the expect arms in `tools/interactive/ls-gfx-panes.exp`; and `halcyon
workspace <n>` in `usr/halcyon/src/{lib,main}.rs`, which needed no new channel
because the tool's own `/srv/tapestry` conn is already `Session(principal)`.

## The workspace round: one P0 and the guard that was only ever in the carve (2026-09-15, HALCYON-WORKSPACES round 1)

The first adversarial round over the whole W arc closed **DIRTY -- 1 P0 / 3 P1
/ 2 P2 / 2 P3**. Every finding below is fixed and sabotage-measured in both
directions (each fix reverted alone, its test run, the file restored and
md5-verified). The round ran on the **Opus-5 fallback tier**: Fable 5.1 died on
its first call to credit exhaustion, and a round is never skipped for want of
Fable.

**The one sentence that explains four of the findings.** `slot_of_id` is
global BY DESIGN -- pane ids address panes in every workspace, and W-1a chose
that deliberately so `pane/` readdir and `live_ids` remain resource and
addressability facts. The consequence nobody drew at the time: **every verb
that resolves an id must decide for itself whether a foreign-workspace target
is legal.** Before this round `in_active_root` had exactly TWO non-test call
sites, and both were carves. Not one verb used it. W-1a F2 had fixed what got
DRAWN and left what could be REACHED.

- **F1 [P0] -- `close()` on an inactive root was a no-op that still reported
  the surfaces released.** `close_inner`'s root arm tested `slot ==
  self.root()`, the ACTIVE root, so an inactive workspace's root fell through
  to the parentless early return -- after `collect_surfaces` had already
  filled the out-parameter. `retire` discards the return value (`let _ =
  self.layout.close(leaf)`) and `mint` takes the first free surface slot, so
  the leaf went on naming an index that was handed to the next client: another
  principal's surface, composed and given the keyboard inside the first
  principal's pane. `subtree_hosted` also stayed non-empty forever, so the
  workspace could never be reaped. This is the EXACT INVERSE of the W-1a
  defect, where the same arm was too BROAD and freed the whole pool -- both
  from `self.root()` silently meaning "active". The arm now keys on
  `workspace_of_root(slot)`, and an inactive root's collapse updates THAT
  workspace's remembered focus.
- **F2 [P1] -- the focus side-effects crossed workspaces.** `focus`,
  `zoom_toggle` (which calls `focus`) and `split` (which assigns
  `self.focused` directly) all took a global slot. Beyond keys routed to an
  invisible tile, `host_for` places the next surface at `self.focused`, so the
  NEXT CLIENT was hosted into the dormant workspace. `Layout::focus` is now a
  refusing chokepoint, with the setter guarded too. Note `split` moves focus
  in **two** places -- same-mode parents FLATTEN, different-mode NEST -- and
  guarding one is not a property of the function; that is the W-1a F2 shape
  recurring inside the fix for W-1a F2.
- **F3 [P1] -- `Workspace.focused` stored a SLOT.** `alloc` hands out the
  first FREE slot, so a pane created in another workspace could land on the
  remembered slot and pass the `is_leaf` restore guard as a genuinely live
  leaf. The field now stores a pane ID -- monotonic, never reused, so a dead
  remembered focus resolves to nothing, which is exactly the fallback wanted.
- **F4 [P1] -- `move_focused_to_workspace` detached before its last
  allocation**, so an exhausted pane table orphaned the leaf: parentless, in
  no tree, still hosting its surface, un-reapable, and still addressable by
  id. `move_dir` already had the ordering right. Every pane the move needs is
  now allocated before any mutation, with rollback.
- **F7 [P3] -- `reap_session_empties`'s root arm** had the same
  `self.root()`-means-active confusion; it uses `is_workspace_root` now.
- **S5 [P2] -- the vanish rule freed RESERVED leaves.** It tested only for
  hosted surfaces, so a workspace holding nothing but a half-built restore
  skeleton -- empty leaves stamped with `creator_conn` by H-4d precisely so
  the session's own compositor cannot fill them mid-build -- read as empty and
  was destroyed. `subtree_reserved` now guards it.
- **S2 [P2] -- `tab` mutated with no authority check on one path.** The check
  sat INSIDE `if let Some(anc) = tab_ancestor(focused)`, so a focused leaf
  with no tab ancestor skipped authority entirely and still reached
  `unzoom()`. It was the only arm of `layout_cmd` reaching a mutation with no
  authority predicate on any path, and `Actor::Client(0)` -- denied by every
  other predicate in the file -- could cancel another principal's zoom. With
  no ancestor there is nothing to cycle, so the arm now returns Ok(()) first.

**Coverage gap, stated rather than implied**: `server.rs` has no test module,
so S2 and F7 carry NO inline test and are witnessed by reasoning and the
interactive gates only.

**Still open**: F8 [P3] `split_fits` / `min_size` walk from the ACTIVE root, so
a hypothetical leaf in another workspace is never encountered and the minima
check passes vacuously -- a dormant split is unbounded. Bounded in consequence
by the dormancy net. And S4 [P2], an operator design fork: the vanish rule
RENUMBERS surviving workspaces, because a workspace's identity is its vector
index.

## Workspace numbers became identities (2026-09-15, S4)

Operator-ratified after round 1 surfaced it. Scripture landed first
(`5eae48f5`), then this.

**What was wrong.** A workspace's identity was its position in
`Layout.workspaces`. `reap_empty_workspaces` removes by index, so dropping an
empty MIDDLE workspace shifted every higher one down: the user's tiles stayed
alive but Super+3 no longer reached them -- it made a fresh empty workspace
instead. Both cited precedents refuse that. i3 treats workspace numbers as
NAMES rather than positions; tmux keeps stable numbers with gaps
(`renumber-windows` is opt-in and off by default).

**As built.** `Workspace` carries `number: u8` (1..=`MAX_WORKSPACES`) and the
vector is kept SORTED ASCENDING by it; the set is sparse, so 1, 3, 4 is an
ordinary state. `active` stays an internal INDEX -- positions are the right
thing for the carve and the painters, numbers are the right thing for identity
and labels -- with `active_number()` exposing the identity and
`workspace_numbers()` the list.

`ensure_workspace(n) -> Option<usize>` is the ONE find-or-create, and it exists
as one function because the subtle part is local to it: a sorted set means a
create INSERTS rather than pushes, and **an insert at or below `active` shifts
the active index**, which must move with it or the seat silently changes
workspace under the user. `switch_workspace` and `move_focused_to_workspace`
both route through it and both read `self.active` AFTER the call for that
reason. The move judges its empty-tile refusal BEFORE ensuring the target --
but that closed only ONE of the two doors, and this paragraph asserted the
whole claim until round 2 measured it (see the round-2 section below, F4).

**The retired rule, and why it was wrong twice over.** "Only the next free
number may be made" existed to keep a DENSE vector hole-free -- a property of
the representation, not of the design -- and it was attributed to i3, which
creates workspace 5 on Super+5 whether or not 2, 3 and 4 exist. So the ratified
choice made the switch SIMPLER: `n` goes straight through from the chord and
from the `layout` verb, with no index conversion and no skip check. The bound
is still `MAX_WORKSPACES` = 9, which the digit row enforces on its own, and
`ensure_workspace` states the count bound explicitly rather than leaving it as
an inference from uniqueness.

**The header is a format change on the ratified channel.** `workspaces N
active K` became `workspaces <ascending,csv,of,numbers> active <number>`. A
count cannot label a gapped set: a bar told "3" cannot know whether that means
1,2,3 or 1,3,4. The count is the list's length, so nothing is lost, and an
older reader fails CLOSED (the list does not parse as an integer).

**Coverage note.** `creating_a_lower_number_keeps_the_seat_where_it_was` is the
only test that reaches the index-shift line: every other workspace test creates
in ascending order, so without it that line is unexercised and a sabotage there
does not fire. `server.rs` still has no test module, so the `layout_cmd` arm
and the chord arms are witnessed by the battery and the gates only.

## The workspace round 2: a round-1 fix that disabled the vanish rule (2026-09-15, HALCYON-WORKSPACES round 2)

Round 1 closed DIRTY (a P0 returned), so the project's re-audit rule owed a
round aimed at THE FIXES. It found **1 P0 / 1 P1 / 1 P2 / 4 P3**, and the P0
was created by a round-1 fix -- which is the outcome that rule exists to
catch. Tier: OPUS fallback (Fable 5.1 credit-exhausted), so family diversity
was forfeit and context independence was the whole of what the round bought.

**F2 (P0) -- S5 made the vanish rule unreachable for any workspace a session
had split in.** Round 1's S5 taught `reap_empty_workspaces` to respect a
placement reservation by adding `&& !self.subtree_reserved(r)`, and
`subtree_reserved` keys on `creator_conn != 0`. Nothing cleared that field
when the leaf it reserved was FILLED, or when the root it sat on COLLAPSED --
`host_for`, `host_into` and `close_inner`'s root arm each cleared
`claim_token` and left it standing. The rail's SPLIT H stamps the splitting
conn (H-4d), which for a session is halcyond's own conn, alive as long as the
session. So: split a workspace, fill both tiles, close them, switch away --
and the workspace never vanishes again, for the rest of the session. Ratified
scripture silently stopped firing, and up to 9 roots stayed pinned out of
`MAX_PANES` = 32.

Fixed by ending the reservation where its purpose is served: cleared in
`host_for`'s fill arm, in `host_into`, and in `close_inner`'s root-collapse
reset (which already resets kind, status, claim, weight, dividers and
separator -- the stamp simply was not on that list).

**Why the battery could not see it.** The gate never issues a `split` VERB,
so its roots keep `creator_conn == 0` and vanish normally. The chord split
path does not stamp `creator_conn` either. Only the verb path -- the rail
button, `halcyon layout restore`, the tile menu -- arms it.

**A measurement worth keeping.** The end-to-end vanish test covers the host
clear and the collapse clear TOGETHER: reverting either ONE alone left it
green, because along that path the other still lifts the reservation. A
property with no per-site witness is shape, not bound, so each site now has
its own test (`filling_a_reserved_leaf_spends_its_reservation` and
`a_collapsed_root_drops_its_reservation`), and both fire.

**F1 (P1) -- `move_dir` grafted a pane out of a dormant workspace.** Round 1
closed the cross-workspace class at the FOCUS chokepoint; `move_dir` is a
STRUCTURAL verb taking a caller-supplied slot, and its root-wrap branch reads
`self.root()` -- the ACTIVE root -- unconditionally. A `move` verb naming a
dormant pane (reachable: `slot_of_id` is global by design, and the ownership
check passes for a principal that owns the subtree) detached it, wrapped the
ACTIVE root in a fresh container beside it, and re-seated the active
workspace onto that container. Now guarded by `in_active_root`, matching
`focus`'s precedent; teaching the wrap to re-seat the pane's OWN workspace
root would be a new feature, not a fix.

**F3 (P2) -- the move freed a RESERVED skeleton root.** `reap_empty_workspaces`
was taught to respect a reservation; `move_focused_to_workspace` was not. It
judged "placeholder" on emptiness alone, so an arriving tile ran
`free_subtree` over a restore tool's reserved skeleton and the tool's later
`create claim=` found nothing. The conjunct is now `&& !subtree_reserved`.

**F4 (P3) -- and the correction to the S4 section above.** A refused move
could still strand a freshly-minted empty workspace: the empty-tile check is
judged before the ensure, but the two ALLOCATION refusals sit after it. Fixed
by REORDERING rather than unwinding -- a newly-created workspace's root is
always an empty placeholder, so `pre_container` can only fail for a workspace
that already existed, which makes "ensure created it, then the leaf alloc
failed" the single strand window; hoisting that alloc above the ensure closes
it by construction. The stranded workspace was self-healing (the next reap
drops it), which is why it is P3 -- but the commit body and this dossier both
asserted an invariant the code did not hold, and that is the part worth
recording.

**Coverage.** tapestryd lib 65 (was 59): six new tests, every fix
sabotage-measured in isolation with `pane.rs` restored byte-identical.
`server.rs` still has no test module, so `layout_cmd`'s workspace arm, the
chord arms and `reap_session_empties` remain witnessed by the gates alone.

## The workspace round 3: the streak broke, and a witness that could not witness (2026-09-15, round 3)

Round 2 closed DIRTY, so a third round was owed on ITS fixes. Result:
**0 P0 / 0 P1 / 1 P2 / 4 P3** -- the two-round run of "the previous round's fix
is the next round's P0" is **broken**; no P0 could be constructed against
`move_focused_to_workspace`'s reordering or `move_dir`'s new refusal. The round
also WITHDREW three of its own draft findings on re-derivation, including one
that had asserted an arithmetic difference between `len.max(1) as u8` and
`(len as u8).max(1)` and then found both yield the same value.

**F1 [P2] -- the P0's third clear site had no witness, and the close said it
did.** Round 2 cleared `creator_conn` at THREE sites (`host_for`, `host_into`,
`close_inner`) and wrote TWO isolating tests, while its own commit body read
"each site got its own isolating test and BOTH now fire". The word "both" for
three sites was the tell, and nobody re-read it. CONFIRMED BY MEASUREMENT
before fixing: reverting the `host_for` clear left all 65 tests green. It
matters because `host_for` is the GENERAL production fill path -- the
claim-less create and a claimed create whose `host_into` failed both land
there. A third witness now exists and fires.

**A VALUE'S WITNESS MUST BE ABSOLUTE.** Every bound assertion in `pane.rs` was
phrased `MAX_WORKSPACES as u8 + 1`, i.e. RELATIVE to the constant -- so
lowering the constant moves the goalpost with it and no test can notice.
Measured: setting the shared bound to 8 left the entire tapestryd suite green
while halcyond's went red. `the_ratified_bound_is_nine_workspaces` now pins the
value absolutely, which is simultaneously the only proof this crate reads the
SHARED definition rather than a private copy that merely agrees today.

**F5 [P3]** -- the move allocated its replacement leaf before validating `n`,
so an out-of-range number allocated a pane, rolled it back, and burned a
monotonic id for a move that was never legal. Range check hoisted above the
alloc. Its witness had to compare two identically-built layouts' probe ids,
because the refusal ALREADY returned false before the fix: the burned id is the
only observable, so asserting the refusal would have been a check that cannot
fail.

**F2 [P3], recorded rather than hidden** -- the round-2 root-collapse clear has
a cost. Any peer may close an EMPTY leaf (`subtree_surfaces` is empty, so the
ownership walk's `.all()` is vacuously true, which the server does
deliberately), so a peer closing a reserved skeleton root now lets that
workspace VANISH where it used to persist. Accepted: the pre-existing
`claim_token = None` on the same arm already destroyed the tool's placement,
and a stale claim degrades to focus placement rather than failing. Noted in the
arm's comment.

**Coverage.** tapestryd lib 68 (was 65). Every round-3 fix sabotage-measured in
isolation, `pane.rs` and `libhalcyon/layout.rs` restored byte-identical.

## F8: the minima judged the ACTIVE root in both directions (2026-09-15)

Tracked from the workspace round 1, carried through rounds 2 and 3, fixed
here. `split_fits`, `min_size`, `min_fits` and `fits_after` all walked from
`self.root()` -- the ACTIVE root -- so a mutation in a DORMANT workspace was
measured against a tree it does not live in. `min_size_hyp` never encountered
the hypothetical leaf, the walk returned the active tree's ordinary minima,
and the check passed VACUOUSLY: a dormant split was unbounded.

**Reachable by verb, not hypothetical.** Most callers pass `self.focused`,
which `Layout::focus` chokepoints to the active root, so they were never the
problem. Two caller-supplied paths were: the `split` verb (`server.rs`, gated
on ownership rather than on the active root) and the `mode` verb through
`fits_after(|l| l.set_mode(slot, mode))` -- and `set_mode` carries no
active-root guard of its own. Round 2's F1 guard had already closed the third,
`move_dir`.

**The fix is per-workspace, and F8 is on record as NOT a one-liner for a
reason.** Widening the check to "every root must fit" is the tempting
one-liner and is wrong in the other direction: a dormant workspace already past
its minima -- a layout restored onto a smaller display -- would freeze the
workspace the user is actually looking at. So 5.2's "already past its minima
stays mutable" rule is preserved PER ROOT, and only a workspace that FIT before
and does not after is a refusal.

As built: a new `top_of(slot)` returns the parentless ancestor (no such helper
existed anywhere in the crate -- measured); `split_fits` walks from
`self.top_of(slot)`; `min_fits` became `min_fits_root(root)`; and `fits_after`
compares each workspace's fit before and after, keyed by NUMBER rather than
index, because a mutation may create or vanish a workspace and S4 made the
number the identity while the index shifts under an insert.

**The measurement that makes the inverse control a guard.** Three sabotages,
all fired: restoring `self.root()` in `split_fits`; restoring the
active-root-only `fits_after`; and -- the one that matters --
IMPLEMENTING THE WRONG FIX, the every-root widening, which fails
`a_dormant_overflow_does_not_freeze_the_active_workspace`. Without that third
sabotage the inverse control would be decoration; with it, the test
discriminates the over-correction and not merely the absence of a fix.

tapestryd lib 71 (was 68). `pane.rs` restored byte-identical after each.


## The effects the compositor paints, and why there is ONE blur (2026-09-15, I-8b-2)

Some of section 10's effects cannot be painted by the client whose surface
they decorate, and that is forced by the compose model rather than chosen. A
drop shadow at (0,20) blur 55 lies OUTSIDE its card; a card is a `Role::Menu`
surface; and `compose_cpu`'s 1:1 arm is a raw `copy_nonoverlapping` with no
alpha, so a surface cannot carry transparent margin and its own cartoon can
never reach those pixels. The compositor therefore paints them -- which keeps
section 10's "two executor ops carry them" literally true, because the
compositor RUNS the ops.

**tapestryd depends on `cartoon` for exactly this** (operator-ratified
2026-09-15; the scripture commit is `a861ca2b`). The alternative was a second
box blur written here, and a second implementation of a bounded resource is
the shape that produced three HALCYON-WORKSPACES defects -- a guard on one of
two carves, a field cleared on set but not on reset, a pairing kept on write
but not on clear. The second implementation is always the one nobody
sabotages. `paint_cartoon` builds a `&mut [u32]` over the screen at stride
`gpu.width` and hands it to the same executor halcyond paints with;
`alloc_screen` maps `dw*dh*4` rounded UP to a page, so the slice is inside the
mapping, and the executor clamps every write to the clip.

**The glow is CLIPPED TO THE TRACK, and the reason is 4.5.9.** A blur of
radius 10 wants to spread past the 7 px track onto the neighbouring panes, but
those are client pixels: on the GPU-composed path the screen buffer holds none
of them, and on the CPU path it mirrors them. A spreading glow would therefore
look different on the two paths, which is the one thing GPU-DESIGN 4.5.9
forbids. The tighter glow is the cost of staying inside what the compositor
owns, and it is a deliberate deviation from the source's spread rather than an
oversight.

**The DECISION lives in `pane.rs`, not here.** `server.rs` is not in this
crate's lib (the lib is `chords` / `keymap` / `pane`), so a rule
decided in `paint_track` would have no host witness at all -- the same trap
that left `chords.rs`'s four tests dormant for the crate's life. So
`pane::track_glow` is a pure verdict over scalars, in the shape
`admit_status_bar` established, and `paint_track` only executes it. Its four
witnesses cover the positive, the three states that must NOT glow, the scale
following the same `ipx` the metrics take, and -- written in from the start --
that the colour is section 10's LITERAL and not the `amber` token.

**The drag state is threaded EXPLICITLY to both callers.** `paint_track` has
exactly two (the structural walk and `repaint_track`), and both already hold
`(cid, idx)` and call `track_ink`, the one discriminator. `track_dragged` is
its sibling rather than an inference from the ink, because 9.2 paints the
dragged rule `amber` and a painter reading the state back out of the colour
would key an effect on a token. A token is not a state.

**`menu_effect_region`, and the census that decided how it wired in
(I-8b-3).** *SUPERSEDED TWICE on 2026-09-16 -- finally by "Nothing freezes"
below, where no effect region is stored at all. Earlier that day: the region is now the WHOLE DISPLAY and
`MenuState::heal_rect` is gone -- see "The backdrop covers the display" below.
The census that follows still holds and is why the separate field survived.*
The pure rule that says which display region a placed card's
EFFECTS cover -- the card united with its drop shadow's reach, clamped to the
display -- takes the REQUESTED blur radius rather than the clamped one,
because the executor only ever clamps DOWN: the region is then always a
superset of what is painted, and the asymmetry is the point (over-healing
costs work; under-healing leaves a ring of un-healed backdrop after dismiss).
Its arithmetic is i64 because `Rect` is u32 and a card at the origin grown by
a radius would wrap.

The census is recorded because conflating its three roles IS the defect.
`MenuState` is built in exactly ONE place and `self.menu` is written in three.
Its `m.rect` readers serve THREE roles: the HEAL sites, which must cover the
effect region -- `menu_place`'s old-region heal, `menu_dismiss`'s fallback,
and `retire`, which captures it into a local and is the path EVERY dismiss
actually takes; the COMPOSE/PLACE sites, which must NOT grow, since
`menu_reassert` maps screen pixels into the weave by `inter.x - m.rect.x` and
`surface_target` places the card; and the HIT TEST sites, which must not grow
either, or a click on the SHADOW counts as a click on the card. So the effect
region is a SEPARATE field: one for what is painted, one for what the surface
is. All three heal sites now read `MenuState::heal_rect()`; none of the other
five readers was touched.

**The effects are painted ONCE, and the ring is push-suppressed (section 10
as amended at `b62a761b`, operator-answered).** *The ring is the whole display
since 2026-09-16, and the dismiss no longer heals through `menu_heal` -- see
below; the once-only argument here is unchanged.* An effect BLENDS against the
destination, so unlike `menu_reassert`'s opaque `copy_nonoverlapping` it is
not safe to repeat -- and `screen_flush_rect` provably re-asserts one region
twice, once directly and once through the `screen_push` of its own return.
Re-applying per push would darken what the previous push already darkened;
tracking which writes carry fresh scene pixels would need a signal threaded
through all SEVEN functions that write the screen buffer
(`blit_composed_pixels`, `fill_rect`, `menu_heal`'s local fill,
`paint_borders`, `paint_cartoon`, `paint_strips`, `compose_cpu`) -- the
"N defended sites need N witnesses" hazard, which this dossier already
records as stated and not closed.

So idempotency is obtained by EXCLUDING writes rather than tracking them.
`menu_paint_effects` blends the backdrop and shadow once, at placement, after
the reconcile that repainted the scene beneath them, and pushes the region
through `screen_push_raw` -- the transport half, which exists precisely
because `screen_push` is the thing that withholds that region. From then
until the dismiss, `pane::menu_push_allowed` splits every push and every
flush into the parts outside `fx` plus the card's own rect. The buffer
beneath may drift as clients present; the DISPLAY keeps the effected pixels;
`menu_heal` reconciles both at dismiss. **The card's rect is re-admitted, and
that is what makes this safe rather than merely cheap**: `menu_reassert` has
just copied the card back opaquely, so any effect applied twice underneath it
is provably invisible.

The visible cost is stated rather than discovered: a program repainting behind
a placed modal is hidden until dismiss -- a terminal scrolling behind a dialog
freezes. At `BACKDROP_ALPHA` 184/255 the scene contributes about 28 % of each
pixel, so a frozen frame differs from a live one only faintly. This is rio's
save-under answer fitted to a damage-driven compositor; the modern
per-frame-reblur answer (KWin, Hyprland, `NSVisualEffectView`) is idempotent
for free only because those compositors re-composite the whole frame each
vsync, which is a frame model tapestryd deliberately does not have.

**`bars_around` moved here from `server.rs`** and gained its first host
witnesses in the process: it had lived as an associated fn in the bin for its
whole life, where tapestryd's lib -- `chords`/`keymap`/`pane` -- could
not reach it. `menu_push_allowed` is built on it rather than beside it, and
its two existing callers (the floor under a cropped client, the heal under a
dismissed menu) now have witnesses they never had.

**What the host tests cannot reach.** The two-caller threading is bin-side and
so has no unit witness; the guest gate `ls-halcyon-session-instrument` does
drive a real divider drag (press the track, `divider drag start`, a 100 px
drag, `divider drag end ... release`), which exercises `paint_cartoon` on real
drag frames -- but no leg reads sub-pixel ink, so the gate witnesses that the
path RUNS, never that the glow LOOKS right. That gap is stated, not closed.

## The backdrop covers the display, the scene is rebuilt at dismiss, and a stack's members are tiles (2026-09-16, the operator's hands-on fixes)

*The backdrop half is SUPERSEDED the same afternoon: nothing freezes, a menu
takes only its shadow, and the card and its effects are laid on at upload --
see "Nothing freezes" below. The stack half stands.*

The operator drove the I-8 demo image by hand and found what seventeen green
gate legs could not, because every leg reads logs and none reads ink. Two of
the five issues land here; the scripture is `c065ec06` + `4257a4ab`.

**The backdrop was a hard-edged dark RECTANGLE, by construction.**
`menu_effect_region` sized the effect region from the card's shadow reach --
`CARD_SHADOW_BLUR` 80 at 200 %, about 160 px, plus `dy` -- and
`menu_paint_effects` darkened that region uniformly at `BACKDROP_ALPHA` while
the scene outside stayed untouched. A straight edge was the only possible
result; the kit's `dialog::backdrop` covers the viewport and so has none.
`pane::menu_effect_region(card, disp_w, disp_h)` now returns the display (the
card and the display non-degenerate), and `menu_fx_for` passes the geometry
only. The consequences, each handled rather than inherited:

- **Push admission is the card alone.** `menu_push_allowed(r, fx = display,
  card)` has no bars left, so the whole scene behind a modal is FROZEN on the
  display until the dismiss. The function stays general in `fx`, with a
  witness at a sub-display region so its generic contract cannot rot.
- **The structural flush freezes too.** `screen_flush_full` uploaded the
  whole buffer unconditionally, so a structural repaint under a standing card
  (a tile closing, a `comp_repaint_pending` tick) would have un-dimmed the
  whole screen for the rest of the modal's life. It now routes through
  `menu_push_allowed` whenever a card with effects stands on a display that is
  ALREADY `Composed`. Entering `Composed` is the exception, and it must be:
  the screen resource is not yet what the display shows, so it goes up whole
  before `set_scanout` binds it.
- **A display mode change dismisses the card.** `change_mode` swaps in a fresh,
  zeroed screen; a frozen upload onto it would show nothing but the card, and
  `fx` would name the old geometry. So `change_mode` calls
  `menu_dismiss("mode")` first, after the mode has been judged (by `set_mode`
  for a size asked for, by the fit for a host's) and before the new screen is
  built -- a modal ends there as it ends a divider drag.
- **Effects are only ever laid over a REBUILT scene.** `menu_paint_effects`
  starts with `scene_restore()`. Two reasons, both measured from the code
  rather than supposed: on a MOVE (the same surface placed again) the buffer
  still holds the previous placement's effects, and blending over them is the
  double-darkening the once-only rule exists to prevent -- the old code healed
  the old ring first, but the heal's own pushes were suppressed by the NEW
  placement and client pixels under it stayed dimmed; and on the GPU composed
  path the buffer holds no client pixels at all. After the paint the card is
  copied back (`menu_reassert` over the region), so a moved card stays crisp
  instead of arriving dimmed until its owner's next present.

**The dismiss REBUILDS rather than heals.** `menu_heal`'s repaint +
same-size CONFIGURE, run display-wide, would fill every header and both rails
with their resting ground and leave every tile dimmed until its client
re-presented: a whole-screen blink on every dismiss, exactly where the
backdrop had been. The scripture had refused a display-sized heal for that
flash; the reversal accepted the COST, and the mechanism is what keeps the
flash out. `menu_heal_placement(m)` is now the one decision all three dismiss
sites take (`retire`'s tail, `menu_dismiss`'s fallback, `menu_place`'s move):
a placement WITHOUT effects (legacy, `fx` empty) heals its card's rect through
`menu_heal` exactly as before; one WITH effects runs `menu_restore`:

1. `scene_restore()` rebuilds the screen BUFFER from retained state, uploading
   nothing: `paint_chrome`, then `restore_surface(n)` for every visible hosted
   surface (backgrounded ones skipped, as the pre-fill skips them), then for
   every visible chrome surface -- headers, rails, the bar -- except the menu.
2. `screen_flush_full()` uploads the display in ONE push (`self.menu` is
   already `None`, so nothing is withheld).
3. Only the surfaces the rebuild could NOT reproduce get the redraw
   CONFIGURE; a wedged one retires, as in `menu_heal`.

`restore_surface(n)` composes `n`'s shown slot at its current target and
answers whether that reproduced the frame. It refuses a GL adoption (the frame
is host-side), a held slot (test-mode HOLD stays unshown, as `release`
promises), and a surface with no shown slot or weave; an accumulator
(`patchwork`, #56) is composed anyway, as the structural pre-fill always did,
but reported owed. Why a shown slot is a WHOLE frame: a client honouring the
buffer-age contract repaints each slot over the union of the damage since
that slot's age (GPU-DESIGN 4.5.8b), so its last presented slot is its last
frame, never a fragment. `prefill_from_shown` now calls `restore_surface` too,
byte-identical in behaviour -- one implementation of "what can be recomposed".

**Cost, measured on the host.** The backdrop's blur over a 2560x1664 display
took 144 ms at the 200 % radius under cartoon's per-tap sum; cartoon's
`blur_line` now runs its window and takes ~32 ms (see [[sub-cartoon]]). A
placement is rebuild + blur + tint + one full upload; a dismiss is rebuild +
one full upload. Neither is per frame.

**A stack's members are TILES (HALCYON-INSTRUMENT 6.1 and invariant 9).** When
the operator ran `tyr-quake` in a stacked tile, `host_for` chose `SplitH` from
the tile's aspect and nested a split INSIDE the stack slot; `place_frame` never
modelled a container member, so the group got a blank header, its own tiles
re-numbered from 01, and on collapse the carve never descended -- the tiles
vanished (hidden, not lost: `focus` reveals a container's first leaf, but only
Super+Tab reached it, and macOS had taken that). The rule is enforced at the
three places a container can enter a stack, all in `Layout`, Instrument only
(the legacy i3 tree is unchanged, and each witness uses legacy as its
one-variable control):

- **`split_target(leaf, mode)`**, consulted by `split` itself so no caller can
  bypass it: a split mode on a tile of a `Stacked` / `Tabbed` container acts on
  the STACK -- the new pane lands beside it, flattening into the stack's parent
  when that parent already has the mode, nesting otherwise; the kit's
  `splitFocused` replaces the whole pane the same way. The stack's own mode
  joins it. The OTHER stack-like mode has no target (`None`). The walk climbs
  while the parent is stack-like, so even a pre-rule tree splits beside its
  outermost stack. The pane verb takes all four modes (`split <id>
  h|v|stacked|tabbed`, vote M111; `Mode::of_split_arg`) and answers `E_INVAL`
  where there is no target; the last two are how a restore grows a stack at a
  size where its tiles' row does not fit.
- **`nofocus`** (`split <id> <mode> nofocus`, `create W H nofocus`; operator,
  2026-12-29) places the new leaf and moves no focus: `split_for` and `host_with`
  with `takes_focus` false. Each container stays open on the child it was open on,
  also when the new leaf comes before that one. An EMPTY leaf that has the focus
  still takes the surface, as `create` alone would, and keeps the focus. Beside any
  role but content the word is E_INVAL, as `claim=` is. A client can only leave the
  keys where they are with it. Witnesses:
  `a_quiet_surface_and_a_quiet_split_leave_the_keys_where_they_are`,
  `a_quiet_split_before_the_open_child_leaves_it_open`,
  `a_quiet_surface_takes_an_empty_leaf_that_has_the_focus`.
- **`host_for`** joins a stacked tile's stack (`stack_parent_mode`) before it
  considers an aspect split, and refuses the host like a full pane table when
  the join does not fit the minima.
- **`set_mode`** refuses a stack-like mode on a target holding a container
  child (`stacking_refused`) -- the one path left once splits and windows no
  longer nest: from the welcome layout with its right pane split, Super+S on
  the LEFT tile would make the right-hand split a stack member. The chord says
  so (`chord mode refused: a stack holds only tiles`), since `set_mode`
  refuses silently; the `mode` verb answers `E_INVAL` (a shape the tree does
  not admit), not the minima's `E_NOMEM`.

`split_fits` judges the node `split` will actually split, or a check and its
mutation would disagree about which node grows; `min_size_hyp` gained the
container-target arm (the stack's own minimum beside a new leaf along the
axis) and the flatten branch's base became the node's own minimum rather than
a tile's. Both are pinned absolutely: a root stack of three nests [stack / new]
at 153 + 7 + 88 = 248 (the leaf-level nest the check used to judge would say
282), and [a / stack(b, c)] split V flattens to 88 + 121 + 88 + 14 = 311 (a
tile's minimum there would say 278 -- width cannot pin this, a stack is as
narrow as a tile).

**Super+N -- `ChordAction::NewTile`, `new-tile`.** A new empty tile in the
focused pane: `new_tile_mode` is the tile's stack's own mode when it is a tile
of one (the newcomer joins), else `Stacked` (a lone tile becomes a stack of
two). The session fills the leaf with a shell exactly as it fills a split's:
the chord and Super+H / Super+V now share `chord_split`, which stamps the new
leaf's owner so the session can mint its claim (KT-1.5d-3). The keyboard
reference lists it from the `chords` file like every other row.

**Witnesses** (tapestryd lib 93, +6): `a_split_on_a_stacked_tile_splits_the_whole_stack`,
`a_window_from_a_stacked_tile_joins_the_stack` (its legacy control IS the
operator's defect), `stacking_a_group_that_holds_a_split_is_refused`,
`a_new_tile_joins_its_stack_or_makes_one`,
`no_mutation_builds_a_container_inside_a_stack` (EIGHT attempts on fresh trees
-- both split modes, both stack modes, a host, a new tile, a move, stacking
the root -- each asserting that the tree changed iff the attempt succeeded, so
a no-op cannot satisfy the walk, and the legacy control shows the walk can
fail), `a_split_on_a_stack_is_judged_on_the_stack`; and for the backdrop
`the_effect_region_is_the_whole_display`, `while_a_card_stands_only_the_card_is_pushed`,
`push_admission_is_general_in_the_region`. Sabotage-measured SEPARATELY, each
failing its named witnesses and restored byte-identical: no redirect in
`split_target` (3 fail), no join in `host_for` (1), no refusal in `set_mode`
(2), no container-target arm (1), the flatten base back to a tile's (1).

**What no host test reaches.** `scene_restore`, `restore_surface`,
`menu_restore`, the frozen `screen_flush_full`, `set_mode`'s dismiss and the
`NewTile` chord arm are bin-side -- the standing "N defended sites need N
witnesses" gap, stated. The guest gate places and dismisses menus, so the
paths RUN on live frames; no leg reads ink, so whether the dismiss leaves the
screen exact is a thing a person verifies, and the operator's re-check is that
person.

## Nothing freezes: the card and its effects are laid on at UPLOAD (2026-09-16, section 10 revised again)

The operator drove the full-viewport build and found the frozen, darkened
screen "too dramatic for a menu -- it feels like a SAK episode". The kit
agreed all along: `.theme-menu` carries `box-shadow: 0 20px 55px
rgba(0,0,0,.32)` and nothing else, and `dialog::backdrop` reaches only a
`<dialog>` opened with `showModal()` -- the help card. Scripture `2147d618`
decided two classes and NO freeze; this section is the as-built mechanism, and
it supersedes the frozen-scene design in both of the sections above.

**The class travels as one word.** `menu place <id> <x> <y> [dialog]`, parsed
by the pure `pane::menu_place_args` (a bare placement is `MenuClass::Menu`;
`dialog` is `MenuClass::Dialog`; any other fourth word, or a fifth, is
`E_INVAL`). halcyond's `summon` appends the word for `Model::Dialog` and
`Model::Help`. `MenuState` is `{n, gen, rect, class, reach}` -- `fx`,
`heal_rect` and the suppression are gone. The placed line
(`tapestryd: menu N placed at X,Y WxH`) is byte-identical, because
`ls-halcyon.exp` anchors a line end right after the size; the class is said on
its own test-mode line, `tapestryd: menu N class dialog`.

**The effects are the kit's two, not one.** `pane::menu_effects(card, class,
instrument, pct, disp_w, disp_h)`: a menu takes `MENU_SHADOW` (black .32, dy
20, blur 55) and NO backdrop, with `region` = the displaced card grown by the
CLAMPED radius (`min(radius, cartoon::GLOW_RADIUS_MAX)`), on the display; a
dialog takes `DIALOG_SHADOW` (.35, dy 24, blur 80) and the backdrop (rgb 3,4,4
at 184/255, blur 3), with `region` = the display. The one-shadow collapse is
undone -- it existed only because the compositor could not tell the cards
apart. `pane::effect_cartoons` builds the two lists the compositor runs (the
backdrop's `Blur` alone; then `RectAlpha` + `Glow`), so the host witness
exercises the very ops the bin executes.

**The mechanism: the buffer is the clean scene, ALWAYS.** Neither the card nor
an effect is ever stored in the screen buffer. Every device-visible step goes
through ONE function, `upload(r, carve_gl)` (`screen_push`,
`screen_flush_full`, and `screen_flush_rect` under a card all route there),
and where `r` meets what the card can change, `pane::overlay_plan` says what
to do:

1. `touch` = `r` ∩ the hull of `region` and the card's rect -- the pixels the
   card or an effect can change;
2. `save` = `touch` grown by the backdrop blur's clamped radius, on the
   display (just `touch` for a menu, whose blends read nothing but their own
   pixel);
3. SAVE `save` into the scratch, run the `Blur` under clip `save`, the blends
   under clip `touch`, lay the card over `r` (`menu_compose_card`, which was
   `menu_reassert` and now writes only between a save and its restore),
   TRANSFER `r`, and RESTORE `save`.

An upload with more than `pane::save_rows` to touch, 128 up to 2730 pixels of width and 72 at 3840, goes in bands from the top down
(`pane::overlay_bands`): each band has a plan of its own and takes
the three steps by itself, and one flush of `r` follows the last. That shows
what `r` would as a whole because the plan is exact for ANY rectangle (below);
`an_upload_in_bands_shows_what_it_would_whole` is the witness, and
`the_bands_of_an_upload_are_all_of_it_and_fit_the_scratch` holds the bands to
the scratch at every width.

So an effect is never applied twice -- by construction, not by excluding
writes -- programs behind a menu or a dialog keep drawing, and a dismiss has
nothing to heal. **`menu_unplaced(m)`** is the one step all three dismiss sites
take (`retire`'s tail, `menu_dismiss`'s fallback, and a move in `menu_place`):
upload `m.reach` ∪ the current reach, plainly. No repaint, no redraw request,
no blink. `scene_restore`, `menu_restore`, `menu_heal`, `menu_heal_placement`,
`menu_paint_effects`, `menu_fx_for`, `screen_push_raw`, `pane::menu_effect_region`
and `pane::menu_push_allowed` are deleted; `restore_surface` stays (the
structural pre-fill and `restore_under` use it).

**Why the blur is EXACT on a piece of the display.** A pixel's box window
reaches the radius either way, and the vertical pass reads horizontal results
no further than the radius above or below, each of which read no further
across -- so every tap of a pixel in `touch` lies in `save`, and where `save`
meets the display's edge both runs clip the window identically. Witnessed, not
assumed: cartoon's `a_blur_clipped_to_the_grown_target_is_exact_inside_the_target`
(400 random fields, op rects overhanging the field, radii past the cap) with a
control that an UNGROWN clip is inexact; and the end-to-end
`an_upload_shows_exactly_the_whole_display_overlay` here.

**Why the card must not be stored either.** A dialog's backdrop blur next to
the card reads the pixels UNDER the card. With the card in the buffer, those
are card pixels, and the card's ground bleeds a few pixels out into the dim --
the kit blurs the page behind the dialog, never the dialog. Keeping the card
out of the buffer is what leaves the scene there to read, and it is also what
makes the legacy card's dismiss a plain upload instead of `menu_heal`'s
repaint and redraw fan.

**The menu's own present composes NOTHING into the buffer.**
`blit_composed_pixels` returns the clip for the placed menu without composing,
and the caller's push lays the card from its shown slot. `menu_card_shown`
gives `Rect::ZERO` while the card has no frame yet, so the effects are laid
where it will stand rather than leaving a hole (halcyond places, THEN paints).

**The save scratch is not the heap.** It was built when tapestryd's global
allocator, `ThylaAlloc`, was a fixed 4 MiB heap and a dialog's full-display
save at 2560x1664 is 17 MiB, so a `Vec` save would have failed silently for
exactly the class that needs it. Since B-1c the heap grows
([[sub-thyla-heap]]), and the region stays. `fx_save` is as large as one band's
save can be, the display's width by `save_rows` and twice the widest blur
(`pane::save_scratch_bytes`), and never more than 2 MiB up to 7000 pixels of width: the attach is one run of memory, and a larger
one may not be had while much is free (`the_scratch_is_one_block_at_any_width`). It is attached at the first card, again for a wider display, and whole at
once (`t_burrow_attach`): a card there is no memory for is refused, and no save
meets a fault that finds none, which would end the compositor. Until
2026-12-25 it was a lazy region of the display's size that kept whatever one
dialog had touched, up to 31.6 MiB (S29-513). If the attach fails, the upload
lays nothing on (nothing it wrote could be taken off) and says so once.

**The GPU composed path.** The overlay is laid over BUFFER pixels, and there
the buffer does not hold what the GPU composed. Three rules close it, all
stated in the code at the site:

- **A surface under a standing card composes the CPU way** (`under_card(n)`
  gates the slot path's `gpu_path`), so its pixels are in the buffer while the
  card stands; the menu is under its own card by definition.
- **The placement recomposes what lies under the new reach**
  (`restore_under`, GPU path only: hosted content then chrome, from shown
  slots, for every `restorable` surface); the unrestorable get the redraw
  CONFIGURE. `screen_flush_rect` under a card does the same for its region
  before `upload` (no CONFIGURE there, or a GL client would be asked to redraw
  on every frame).
- **A GL BLIT stays a blit and shows UNAFFECTED**, as scripture states: its
  frame has no guest pixels. `bo_blit_arm(g)` is now the ONE statement of that
  arm's condition -- the present dispatch routes by it and `gl_blit_holes`
  carves by it -- and `upload` transfers `r` minus those placements (flushing
  all of `r`), except where the card itself stands on one. On a dismiss or a
  move, `heal_gl_under` asks the GL surfaces under the old card to redraw,
  since the card's pixels over a host-side frame cannot come back from
  anywhere else. A HOLD released after a card was placed, and a latch between
  a blit and its readback, show their region unaffected or stale until the
  surface's next present -- stated, not handled.

**A defect found on the way, fixed here: `floor_bars_around` never reached
the display.** It filled the bars around a re-placed client and then called
`screen_flush_rect(c)`, which FLUSHES without transferring -- on both paths --
so the #56 latch flip's floor (A-F4 of the H-arc round-1 audit, `839a966f`)
never showed; the stale scaled projection stayed until the next structural
repaint. It now pushes each bar.

**Witnesses** (tapestryd lib **96**: 8 removed with the frozen design, 11 added):
`menu_place_takes_an_optional_dialog_word`, `rect_union_is_the_hull_and_ignores_empties`
(`rect_union` moved here from the bin), `grow_clamped_grows_then_clips_to_the_display`,
`subtract_rects_covers_exactly_what_the_holes_leave` (pixel by pixel: no gap,
no overlap, no spill), `a_menu_carries_only_the_theme_menus_shadow`,
`a_dialog_carries_the_backdrop_and_the_help_cards_shadow` (with the paint
ORDER pinned, since the upload witness builds its reference from the same
lists and cannot see a swap), `the_card_effects_scale_but_the_reach_keeps_the_clamp`,
`card_effects_are_instrument_only_and_refuse_degenerates`,
`a_menus_region_holds_every_pixel_its_shadow_paints` (the dismiss re-uploads
the region, so a painted pixel outside it would outlive the menu),
`an_overlay_plan_touches_only_what_the_card_or_an_effect_can_change`, and THE
witness, `an_upload_shows_exactly_the_whole_display_overlay`: random scenes and
cards, both classes at 100 % and 200 %, legacy card-only, a card with no frame
yet, ~160 upload rects each including the whole field, corner pixels and rects
straddling the card's edge -- every uploaded pixel equals laying the overlay
over the WHOLE display, and after the restore the buffer is the scene
everywhere. **Sabotage-measured, each alone and restored byte-identical**: the
save not grown by the blur (2 fail), grown ONE short (2), the reach from the
unclamped radius (3), the reach not grown (4), a second class word accepted
(1), a subtraction by the unclipped hole (1), the grow not clipped at the far
edge (1), a union that counts an empty rect (2), a touch that ignores the card
(2), the old one-shadow collapse (2).

**What no host test reaches.** `upload`, `fx_save_take` / `fx_save_restore`,
`menu_place`, `menu_unplaced`, `restore_under`, `heal_gl_under`, the forced CPU
route and the menu's present arm are bin-side. The pure plan and the op lists
they execute are witnessed; that the bin runs them in that order under those
clips is the "N defended sites need N witnesses" gap, stated. The GPU composed
path has no gate on this host (the operator's image and every local gate run
the 2D screen).

## Every detach below 4 GiB was refused -- the leak, the identity rule, and the mapping window (2026-09-16)

**The finding (measured, not inferred).** The I-8 review's F1 witness is a
600-move divider drag in one QMP session (`ls-halcyon-instrument`'s churn leg).
It failed before any fix, and not on F1: `t_dma_create_weave` returned -1 after
about 133 relayouts. A temporary kernel probe (never committed) measured the
cause:
- at the failure, 415 DMA objects were live of 461 created, 13631 pages were
  free with nothing above order 6, and tapestryd held 22 handles;
- `created - live` held at exactly **46** from the first Halcyon surface on, so
  no DMA object was freed in the whole session;
- a second probe showed the client's clunk-unmap working (`unmap_rc=0`, leaving
  `hc=0 mc=1`) and tapestryd's detach NEVER reaching `detach_one_locked`.

`detach_args_check` refused every vaddr below `EXEC_USER_BURROW_BASE`, and
tapestryd has placed its maps at `0x0240_0000`+ since G-3a, discarding each
`t_burrow_detach` result. So every weave generation, the screen buffer, every
Warp BO, ring and probe page kept its pages until tapestryd exited. The Warp
audit F4 fix ("`t_burrow_detach` before `t_close`, else up to 64 MiB leaks")
had never taken effect for the same reason.

**The kernel rule (operator-ratified; scripture `0fbeaf3c`).**
`SYS_BURROW_DETACH` admits a DMA- or MMIO-backed VMA wherever it was placed
(ARCH 6.5; [[sub-kernel-vma]]).

**The compositor side.**
- `detach_or_say` checks every detach and says a refusal ("its pages stay
  mapped"). A silent `t_burrow_detach` is what hid this.
- `map_in_window` takes an address from `Comp.va` and gives it back when the map
  is refused. It does not ask where the object lies (2026-12-28): lictor imports
  it and is told for itself, and on a board whose devices reach only a part of
  the memory nobody is told where a surface lies. So the segment list, its
  slices per slot and the detach behind a list that failed are gone from here.
- `window_unmap(win, va, size, what)` frees the range only after a successful
  detach. A refused range stays out of circulation, since handing it out again
  would steer the next map into a refusal.
- The six bump sites and every release site go through them: the closures in
  `warp_probe_res_kind` / `wbo_create` and the static `wring_teardown` /
  `wbo_retire` / `warp_probe_undo_guest` take `&mut VaWindow`.
- The effect save scratch is kernel-placed (an attach in the burrow window),
  so it uses `detach_or_say` and never touches the window; so does the hostmem
  ring detach in `gpu.rs`.
- The test-mode drag-end gauge reports `va.live()` / `va.peak()`.

**The witness.** The churn leg reads `/ctl/memory`'s `free:` before and after,
and fails on:
- any `tapestryd: detach ... refused` line;
- a mapping-window peak above an eighth of the window;
- more than 8192 pages not returned by a drag that ends where it started.

Measured after the cure: 410680 -> 417752 free pages, live 16 MiB, peak 28 MiB
of 2011 MiB, 600 console relayouts, kernel suite 1527/1527. Sabotage-measured
(each alone, restored):
- the kernel identity arm off fails the two new kernel tests (1525/1527, boot
  extinct);
- the arm admitting ANON fails the window-confined control (1526/1527);
- tapestryd skipping its detaches fails the window peak (764 MB after 60 moves);
- tapestryd keeping its weave handles fails the page check (181512 pages after
  60 moves, window unchanged).

**The I-8 review's P3s, dispositioned with the fix:**
- **F2 (fixed):** `fx_save_ensure` decides at `menu_place` -- no scratch, the
  placement is refused `E_NOMEM` before anything changes, so a grab never stands
  over an invisible card. The say names what is dropped.
- **F3 (fixed):** `restore_under` calls `restore_surface` for every surface under
  the area and owes a redraw on `false`, so a patchwork slot is composed rather
  than skipped. The dead `restorable` is gone; its soundness argument moved to
  `restore_surface`.
- **F4 (fixed):** `apply_theme` / `apply_scale` dismiss a standing card first, as
  `set_mode` and the chord path do.
- **F5 (fixed):** `menu_place`'s wedged-owner early return still uploads a move's
  old placement.
- **F6 (fixed):** `menu place` charges `layout_verb_budget`.
- **F8 (fixed):** `heal_gl_under` judges the placement rect, the one
  `gl_blit_holes` carves.
- **F7 (documented, not fixed):** under a dialog on the GPU composed path, the
  backdrop blur within its clamped radius beside a GL blit hole reads the hole's
  stale buffer bytes, a 3-6 px halo around a GL surface. No gate reaches it.

**What no host test reaches.** `server.rs` is bin-only. The F2-F6/F8 fixes and
the window wiring are witnessed by the gates, not host tests; the window itself
is host-tested in `va.rs` (7 tests, including a 20000-frame drag).

## Polled input and shared PCI lines

`InputDev` still suppresses event-queue notifications; its claimed PCI function
now also starts electrically quiet under the kernel's POLLED default. A pending
configuration ISR can no longer assert the shared wire. GPU completion uses a
function-bound endpoint: initial arm, ticket wait, drain/ISR acknowledgement,
device barrier, then explicit completion. EAGAIN keeps the source masked and
WAIT supplies a delayed retry. Warden grants BDF authority without raw IRQs.
[[sub-kernel-pci-irq]] owns the protocol. GPU config/control/cursor queues
select one readback-verified MSI-X vector through `PciIrq::for_virtio`, with
initialization rollback before INTx fallback. Only INTx paths read ISR.

Gpu Drop resets before endpoint/mapping/DMA field destruction. Fenced-lane DMA
allocation failure after DRIVER_OK also resets before the earlier ring unwinds.
Shared-INTx Instrument runs pass three times on HVF; MSI-X runs
pass twice on HVF. The live Instrument workspace was inspected at 1280x800.
Both synchronous waits and the asynchronous serve-loop pump now drain the
used ring and complete the interrupt ticket. Idle queues still service a
notification for work already retired by spin polling. Each asynchronous pass
uses one bounded wait and leaves cooldown tickets for a later pass, so it
cannot spin on shared-line retries. Live verification passes on ITS/TCG (176 seconds) and on GICv3/TCG with
ITS disabled (174 seconds). The latter samples sound stable at 190 deliveries
while GPU advances 309 -> 339 over eight seconds, with no retries/cooldowns.
The full controller/mode/SMP matrix remains open. This work is not yet in main.

## Native pointer (HI-0)

The compositor resolves live hover, menu ownership and divider dragging at the
frame boundary, then sends changed shape/scale/position through Lictor. It never
paints over a stale CPU mirror of accelerated content or restores saved pointer
background pixels. Preferences live in surface incarnations and vanish with
them. A seat generation change invalidates the last-sent pointer state because
Lictor hid it during the trusted episode. A refused update is retried after
`CURSOR_RETRY_MS`, never latched: a cursor stall behind a client's readback comes
back by itself. A refusal also forgets the last-sent state, since a stalled command's
outcome is unknown. The portable cursor raster lives in
[[sub-libhalcyon]]; VirtIO queue ownership and exclusion live in [[sub-lictor]].

HI-0 runtime checkpoint (2026-09-24): `ls-halcyon-pointer` passes on QEMU/KVM
with the 2D and VirGL/EGL backends at 1280x800, scale 100. Actual VNC cursor
planes show five shapes, edge clipping, divider selection and owner retirement;
the SAK plane is fully transparent and the cursor returns after restoration.
Raw fixture interiors remain byte-exact before and after pointer changes.
This qualifies those composed paths, not bare-metal Pi or direct scanout.

## A backgrounded leaf is transparent to a newcomer's share and to a move (2026-09-28)

F2 (above) took a backgrounded leaf out of the carve's division (i) and made
it transparent to a session's structural ops (ii): ownership, `tab_cycle`,
`visible_strips`, the Tab arm; the divider tracks (`divide_of`) and the
minima later followed the same rule. Two structural ops never did, and a
session's root row always holds the console renderer's leaf -- first,
weight 1, `backgrounded hidden` in the dump -- beside its tiles.

- **The newcomer's share.** `sibling_mean` averaged every child. A drag or a
  double-click makes the divided children's weights their pixel extents
  (`set_pair_extents` re-weights `divide_of` only), so after one the console
  leaf's 1 sat in the mean beside two extents of ~634: Super+H's newcomer took
  423 and 313 px against 471 and 470 (the manual chunk's device run, captured
  with `cat /dev/tapestry/layout` in a tile). The mean is now taken over
  `divide_list`'s children, the set the carve divides -- all of them when
  every one is backgrounded, the F2 rule. It serves both newcomers: `split`'s
  flatten and `move_dir`'s pull-out.
- **The move's neighbour.** `move_dir` swapped with the raw adjacent child.
  Super+Shift+Left on the row's first tile traded places with the console
  leaf -- the epoch moved, the screen did not -- and afterwards a move
  between the tiles on either side of it was a dead press. The neighbour is
  now the nearest sibling that is not backgrounded; none in that direction
  is the edge, which escalates exactly as before.

Nothing changes where no row mixes backgrounded and shown children: a
session-less display has an empty backgrounded set, and a dormant workspace
is uniformly backgrounded (`stamp_bg_subtree`), so `divide_list` is the
identity on it and the mean is unchanged, while `move_dir` refuses a dormant
slot outright. Pinned by three host tests on the device's tree (a
backgrounded first leaf, a drag and an equalise):
`a_newcomer_is_not_shortchanged_by_a_backgrounded_sibling`,
`a_tile_moved_into_a_row_is_not_shortchanged_by_a_backgrounded_sibling` and
`a_move_never_trades_places_with_a_backgrounded_sibling`, each red on the old
code (423 where the share is 634; the edge move returned true); and by two
controls for the arms those three never reach, each red under a sabotage
that breaks only that arm: `an_all_backgrounded_container_still_shares_by_the_mean`
(the dormant workspace) and `a_move_steps_over_a_backgrounded_container_too`.

The class reached halcyond as well ([[sub-halcyond]]): its stack facts and its
RESET planner read the dump's rows without the `backgrounded` token, so a
root row stacked by Super+S numbered its shown tiles 02 and 03, counted 3 for
the final-tile rule (the last shown tile's close box closed it, and with it
the session), and planned a RESET focus on the console leaf, which the
compositor refuses. Scripture:
HALCYON-INSTRUMENT 5.2 (the mean over the divided siblings) and TAPESTRY.md
(d) Move (the nearest sibling that is not backgrounded).

**An empty tab among several keeps its header row** (2026-09-29, the manual
chunk's round 3, F3; pre-existing). HALCYON-INSTRUMENT 14.6 makes a lone
EMPTY leaf the N = 0 pane: no header row, its `tagbar` the whole interior
(the placard's surface). The Tab arm hands `place_frame` the open tab alone,
so an EMPTY open tab of several took the placard's geometry, while halcyond,
which judges the placard on the stack's shown count, minted a header and
painted it across the whole pane. `place_frame` now takes `members`, how many
tiles the container shows as its own (the Leaf arm 1, the Stack and Tab arms
the shown members), and the exception applies only at one. Pinned by
`an_empty_tab_among_several_keeps_a_header_row`, with its control one
variable away (the other tab backgrounded, the container shows one member
and its empty tab IS the placard); both arms red under sabotage.

## A workspace minted under a session is the session's (2026-09-29)

HALCYON-WORKSPACES makes the workspaces under a session the SESSION's, but
the tree minted every workspace root with owner 0, the environment's:
`ensure_workspace` allocates a bare empty leaf, and neither the Super+N chord
nor the `workspace` verb stamped it. An empty leaf's owner is its recorded
one (H-4b-2), and both of a session's authorities over an empty leaf ask it:
the chrome bind (`chrome_bind_admitted`, `pane_owner == chrome_owner`) and
the placement claim (`Session(p)` mints only on a leaf whose owner is `p`).
So on a session's new workspace halcyond's placard create was E_PERM --
`halcyond: chrome for pane 12 failed Create` in the manual chunk's device
run -- and the empty pane showed neither the placard nor its Open shell. The
chord split had the same hole once (KT-1.5d-3, above).

Every root the tree mints for a workspace now records an owner its caller
names. `switch_workspace(n, owner)` and `move_focused_to_workspace(n, owner)`
pass it to `ensure_workspace`, which stamps the new root; the move also
stamps the fresh empty root it leaves behind when the tile it moves was its
workspace's root. The compositor names `Comp::workspace_owner()`: the
declared session's principal (`session_conns`), else 0, read at each mint and
never stored, so a root minted after the logout reap -- which hands a
session's empty workspace roots back to 0 -- is the environment's again. A
workspace that already exists is found, never re-stamped.

The stamp gives the declared session over a workspace root exactly what it
holds over an empty leaf it split itself: the placard's bind and the claim.
There is one declared session per display, and a root minted with none
declared stays the environment's. Pinned by
`a_workspace_minted_under_a_session_is_the_sessions` (with the no-session
control and the found-not-re-stamped arm) and
`the_root_a_move_leaves_behind_is_the_sessions` (with the environment's
control), each red when its stamp is removed.

The stamp alone made the next defect: halcyond fills every empty leaf the
session owns and has not closed (its spawn plan, claim-gated), so a new
workspace filled itself with a shell and never stayed empty to vanish -- the
i3 rule `ls-halcyon-session-instrument` asserts. A new workspace's root is
therefore a fresh pane, which halcyond fills only when the session asks for
it (the next section; [[sub-halcyond]]).

## A workspace keeps its last pane; fresh panes; the departure (2026-09-29)

Fable round 4 on the Operator's Manual chunk found three defects in how a
session's workspaces end. Closing workspace 1's last session tile while
workspace 2 held tiles left `[console]` as workspace 1's root: a framed pane
whose header bind halcyond was refused, with the focus left on the
backgrounded console leaf (the reconcile's re-home looked only for a visible
session leaf), so the keys went to the hidden console renderer and a chord
split there minted owner-0 panes (F3). A logout from a workspace other than
the console's left the login prompt on a dormant workspace: nothing switched
at the departure, the active workspace's empty root was carved, and the keys
were dropped for want of a focused surface; Super+Shift+N could also move the
console leaf itself (F1). A takeover of an idle declaration kept the old
principal's stamps on its empty panes (F5).

`Pane.fresh` marks an EMPTY leaf the tree made so a workspace has a pane:
`ensure_workspace`'s new root, the pane a move leaves (`pre_fresh`), the pane
a close keeps. Only hosting (`host_for` into the focused leaf, `host_into`),
`close_inner`'s root arm and `ask_fresh` clear it; a split leaves the target
as it was. The dump prints ` fresh` after ` backgrounded` and before
` hidden` (TAPESTRY 18.5), and halcyond fills a fresh pane only when asked
([[sub-halcyond]]).

`Layout::keeps_place(slot, seat, system)` is the keep rule: the pane at `slot`
stays when a surface of the declared seat is hosted outside its subtree (the
session goes on) and every other leaf of its workspace hosts a system surface
(`rest_unusable`: a root, or `[console, tile]`). The compositor's
`close_or_keep` asks it at both close sites (retire's pane side and the
`close` verb), with the seat read from `session_conns`, and never while the
seat's own conn is torn down: `teardown_conn` is set around `retire_conn`'s
loop, because the declaration stays until after the retires, so a departing
seat's tiles close outright; another conn's teardown keeps a pane like any
close. `keep_as_fresh` empties the
kept pane IN PLACE under a NEW id (from `id_seq`; None when the id space is
spent, and the caller closes instead), keeping its parent, index and weight:
halcyond's `closed` set would refuse a Super+N ask on the old id, and no id
is ever reused. The kept pane is the pane `alloc` makes, less its id, place
and share: `keep_as_fresh` resets `role`, `focusable` and `backgrounded`
(the departed program's `role` file could leave `nofocus`, which
`neighbor_dir` skips), and `close_inner`'s root arm resets `role`,
`focusable` and the stale tag (round 5, F2). The seat's last tile of all still closes outright, and the
session ends. The chord move passes `keep_place` from the same
`rest_unusable`, and `move_focused_to_workspace` refuses a backgrounded leaf.
The move hands the focus on as a close does: to the tile the container it left
opens next, so a stack's own tile and never one the stack keeps closed. The
reconcile's re-home falls back to the first leaf of the active root that is not
backgrounded. Both ask `first_unbackgrounded_leaf`, which takes each container's
open child first.

Every change of the focus now goes through one function, `set_focus`, which opens each
container above the tile on it. Two more ways to a closed tile ended with that: a
workspace entered at the tile that was moved there, and then stacked (Super+S), opened
on the other tile; and a `split` of a tile its tab keeps closed left the tab as it was.
A tile pulled out of a stack from before the open one also moved what the stack was
open on. A host test runs random verbs under both profiles and asks, after each,
whether every container above the focused tile is open on it.

Super+N under a session on a fresh pane asks (`ask_fresh`): the mark clears
and nothing splits. No geometry changed, so the compositor fans the
TEV_LAYOUT itself. Under the legacy profile, which has no placard, it is the
only ask.

The departure, `session_departed` (the seat's conn closes, or `session off`),
closes the fresh panes and makes the workspace holding the console renderer's
leaf the active one; the reap drops the others. It says nothing, even in test
builds: `login` prints its prompt as it runs, and UART lines from two writers
can tear. The takeover re-stamps the old principal's empty leaves to the
newcomer (`restamp_empties`).

Pinned by `a_fresh_pane_is_the_compositors_until_a_tile_takes_it`,
`a_restore_onto_a_new_workspace_leaves_no_fresh_pane`,
`a_move_keeps_the_last_usable_pane_in_place`,
`a_move_refuses_the_backgrounded_console_leaf`,
`a_kept_pane_is_emptied_in_place_under_a_new_id`,
`asking_for_a_fresh_pane_clears_it_once`,
`a_takeover_restamps_only_the_old_seats_empty_panes`,
`a_pane_is_kept_only_as_its_workspaces_last_while_the_session_goes_on` and
`a_kept_or_collapsed_pane_is_the_one_alloc_makes`, each
red under a sabotage of its hunk; on the device, `ls-halcyon-manual` legs 16
and 17a-17c.

## The session's layout notice outlives the surface that carried it (2026-09-29)

A surface takes its undelivered events with it, and the session's TEV_LAYOUT
rides one surface (`session_notify_surface`, the lowest slot the seat owns).
`retire(n)` therefore re-sends a TEV_LAYOUT, through `notify_session_layout`,
to the seat's next surface when n's queue still held one -- except while n's
own conn is torn down, whose every surface is going while `login` prints its
prompt (a line there could tear it). Test builds say `tapestryd: surface N
retired holding the session's layout notice -- re-sent`. The client half, for
a notice already delivered, is the ring's hint ([[sub-libtapestry]],
[[sub-halcyond]]). The arm has not yet fired on the device -- on the manual
chunk's run 14 the client hint carried every notice -- and `server.rs` has no
host harness, so it is verified by reading (the chunk's round 5).

## A GPU stall takes no composition verdict (2026-10-29, GPU-DESIGN 4.5.15)

The composition health tick (`comp_health_tick`, GPU-DESIGN 4.5.12) fails
closed: an errored step latches GPU composition OFF for the boot. Since vote
29 a GPU command that misses its 500 ms deadline stalls the engine, and every
request during the stall fails at once, so a stall used to cost GPU
composition for the boot although it says nothing about the compositor's
context (OPEN-BUGS 2026-10-29T06:39Z).

The tick now snapshots the stall count the proxy last adopted (`Gpu::stalls`,
with `Gpu::engine`, both from the broker's per-reply `Stats`, an error reply
included) and reads a failure against them with `failure_cause`
([[sub-lictor]]):
- a stall began during the tick, or the engine is still stalled: no verdict.
  The tick returns false, so that present is composed by the CPU, and since a
  failure leaves nothing pending the next tick issues a fresh copy. The first
  such tick says `composition health step met a GPU stall -- no verdict,
  re-verifying`; the first verified read after it says `compositor ctx
  verified after a GPU stall -- GPU composition stays ON`. The global ctl's
  `composed-gpu-stalls N` counts the health copies that met a stall;
- the engine is dead: the latch, said as `the GPU engine is dead`;
- otherwise the latch, as before (`compositor ctx latched: health copy failed
  after a composition blit`).

A verdict read after a stall is still sound. A copy whose own submission
stalled is never read, because its tick failed and nothing stayed pending. A
copy submitted on time and read after an unrelated stall executed before the
read, because the readback waits on it. The synchronous copy that witnesses a
surface import (`comp_ctx_health`) reads its failure the same way, and its
SKIPPED line names the cause. It shares the tick's bookkeeping
(`comp_health_no_verdict`, `comp_health_verified`): its stall is counted and
leaves the outcome unknown, and its success is a verification. The import is
not retried, though, so a stall that meets it costs that generation its GPU
path (OPEN-BUGS 2026-10-29T10:39Z).

Bring-up gets the same reading through `stall_retried`. Each of these steps
runs once and used to fail for the boot:
- the compositor context's create (`ensure_comp_ctx`);
- the comp-attach witness pair and the comp-health pair, whose pages, like those of the
  convention probe, are weaves (`Comp::probe_pages`, S29-706): as GPU buffers a full pool
  refused them, and the compositor drew by CPU for the rest of its life;
- the blit-convention probe build, its seed transfer and each convention
  attempt (`conv_attempt`). Each attempt runs on a throwaway context, and an id
  is spent only by a create that made a context or that a stall may have made
  one with. So a standing stall's refused tries reuse one id. Past
  `CONV_PROBE_CTX_SPAN` ids the attempt fails closed. That span is derived:
  `CONV_PROBE_ATTEMPTS` (four classes, each `BLIT_VARIANTS` plus a
  confirmation) times one plus `BRINGUP_STALL_RETRIES`. A static assert keeps
  it under the venus band.
A step that a stall failed runs again. While the stall stands it retries every
`STALL_POLL_MS` (50), since the broker answers revived or dead within 30 s.
After a stall that began and revived inside the step, it retries at most
`BRINGUP_STALL_RETRIES` (3) times, then fails closed. The first stall says
`<step> met a GPU stall -- no verdict, retrying`, and the success after it says
`<step> verified after a GPU stall`. The context's retry destroys before it
re-creates, because lictor keeps the reservation of a create a stall failed.
So does a convention attempt whose throwaway create a stall failed. A probe
resource whose create a stall failed is unreffed as if made, and a failed
context attach is detached too, since lictor links before the device answers. A
step begun while the engine reads stalled counts as stalled whatever its parked
cleanup read afterwards, so a revival absorbed by a cleanup cannot pass for the
device's answer. The one residue is a throwaway destroy that itself stalls: the
host may still destroy that context, but lictor's entry stays retiring for the
boot, at most one per attempt. This was measured on the GL host: a real
501 ms stall met the `slot S plain` probe step, and the prober settled `S CPU`
for the boot (OPEN-BUGS 2026-10-29T11:39Z).

The witness is `tools/warp-host.sh composed-stall` on the GL host: the GL leg
of `composed-screen.exp` with `thylacine.test-latch-dead`, armed now before
any bring-up GPU step. tapestryd aims three connection-bound stall shots
here (`Gpu::test_stall_shot`, each sent just before its step, whose first request
it rides; the display's binds take theirs the same way, "The display follows its
host"): at the compositor ctx create, at the `slot S`
convention class's first attempt, and, once GPU composition runs, at the next
health issue, whose first command then retires past its deadline. The broker revives the engine inside that same
request, so the reply reads live and the moved stall count alone carries the
stall; a shot its command never fired says `stall shot LOST`, which the
checker forbids. `tools/warp/composed-stall-verdict.py` asks the
transcript for each bring-up leg (aimed, injected, retried, verified), for a
conventions line with no CPU class, and for the health-step chain (aimed,
injected, no verdict, revived, verified), with no latch line, and the
scenario's 9/9 pixels through the 3D screen.

## Made-up motion ends at the mouse's (2026-11-12)

A tablet says where the pointer is, so the motion a program is handed for it
(`TEV_PTR_REL`, the mouse-look stream) is made up: the difference between two
of its positions that follow each other. Until 2026-11-12 that meant the
tablet's last position whatever had happened since, on the reasoning that
each device's motion is counted in its own frame. That is right for a stylus
and a mouse in two hands, and wrong for one pointer moved through both
devices, which is what a frontend that captures the pointer does
(`macrunner/app`): it sends the captured motion through the mouse, and when
it lets go it sends positions again, from where the mouse left the pointer.
The first of those was counted from the position before the capture, and
the focused program was handed all of the captured motion a second time.

The base is `motion::AbsBase`, in the lib, where the host tests run it. A
position with no base is a place and makes no motion, and `ptr_move_rel`
forgets the base, so the position that follows motion from the mouse is a
place again. The cost falls on two devices that really are two: one report's
worth of the stylus's motion at each turn from the mouse to it. The
difference is taken wide and clamped; the subtraction it replaces could
overflow on positions no display has.

The base also carries the size of the screen its position is a pixel of.
The tablet's drain scales a position by the mode of the moment (`main.rs`,
the tablet arm) and `set_mode` leaves the base alone, so the first position
after a change of mode was counted from a pixel of the old screen: a
pointer that had not moved handed the focused program a jump (640,400 of
1280x800 becomes 1280,800 of 2560x1600). A position on a screen of another
size is a place now. This one is older than the capture and was read in
the code, not seen in a guest; a frontend that sets the guest's mode from
its window's size reaches it once a resize.

Nor does the base outlive a trusted-path episode. While Lictor has the seat
for one it gathers nothing for the compositor, so the first position after
it was counted from the last one before it, and the focused program was
handed, as one motion, the pointer's whole way over the trusted screen:
input of an episode, which reaches no program. `seat_resumed` forgets the
base, and the pass reaches it from a reading of the seat.

A reading is the seat's generation and phase, and the rule for one is
`epoch::SeatEpoch`, in the lib, where the host tests run it: a phase that
is not 0 is an episode that is on; phase 0 is a seat that has come back,
told once, when its generation is one the pass has not dealt with, or when
a phase that was not 0 has been read since the pass last dealt with one,
whatever the generation. The broker
answers a reading alone (`SeatState`) and with every drain of an input
device, in the reply that carries the events and from the one thread that
gathers them (sub-lictor, "A drain is answered with the seat it is of").
So a drain's events are of the seat its reply tells, and the pass deals
with the reading (`Tapestryd::seat_read`) before it hands any of them on:
for a seat that has come back it puts its state down first
(`interaction_suspend`, the modifiers, `seat_resumed`), and what a drain
brings while an episode is on is handed to no program and the pass starts
again. The seat is asked alone on SEAT news, and a reading comes with
every drain, which runs on INPUT news; while the last reading was of an
episode (`SeatEpoch::away`) the pass waits on the news watch. Under test-mode the return is said: `tapestryd: seat back
generation=N`.

Until 2026-11-13 the pass asked the seat and then drained, and asked again
before each pointer drain that followed a stage which had handled an event,
because a pass can wait out a whole episode inside a request Lictor parks
while the seat is taken (a chord's `reconcile`, a retirement from
`key_event`). Asking and draining are two requests, neither of which the
broker ever parks, and an episode that began and ended between them, with
the compositor's thread kept off the processor for as long, handed the
program the way across it. Where the askings stood was also an argument
about which stages can wait, and a new stage would have voided it unseen.
Now the case of an episode inside a pass is the ordinary case read at
another drain: the same function, called on the same kind of reply.

The rule's second half does not wait for a generation. What a drain brings
at a phase that is not 0 is handed to no program, and it can be the
stream's own word for a loss: a chord the kernel refuses moves no
generation, and Lictor answers it with `SYN_DROPPED` in the keyboard's next
reply. Lictor can be read at such a phase after a refusal: a chord refused
in the restore's tail (`drain_episode_tail`, after the RESTORED or FAILED
adopt, with no status read after it in that turn) leaves its local phase 4,
and that turn's replies carry `(generation, 4, [SYN_DROPPED])` (sub-lictor,
"A drain is answered with the seat it is of"). The compositor does not stand
on either way. Having
handed a drain to nobody, it puts its state down when the phase is 0 again,
which is what the word would have had it do (`seat_resumed` is what
`SYN_DROPPED` runs). Until 2026-11-13 the rule read a return only off a
generation that had moved, and its host test pinned that, with a comment
that the stream would say what was lost; the stream's word is in the reply
that was dropped. Host tests (4) and ten mutants (`emut2.py`); no guest
reaches it, because no lever makes the broker answer a drain at a failed
phase.

`tools/interactive/ls-graphical-sak-pointer.exp` puts the pointer down
twice, moves it over the trusted screen, and after the episode reads every
line of a fixture (`tapestry-battery --rel-watch`, which says every motion
and marks every Enter it is handed) in order: two positions before any key,
and the first thing said must be the second's motion, 160 0; then an Enter,
which must be the fixture's first mark; then its exit, with nothing between.
The positions come before the key because of what the first guest run's
control showed (2026-11-13, `bothwalls`: a broker that keeps an episode's
input, and a compositor that hands a drain's events on during one). Nothing
was handed on while the episode was on. The kept Enter and the kept
position were handed on with the first events after the seat's return,
before anything pressed or moved after it; the control's log has that
order, and the pass was not traced further. The scenario as first written
pressed its own Enter first, read the kept Enter's mark as that one, and
failed a step later on a motion of 40 0. The form that reads every line ran
green in a guest (2026-11-13, ce4243c64), and three faults baked into that
image were red at its first check after the episode, each with its own text:
the return not forgetting the position (`a motion of 680 0`), both walls down
(`the trusted screen's Enter reached the fixture`), and a broker that keeps the
pointer's events during an episode with the compositor as built (`a motion of
40 0`, counted from the trusted screen's position). Against a scripted guest
it reads as wanted in 14 cases, 12 of them faults. No scenario makes the reading that finds the seat
back a pointer drain's. Its leg during the episode is structural: in this
harness the pass sits in a request Lictor parks for the whole episode, so no
drain is read at a phase that is not 0, and the rule's `Episode` arm and
`away` have no guest witness. Lictor's first reply after the return is empty,
so the scenario's positions never come with the reading of the return, and a
pass that handed a drain's events on before reading its seat would pass it
too (round R3 F5; the scenario's header says so).

Caps Lock is Lictor's to keep and the compositor's to be told (2026-12-29): its key may be
pressed at a trusted screen, whose keys no drain brings. A batch says the lock's state as an
event, `EV_LED`/`LED_CAPSL`, before its first key and where it changes (sub-lictor), and the
pass takes it into `Mods::caps` in the stream's order; the key itself is handed on like any
other and turns nothing here. `Mods::rune` makes the letter of it, for a press and a repeat.
The seat's return and a `SYN_DROPPED` let go of the keys (`Mods::release`) and leave the lock,
which the next batch says again. The leg in `ls-gfx.exp` types letters, a sign, Shift with a
letter and the number pad around two presses of the key.

A drain the broker does not answer is said once (`tapestryd: the broker did
not answer the keyboard's drain; its input is not read`); the compositor
goes on without that device, as it did before in silence. The
keyboard's `SYN_DROPPED` reaches `seat_resumed` as well and costs the tablet
one position's motion. A dropped batch of the tablet's own keeps its motion:
the travel it lost is the person's, made for the same program, and the next
position's difference is its sum. Its buttons do not keep: a release may have
been among what was dropped, so the device's `SYN_DROPPED` lets go of every
button still held (`Comp::buttons_dropped`, the button half of
`seat_resumed`), which ends a divider drag too, and the mouse's does the same.
Until round R3 F6 only the keyboard's reset anything, and a release lost in a
pointer's dropped batch left the button held, or a divider drag taking every
motion until Escape. No guest makes a pointer's batch overflow. Both pointer
streams are read by `tapestryd::pointer` (2026-11-13). Its six host tests turn
red when either stream's `SYN_DROPPED` lets nothing go, when every frame's end
is taken for a loss, when a click is handed on before its frame's move, when a
frame split from its end moves nothing, and when a place lands past the
display (seven mutants). That a `Dropped` reaches `buttons_dropped` is one
line of the bin for each device, read and not run.

The tablet keeps each axis as the device last gave it. QEMU's virtio tablet
sends both in every frame: in 11.1.3, `ui/dbus-console.c` (the Mac app's
pointer) and `ui/cocoa.m` queue X and Y for every motion,
`hw/input/virtio-input-hid.c` forwards each without filtering, and
`virtio_input_send` hands a frame to the guest whole or, with the queue
short, drops it whole. A frame cut short by a ring boundary, a dropped batch
or an episode therefore leaves at most one place half old, and the device's
next frame replaces it. virtio-input cannot read the axes back (its
`ABS_INFO` carries the range alone), so a device that sent only the axis
that changed would need another answer; Thylacine drives no such device.

What this does not order: the loop drains the tablet and then the mouse in
each wake, so a position and motion that reach it within one wake are taken
tablet first, whatever order they happened in. Nothing keeps a capture's
last motion and the first position after it apart: a hand that moves
through the chord makes them one report of the mouse apart, which is inside
one wake (16.7 ms, and 66 ms once the loop is idle). The cost is small,
because the base is forgotten by then. The position is a place, the motion
taken after it moves the pointer off that place, and the next position puts
it right and is a place again. A script that wants them in order paces
itself.

Tests: four host tests of `AbsBase` (the first position after motion from
the mouse makes none, and the second exactly its own; a position on a
screen of another size makes none, which fails on `Some((640, 400))` with
the comparison taken out; the widest motion there is does not overflow),
and the `relturn` leg of `tapestry-battery`
under `tools/interactive/ls-gfx-panes.exp`: motion from the mouse, then two
tablet positions, and the first motion to arrive after them must be the
second position's own 160 pixels. Counted from where the leg before it
leaves the tablet, the first position would arrive as -640. The leg ran in
a guest both ways on 2026-11-12 (the gate image, HVF, one attempt each):
with `ptr_move_rel`'s `forget()` taken out the battery says `FAIL turn rel
got (-640, 0)` and the scenario is red at that leg; with it the battery
says `relturn OK 160` and the scenario is green. The trusted-path rule has
no test either way: the call is in the binary, and no scenario puts a
tablet position on each side of an episode (OPEN-BUGS 2026-11-12). The mode's
rule has its host test only: `mode W H` is the renderer's to say, so the
battery cannot change the mode, and the line of `ptr_move` that hands the
base the mode is read and compiled, not run against a change of mode.

## A press holds the pointer (2026-12-24)

The hosted surface that took a press receives the motion, the wheel and every further
press until its buttons are up (`ptr_held`, first in `ptr_route` after a placed menu,
and in `ptr_btn` before the divider tracks and click-to-focus). Before this a drag that
left its pane was told nothing, and the pane it entered was told of motion it had no
part in. There is no state of its own: `btn_owner` already says where each button's
press went, so whatever ends that record (the release, a retired slot, the
SYN_DROPPED sweep, an episode's end) ends the hold with it. `Layout::content_of`
says where the holder shows; a hidden one holds nothing, so switching tabs under a held
button leaves the pointer live, and `holds_sync`, asked at each frame tick, ends its
press. The chrome strips never
hold: a header's hover and its `x` are judged on places inside it, and a clamped place
would light the `x` for a pointer far away. A track under a held pointer does not light
(`hover_update`), and is looked at again when the button is up.

`libhalcyon::place::surface_point` turns the display point into the surface's, for a
point on it and for one on any side of it, which counts as the nearest on its edge. So
no client is handed a place outside its surface, and none is told how far away the
pointer is.

**Every press is preceded by its place** (OPEN-BUGS S29-428). `TEV_PTR_BTN` carries
none, and a client paired it with the last `TEV_PTR_MOVE` it had heard. A pane that came
under a resting pointer, because its neighbour closed or a tab was switched, had heard
none, or an old one: halcyond tested the press against a point where the pointer was
not. `ptr_btn` now sends the crossing and a MOVE before each press it delivers, a
menu's and a header's too.

**A release nobody made is told as one** (`btn_let_go`, the one place a record in
`btn_owner` ends). The holder hears `TEV_PTR_LEAVE` and then the release, when the
release is made up (`buttons_dropped`: SYN_DROPPED, a trusted episode's end) or when its
surface has no place on the screen (`surface_target`), as after a change of workspace
under a held button. That is not left until the button comes up: a drag held at the
edge of a tile went on there unseen (S29-453), so `holds_sync` makes the release and
marks the button swallowed, and its own release goes nowhere. halcyond ends the press on the LEAVE, so the release opens no menu
and selects nothing. The LEAVE used to go to chrome alone; every other client in the
tree (aurora, gallery, the SDL port) passes over a kind it does not know. A press of a
button that is on record as down means its release was lost: the old holder is let go of
in the same way, and the press goes to what is under the pointer, where it used to go to
the holder. evdev's repeat value (2) is not an edge and is not read as one
(`pointer.rs`).

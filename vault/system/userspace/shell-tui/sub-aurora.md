---
id: sub-aurora
type: sub
title: "aurora — the console renderer, and eighteen tests that could not compile"
parent: moc-userspace-shell-tui
code:
  - usr/aurora/src/lib.rs
  - usr/aurora/src/main.rs
  - usr/aurora/src/render.rs
  - usr/aurora/src/osd.rs
  - usr/aurora/src/config.rs
  - usr/aurora/Cargo.toml
audit: hard
guarded-by: [inv-i27]
validated-by: [prose, gate-interactive]
locks: []
hazards: []
abis: []
design: ["docs/AURORA.md", "docs/AURORA-CONFIG.md", "docs/HALCYON.md section 14.3"]
created: 2026-08-04
updated: 2026-12-29
---
## Compositor gone: the console re-attaches (December 15, M86 d)

When the compositor dies (`TapError::Gone` from the event stream, a reweave or
a present; COMPOSITOR-SUPERVISION section 6) aurora drops its surface at once,
before the kernel's orphan reaper takes the mapping 2 s later, and keeps
running. While no compositor is attached it waits on the console drain (or
the held-input pace) until the next try is due, drains into the terminal, and
tries on libtapestry's `Reattach` pace, bounded by the keeper's horizon (159
s). A try repeats the boot's order: the configured mode on a throwaway conn
(no compositor posted fails the try; a refusal is said and the default mode
stands), the fullscreen surface, its FRAME heartbeat, then the chords and
gaps. The new surface's size is adopted as a reweave's is: the grid is
re-derived, the terminal resized, the window size written, and the next
present is a full frame. Past the horizon aurora exits 1. A resize refused for want of memory
(`NoRoom`) leaves the console at the size it was and repaints every row; any other error on
the stream still exits as before. No host test reaches the loop; the runtime
witness is `ls-gpu-sever` with the keeper's restart leg (M86 e).

The first connect waits as long. joey may start aurora while the keeper brings a
compositor back ([[sub-stratum-boot]]), so the startup mode push and the console
surface share one `FirstConnect` ([[sub-libtapestry]]): an absence is waited out
to the horizon, a living compositor's refusals get 25 tries. Console output waits
meanwhile in the kernel's drain ring, which keeps the newest 8 KiB. A compositor
that dies under the mode push has refused nothing, so the configured mode is kept
and pushed once more; after a second death the console starts at the compositor's
default for this boot. Only a refusal by a living compositor resets the saved mode
to auto. The runtime witness of a compositor lost during the boot is
`ls-gpu-sever-boot`, and of a first connect made while no compositor is there
`ls-gpu-sever-away`, which needs the line aurora says when its first try finds nobody
("no compositor answers yet"); an absence longer than joey's own 10 s has host tests of the
pace only.

## Purpose

The console on a screen. Everything else in this area paints *into* a
terminal; aurora paints the terminal itself — it reads the byte stream
every program writes to the console, feeds it to the shared VT interpreter
([[sub-lib-vt]]) to get a cell grid, sets that grid in the system face, and
presents it as pixels through the compositor.

So it sits at the far end of the same stack: [[sub-kaua]] emits escape
sequences, [[sub-utopia-interactive]] emits a prompt, and aurora is what
turns either into something a person can see. It is an ordinary
[[sub-libtapestry]] client — the same protocol any graphical program
speaks — with two extra file descriptors that make it the console's
renderer. The byte-to-grid interpretation was extracted to [[sub-lib-vt]]
at H-2a (halcyond shares it); aurora is now that crate's host on the
console path, owning the pixel side — the atlas blit, the damage-to-present
rectangle — and the two-descriptor console role.

## Contract

Two kernel leaves define the role. `/dev/consdrain` mirrors every console
output byte — program output and line-discipline echo alike — and aurora
reads, interprets and blits it. `/dev/consfeed` is the reverse: decoded
keyboard runes enter the *existing* line discipline, so cooking, echo and
interrupt handling are unchanged and typing paints itself by coming back
around through the drain.

Both leaves are gated on the renderer role. Aurora is spawned holding it
and nothing else: the role conveys no elevation authority and no
interrupt-target authority. Kernel diagnostics stay on the serial line by
design — the screen shows the *session*.

Beyond the console it reports its cell grid as the window size, applies a
persisted configuration at startup, and offers a settings overlay bound to
one key, F10. That key is aurora's own: no program on the console gets it, not
its autorepeat either. What every other key is to a program says the table that
a tile uses too (`kaua_term::key`, [[sub-kaua-term]]): F1 to F12, Shift+Tab,
Alt with a letter (ESC and the letter) and the modifiers of the arrows among
them, since 2026-12-28.

## Mechanism

**The loop blocks on the compositor's event stream, on a ring that the
kernel's poll thread reads for** (`EventRing::connect_sqpoll`, since
2026-12-29). On an ordinary ring only a thread blocked in the submit call
fetches events, so a loop that polls gets none — the frame clock went
silent under a poll-only loop, measured. Until then aurora had an ordinary
ring and polled it, with a nap, whenever it held input: F10, a resize, a
focus and a close then waited until something was drawn or the console's
reader took the input (S29-795, `ls-gfx-held-input`). Each wake
handles its event, drains the rest, services the console drain
non-blockingly with a bounded per-pass budget, then renders and presents.

**Damage is per row, and the present rect must cover exactly what was
just rendered.** Slots rotate on every present, so presenting rows this
pass did not render would transfer stale content from an older slot. The
loop therefore renders the contiguous dirty span and presents exactly
that rectangle — and when a full frame is needed (a resize, an open
overlay) it fills, renders everything, and presents the whole surface.

**Refused input is held rather than dropped, and held input is what
bounds the wait.** The kernel's feed returns a short count when its input
ring is full — back-pressure, not an error, so the refused bytes are
still the sender's. Aurora keeps them and retries at the top of each pass:
unconditionally, because back-pressure clears when the console's *reader*
drains, which is an event aurora never sees. Deliberately one write
attempt per pass, never a retry loop, because a foreground child that
stops reading parks the input path indefinitely by design and spinning
would wedge the compositor for every other client.

**And the two halves of that had to be fixed separately.** Holding the
bytes is useless if the loop stops turning — the compositor's frame ticks
reach visible surfaces only (and only armed ones: FRAME is opt-in, TAPESTRY
18.4, and aurora arms its surface at connect, failing loudly on a refusal,
since unarmed it would render output only when a key arrived), so a
backgrounded aurora receives nothing at
all and an untimed block parks the user's keystrokes until they come
back, whereupon the bytes land in whatever the shell is doing *then*. So
the wait is bounded exactly when the queue is non-empty; an event ends it
early (`Surface::wait_event_for`). The rejected
alternative is recorded: discarding held input on unfocus would also throw
away input that was about to be delivered correctly, since focus loss also
fires while the surface stays visible.

**Over-bound loss drops the NEWEST, and the reasoning is not symmetric
with output.** The kernel's output tap drops oldest, explicitly so the
newest output — the prompt the user needs — survives. That does not
transfer to input: dropping a prefix can leave a complete but *different*
command where dropping a suffix leaves an incomplete one the shell
rejects.

**The interpretation is [[sub-lib-vt]]'s, and aurora is its host on the
console path.** The byte machine — the VT100 core, the parse-and-drop of
unknown sequences, honoured autowrap, the answered cursor-position report,
the twice-allowlisted `OSC 7770` settings channel — was extracted to the
shared crate at H-2a and is documented there. Aurora's job around it is
three-fold: feed it the drain bytes, write its `reply` queue into the feed
fd (a terminal answering on the keyboard wire), and apply its
`settings_req` lines. The aurora half of the settings threat model lives
here: an OSC-applied setting is session-scoped and **never persisted**, so a
later overlay save cannot make a console writer's cosmetic push permanent.

**A program's synchronized frame holds the paint (FL-1, AURORA.md 3).** A
program that opens a DEC mode 2026 frame (`CSI ? 2026 h`) is drawing a screen
that must not be shown half done; aurora keeps feeding the VT and holds only
its paint, with the same `vt::FrameHold` halcyond uses ([[sub-lib-vt]]). Aurora
captures no VT events, so after the drain `follow_frame` (lib.rs, host-tested)
reads the VT's state once per pass: a change in `sync_frames()` is a new frame
and opens the hold, and `sync_output()` down closes it. The count is what makes
it right: a frame that closed and a new one that opened between two passes
leave the flag up throughout, and a frame the 150 ms bound abandoned must not be
held again after every paint. While the hold says wait, a pass with a paint due
skips the render entirely and its damage stays dirty. The compositor's FRAME
tick, sent to every visible surface on every tick and not only after a present,
runs the pass again, so the close or the bound is honoured within one tick. A
successful present ends the hold (`painted()`), and a CONFIGURE cuts it: the
program redraws for a reconfigured surface anyway. A backgrounded aurora gets no
ticks, so it neither drains nor paints, which is unchanged.

## Data structures

`Vt` and `Cell` — the two cell buffers, the cursor and saved-cursor state,
the parser state machine, the live palette, the per-row damage vector, and
the two output queues — are [[sub-lib-vt]]'s. Aurora holds one `Vt` per
surface and reads its public fields to render; the resolved-colour baking
that makes a theme switch an exact remap, and the truecolour pass-through,
are that crate's.

`Metrics` pairs the cell dimensions with the atlas they came from, so a
font-size change swaps both together — a stale atlas beside new dimensions
would blit the wrong-size alpha slice.

**The cell follows the display's scale (HALCYON-SCALE 6; operator, 2026-12-29).**
`font-size` is the size at 100%. `advance_at(font, pct, w, h)` gives the largest baked
advance (`cornucopia::Atlas::scaled`) that is not over the product, rounded half up, and
leaves 80 columns and 24 rows; where none does, `font-size` itself, whether it fits or
not. The scale is read from the compositor's `ctl` at the start, after a lost surface, and
at every CONFIGURE: the compositor sends one to each surface when the scale changes. A
CONFIGURE of the same size with another cell takes the reweave's way: the grid is derived
anew, the `Vt` resized, the winsize written. `font` in the loop is the setting that the grid
is drawn by; a size of the overlay's that the display refuses goes back to it, and never to
the drawn cell, which would be saved as the setting. A `ctl` that gives no answer leaves the
scale as it was: read as 100% it would halve the letters of a display of 200% and tell every
program a new size, and a compositor that is about to go gives none. The overlay's Font row
names the size chosen by its cell at 100% and, where another is drawn, that one too
(`osd::font_value`): on a large scale two sizes can draw the same cell. Held by
`the_cells_follow_the_displays_scale_as_long_as_80_by_24_stay` and
`the_font_row_names_the_cell_that_is_drawn`.

`Settings` spans three tiers that behave differently: renderer-local
(theme, cursor, font — applied directly), compositor (mode, chords, gaps —
pushed through a gated control channel), and the overlay's own state.

## Concurrency

None within the process. One thread, one loop.

Cross-process, it is a client of two servers — the kernel console and the
compositor — and its correctness against both is the loop's ordering, not
a lock.

## Invariants enforced

**[[inv-i27]]** in its third role. The trusted path distinguishes console
*attachment* (the elevation gate) from console *ownership* (the interrupt
target); aurora holds neither. The renderer role is the third, and its
whole content is the drain/feed pair.

That separation is what the dossier should make legible: aurora sees every
byte the console emits and injects every byte the keyboard produces, and
still cannot elevate, cannot receive an interrupt aimed at the session,
and cannot forge the attention key — the kernel hardwires that signal
false on the feed path. A renderer is a very powerful position and a
deliberately unprivileged one.

It also carries the authority *end* of the compositor's gated control
channel: mode changes ride aurora's own connection, because the gate
checks the connection's kernel-stamped peer and a shared mount's peer is
the mounter.

## Error paths

Fail-loud at startup, fail-soft afterwards — and the split is
deliberate. A missing atlas, a refused drain open, a refused feed open or
a degenerate grid all exit before a surface exists, leaving the display to
whoever else might present. After the console is up, almost nothing is
fatal: a failed configuration save logs, a refused mode push heals the
persisted setting back to automatic, a failed window-size write degrades
clients to their own probe.

**A config that was not read is not saved over.** `save` writes what is in memory, so after a load
that failed for any reason but absence, or that met a file longer than its buffer, it refuses
(`UNREAD`): the defaults would take the place of a hand-written file. The swap itself is
`fs::install` ([[sub-libthyla-rs]]), which stops before the rename when the server lost a write.

**A present failure is a dropped frame, not a death.** The dirty rows stay
set so the next pass re-renders and re-presents; only failures without a break
for 60 s exit (libtapestry's `PresentWatch`, longer than any GPU stall). A dead compositor answers `Gone`, and aurora
re-attaches instead of exiting (the first section).

**A too-large font steps down rather than failing.** A persisted size that
does not fit walks to the largest baked size that does, so a saved
preference can never brick the console — and the runtime fit is not
persisted, so the preference survives a move to a bigger display.

## Performance

Row-granular damage against a 60 Hz frame clock. The expensive operation
is the per-cell alpha blend, and the whole-frame path is taken only for a
resize, an open overlay or a theme change.

The blend has a history worth carrying: it packs two colour lanes into one
word, which is only lane-safe with the specific shift form it now uses.
An earlier divide-based version divided the *packed* word — and integer
division does not distribute over packed lanes — so interiors stayed
exact (the fully-opaque and fully-transparent cases short-circuit) while
every antialiased *edge* pixel got a garbage blue correlated with its red.
Thin glyphs read violet. The bug lived exactly where the short-circuits
did not reach.

## Prosecution

- **The drain and feed opens must precede surface creation.** Without the
  role they fail, and the surface should never exist.
- **A held-input queue and a bounded wait move together.** Either alone is
  a defect: an unbounded queue is unbounded memory, and an unbounded wait
  parks the queue forever on a hidden surface.
- **The surface's ring is a polled one.** On another a wait with a limit
  brings no event: the console looks dead while a program does not read.
- **One write attempt per pass, never a retry loop.** The console reader
  may legitimately have stopped.
- **The over-bound report stays latched.** Diagnostics route through the
  console, which takes the writer role and can wait for room — so an
  unlatched report against a stalled reader makes aurora stall on its own
  logging.
- **The frame hold opens on a new frame, never on the flag alone.** Keyed on
  `sync_output()`, a frame the bound abandoned is held again after every
  paint, the standing slowdown AURORA.md 3 rules out;
  `an_abandoned_frame_is_not_held_again_but_the_next_one_is` pins it, and
  `a_frame_that_closed_between_passes_is_painted_at_once` pins the close.
- **Every present rect covers only rows this pass rendered.** Slot
  rotation makes any wider rect a transfer of stale pixels.
- **A shrinking resize invalidates the remembered cursor.** The remembered
  position is loop-local and the grid resize does not touch it, so a stale
  row indexes past a shrunk damage vector — an out-of-bounds panic, which
  under abort-on-panic is a dark console.
- **The settings channel must never gain a persisting or authority-bearing
  key, and an OSC-applied setting must never be persisted.** Any console
  writer can emit it; aurora's own OSC handler (`osc_end`, in `main.rs`) rejects any OSC whose key
  or value carries a control byte (`b < 0x20`) — the receiving-end trust
  boundary for a raw byte channel, and the cfg-3 F1 audit fix: the cfg-2b
  key allowlist reads only the first token, but `config::parse` re-splits its
  value on `.lines()`, so an embedded newline (`theme;spinifex\nmode 640 480`)
  laundered a second statement past the single-token check until `osc_end`
  refused the control byte (`aurora-push`'s own sender-side filter is the twin;
  the parser is the trust boundary because a documented tool cannot produce the
  attack — it splits its file into clean single-line OSCs, which is exactly why
  a tool-driven test missed it, closed by the `osc-newline-attack` fixture).
  And aurora must not let a cosmetic push survive a restart ([[sub-lib-vt]]
  carries the analogous reject for the shared VT library).

## Seams

Scroll regions are accepted and ignored (full-screen scroll only). No
scrollback. Heavy and double line weights render as light at these cell
sizes, though the arm mask is exact so joins still connect. Diagonal box
characters are unsupported.

The overlay leaks the auto-repeats of a held close key to the terminal
after closing; a tap does not.

## Caveats

- **The interpreter's tests now run — the refactor its siblings named
  landed** (task #153, resolved at H-2a). The byte machine and its host
  tests moved into [[sub-lib-vt]], a pure host-testable crate, so the nine
  interpreter tests — including the two security regressions that had never
  executed, the escape-laundering fix and the out-of-bounds erase fix —
  are covered there (~46 tests in that crate). What could not compile was
  the parser trapped inside aurora's unconditionally-no_std crate;
  extracting it *was* the fix.

- **FIXED 2026-09-23: aurora's own modules run their tests too.** They
  were the other nine: a bin-only `no_std` crate cannot build for a host, so
  `render`, `osd` and `config` carried their tests marked "DORMANT", pinned
  contracts nothing ran, and `tools/test-rust.sh` counted them stranded. The
  crate now has a lib (`lib.rs`: the three modules) and a bin (`main.rs`: the
  drain/feed pair, the surface, the loop), with libthyla-rs and libtapestry
  behind a default-on `backend` feature. Only the config file's `load` and
  `save` take a syscall, so only they are gated; `--no-default-features`
  builds the rest for the host. The render side past the unit tests -- the
  atlas blit, the damage-to-present rectangle, the loop -- is still proven by
  the in-guest end-to-end battery, a different kind of proof: it exercises
  the paths a session takes, not malformed-input paths, which are
  [[sub-lib-vt]]'s to cover.

- **The window-size report at boot is silent by construction.** The
  transition from zero to a real grid is a change, so the kernel attempts
  a notification — but the boot console owner sits in a process group the
  delivery path refuses. Correct, and worth knowing before reading the
  boot log for evidence.

- **On the primary display aurora speaks twice about output** (`thylacine.display=gpu`; DISPLAY-MODES 3.3
  and 3.5). `logserial 1` goes out before the drain is opened: the log has the serial line as its medium
  whether or not a picture ever comes, and no line of it is in the ring that the first picture is painted
  from. `serialsilent 1` waits for the first present, because the console's own output would have no medium
  until then. Its line about that is itself a log line, so it is on the silenced serial line, where
  `verify-gpu-headless-1b.exp` waits for it. `logserial 1` goes out once more after the open, for a renderer
  that is started after another whose close came late; no scenario makes the two overlap.

- **A resize acked smaller than offered would slip past the floor guard.**
  The sub-floor gate keys on the offered size while the resize adopts the
  acked one. The compositor acks what it offered, so the grids agree; the
  hypothetical is memory-safe either way and only cosmetically small.

- **The theme remap requires slot-uniqueness within a palette.** Cells
  carry resolved colours, so a switch matches old to new exactly — and a
  colour appearing in two slots of one palette but one slot of another
  would mis-map on the round trip. Every palette aliases exactly one slot
  to the foreground, deliberately and consistently.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

---
id: sub-kaua-term
type: sub
title: "kaua-term — the crash-isolated per-tile terminal and its record stream"
parent: moc-userspace-shell-tui
code:
  - usr/kaua-term/src/cmdline.rs
  - usr/kaua-term/src/lib.rs
  - usr/kaua-term/src/wire.rs
  - usr/kaua-term/src/main.rs
  - usr/kaua-term/Cargo.toml
audit: hard
guarded-by: []
validated-by: [prose, gate-interactive]
locks: []
hazards: []
abis: []
design: ["docs/KAUA-TERM.md"]
created: 2026-09-05
updated: 2026-12-26
---
## Sealed terminal binding (October 1)

Halcyon starts its sealed host with `--interaction`. Before spawning the
ordinary application, the host binds its actual master to Tapestry's exact
poster and announces the locator on its private UP pipe. Control subtag 9
carries version 1/reserved 0/u64 locator; 7/8 retain SyncBegin/SyncEnd. The VT
producer cannot synthesize this record from app output. The host revokes it
at exit; kernel process death is the backstop. Standalone hosts without the
switch retain existing behavior. A locator alone grants no application
authority.

The binding's observer is the compositor, so a compositor restart retires it.
halcyond then sends a `Rebind` down record (tag 4, no body; vote M101,
COMPOSITOR-SUPERVISION section 10 item 4). The input thread revokes the old
locator, binds the master afresh against the compositor now posted at
`/srv/tapestry` and announces the new locator; a failure leaves an ordinary
terminal and says so. Both threads now write the UP pipe, each whole frame
under a lock, because a quiet program leaves the output thread parked in its
master read. A host started without `--interaction` ignores the record. Wire
test `the_rebind_is_down_tag_4_with_no_payload` pins the literal.

The native `kaua-term-probe --admission` also witnesses this binding through
asynchronous Tapestry CHECKs and the actual clipboard broker/store. It copies
and reads exact bytes, refuses a background request, retains an admitted
snapshot through focus loss, invokes broker disconnect cleanup, and drops a
channel with an SQE outstanding. This is test coverage of the registered host
boundary; Kaua's production service is unchanged by the asynchronous-broker
checkpoint. Application nomination and live death-notification delivery still
remain. Evidence: `work/oct1-hi-broker/`.



## Purpose

`kaua-term` is the crash-isolated terminal a session tile runs: ONE process
per tile, spawned by the per-user [[sub-halcyond]] AS the user (`--session`),
holding the pts, running the [[sub-lib-vt]] parser over the app's output, and
shipping halcyond a pre-digested RECORD stream instead of raw bytes. The point
is the isolation boundary: halcyond never parses VT for a tile, so the
untrusted parse of an app's output — a format-fuzz surface — happens in a
process whose death is a held affordance (a tile that can be restarted), not a
compromised session compositor. This is the KT-1 seam (`docs/KAUA-TERM.md`
topology Y + the FEED-CELLS seam B).

## Contract

The library (`lib.rs` + `wire.rs`, host-buildable) is a pure event model:

- `Producer::feed(vt, bytes, out)` turns a chunk of app output into `Record`s,
  applying each byte's cell effect through the vt and emitting `CellDiff` /
  `ScrollOff` / `Mode` / `Control` in the order the terminal produced them.
- `Producer::feed_into(vt, bytes, out, sink)` is the same, but SHIPS through
  `sink` whenever the cells or the records held in `out` reach the bound — the
  form the bin must use for bulk output. The sink reads the records; the
  producer empties `out` after it. The chunk's last records stay in `out`, for
  the caller to ship and to hand to `take_back`.
- `ship(recs, out, write)` encodes records onto `out` and writes whole frames.
- `rehearsed(cols, rows, palette, recs, out)` is a terminal and its producer
  whose output needs no more memory than the heap has afterwards.
- `Producer::resized(vt, out)` resyncs the shadow screen after a geometry
  change and emits `Control::WinsizeAck`, then the full diff: the ack tells
  halcyond this repaint is a resize's, which settles its own reflow's guess
  (TC-1b; before it the record was defined, encoded and decoded, and never
  sent).
- `wire::encode_record` / `parse_record` are the framed codec up (records) and
  `encode_input` / `FrameDecoder` down, with `MAX_FRAME` = 4 MiB the decoder's
  hard bound and `MAX_TITLE` = 256 the parse-time title cap. The DOWN channel
  carries `Input::Key` / `Resize` and (H-4d) `Input::Text(Vec<u8>)` -- a byte run
  the compositor's tile menu types (`^E^U<cmd>\n`) that the INPUT thread writes to
  the master *verbatim* under the key lock, not re-encoded like a key. The UP
  channel's `Control` gained `Osc1936Raw { serial, frame }` -- the raw Beacon
  frame plus its span serial -- and the wire cell is now 17 bytes (`ch`/`fg`/`bg`
  u32, `attrs` u8, `span` u32; the trailing `span` is what the H-4d Beacon
  threading added). TC-1 added `Control::ScreenErased`, subtag 6, no payload
  (KAUA-TERM 1b). FL-1 added `Control::SyncBegin` and `SyncEnd`, subtags 7 and
  8, no payload: a program's synchronized frame (DEC private mode 2026) opening
  and closing, which halcyond holds the tile's paint between (HALCYON 14.3).
  This line said until then that subtag 7 was "allocated to another record";
  nothing allocated it (an exhaustive search of scripture on aux-3 and main,
  2026-09-28), and the claim was the TC-1a author's own error.

The bin (`main.rs`): `kaua-term [--beacon none|cells|rich] <cols> <rows> [prog
[args...]]` — fd 0 is the DOWN channel (halcyond's `Input` frames), fd 1 the UP
channel (the `Record` frames), fd 2 inherited. `--beacon` (default `none`, H-4d)
is written to the tile's *own* `/env/BEACON` before the slave spawn, so the shell
it hosts inherits the render tier this tile's renderer declared -- the word
[[sub-utopia-interactive]]'s `env_beacon_tier` then reads. It opens a pts pair
through [[sub-ptyhold]], spawns `prog` (default `/bin/ut`, `--home` forwarded
verbatim) on the slave, and runs two threads: INPUT (fd 0 keys re-encoded to the
master, `Input::Text` written verbatim; `Resize` -> the pts winsize; `Rebind`
-> a fresh binding, announced) and OUTPUT (master -> vt -> Producer -> records
-> fd 1). A size that the pts does not take is said on the diagnostic UART: the tile is drawn at the new
size then, and its programs read the old one.

## Mechanism

**Boundary-accurate record order (the load-bearing property).**
`Vt::feed_until` (the vt's capture mode) returns at every boundary — a scroll,
a bell, an OSC, an alt-screen enter/leave — having applied the byte's cell
effect. The producer flushes a pending `CellDiff` before acting on each
boundary, so the ORDER between records is guaranteed: a Beacon zone frame lands
between exactly the cells it separates, a scrolled row precedes the screen that
no longer holds it. Consecutive scrolls coalesce into one `ScrollOff`.

**A whole-screen erase is three records, in an order the tile depends on
(TC-1, HALCYON 14.13).** The vt hands the erased screen over as ordinary `Scroll`
boundaries (every row through the last with text), blanks, then reports
`Boundary::ScreenErased`. The rows coalesce into the scroll accumulator like any
scroll -- bounded by `scroll_cap` and the sink exactly as a scroll is -- and the
producer maps the report like `Bell`: `flush` first, then
`Control::ScreenErased`. So the wire carries `ScrollOff` (the erased rows, which
the tile keeps as history), `CellDiff` (the blank), `Control(ScreenErased)`, and
no ScrollOff can land after the record and release the pin it sets.
`Boundary::TopRestart` is flushed on the same way, with no record of its own:
the held rows ship, then the CellDiff whose top flag ends the fragment, before
the next row can join the same `ScrollOff` (TC-1a audit F5). That CellDiff is
FORCED (`last_top = true` before the flush): the consumer has held the fragment
since its row left, whatever flag last went out, and a restart that leaves the
screen and cursor as last sent would otherwise send nothing (round-2 F3). The
AltLeave arm sends the restored main with the wrap flags, cursor and top flag
the boundary carries, never the vt's post-byte state (round-2 F1).

**A synchronized frame is two records around exactly its cells (FL-1,
HALCYON 14.3).** The vt reports each CHANGE of mode 2026 as `Boundary::Sync(on)`;
the producer maps it like `Bell`: `flush` first, then `Control::SyncBegin` or
`SyncEnd`. So the cells written before a frame ship before its open, its last
cells ship before its close, and a clear inside a frame (lantern's slide change)
puts all three erase records inside it: `SyncBegin`, `ScrollOff`, `CellDiff`
(blank), `ScreenErased`, `CellDiff` (the slide), `SyncEnd`. A RIS inside a frame
ends it after the erase. Both records go out on either screen. The kaua-term
holds nothing: the render is halcyond's, and a hold here could not stop a paint
between two of halcyond's 8 KiB reads of a 40 KB screen anyway. The DECRQM
answer the vt writes for `?2026$p` goes back to the app on the master like a CPR.

**The bounds are per record CLASS, not per read — this is the security core.**
The number of rows a chunk yields is the VT's to decide, not the chunk's size:
`ESC [ 36 S` is five bytes and thirty-six rows, so a 4 KiB read can synthesize
~30K rows (tens of MiB of cells) before a single byte is written. Two bounds
close this, and both had to be found the hard way (rounds 2-3):

- `scroll_cap()` = `min(MAX_FRAME/2, SCROLL_ACC_BYTES = 256 KiB) / per_row`,
  where a row costs `cols * size_of::<Cell>()` — the in-memory `Cell`, not the
  wire cell (B-F1/F2), so the cap bounds the actual heap the accumulated rows
  occupy. It bounds ONE `ScrollOff` so it fits the consumer's 4 MiB decoder AND
  the producer's own heap (a record is held as cells and as its frame).
- `feed_into` ships what `out` holds (serialize + write by the sink, then
  `take_back`) whenever `cells_in(out)` — ScrollOff rows PLUS CellDiff entries —
  reaches `SCROLL_ACC_BYTES`, or `out` holds `RECORDS_MAX` = 256 records (a bell
  is one byte and a record), checked after EVERY boundary. The check must count every
  record class that scales with the screen: alt-screen enter/leave each push a
  FULL screen diff, and eight bytes of `?1049h`/`?1049l` per toggle made a
  4 KiB read 512 screens (45 MiB at 128x36) until round 3 F1 folded them into
  the same trigger. A bound on one class is not a bound.

**The alt screen against a one-grid consumer.** The consumer keeps ONE grid,
so an alt-screen enter must push a full CellDiff of blank rows (to overwrite
the main's text) and a leave a full CellDiff of the restored main (to overwrite
the alt's last frame). The producer resets its shadow and emits the full diff
on each toggle. The enter first flushes the outgoing main screen's diff, with
the MAIN screen's wrap flags (`Vt::main_wrapped`), since by then `wrapped()` is
the blanked alt's. The consumer paints that frame until the blank lands, and a
full diff (about 21 bytes a cell) spans several 4 KiB reads, so a soft-wrapped
row sent with the alt's flags showed broken in two (TC-1b round 8).

**Resize ordering vs a SIGWINCH repaint.** `apply_resize` runs BEFORE and AFTER
the parked master read (B-F6: the bytes that read returns are usually the app's
SIGWINCH repaint at the NEW size). It first drains the vt's pending boundaries
through `Producer::drain_pending` — ROWS ONLY, no screen diff, because the
shadow still holds the old geometry and a diff against it would address the new
cells at the old pitch whenever the cell count is unchanged (round 3 F3:
80x24 -> 96x20) — so a shrink's scrolled-off rows precede the resized screen's
full diff in one emit, then `resized` resyncs the shadow.

**What printing takes is had before the program starts (S29-619).** At its account's limit a page that is refused ends a process,
and this one is a terminal with everything in it. `rehearsed` makes a terminal of the same size, feeds it the output that takes the
most memory (every cell in another colour, two full batches of scrolled rows, bells, the alt screen there and back, then a few of each
in one read), ships that to nobody, and drops it. The heap keeps the pages (dlmalloc gives back a free top of
2 MiB or more, and this stays below). The real terminal is made afterwards, in the same memory. Three things make that hold:

- A frame is encoded onto `out` itself: its header is written first and filled in at the end. There is no payload buffer beside it. `ship` writes
  `out` whenever it holds 64 KiB of whole frames.
- A change list has room for its cells from the start (they are counted first), so it never holds an old half beside a new one.
- A list of 256 KiB or more would be a mapping of its own, given back when it is freed and asked for again at the next frame. `Producer::take_back`
  keeps up to three of those, which is how many can be held at once. The caller hands every shipped batch to it.

`rehearsal_bytes(cols, rows)` bounds what that takes. `main` asks `memory::have_own` for 64 KiB of stack, the variables and the program's own
pages with that much to spare; without the room there is no rehearsal, the terminal says that memory is short and starts as it did before.

## Data structures

`Record` = `CellDiff { changed: Vec<(u16,u16,Cell)>, cursor, wrapped,
top_continues }` | `ScrollOff { rows: Vec<Vec<Cell>>, wrapped }` |
`Control(Control)` | `Mode(ScreenMode)`. `Control` = `Osc1936Raw { serial,
frame }` (a Beacon frame, passed through opaque) | `Bell` | `Title(String)` |
`Exit(i32)` | `WinsizeAck` | `Osc7Raw(Vec<u8>)` (the cwd report, raw) |
`ScreenErased` | `SyncBegin` | `SyncEnd` -- wire subtags 0 through 8 in that
order of allocation (0 osc1936, 1 bell, 2 title, 3 exit, 4 winsize_ack, 5 osc7,
6 screen_erased, 7 sync_begin, 8 sync_end).
`Producer` holds a shadow screen (`cols x rows` cells) it diffs against; a
`Scroll` never shifts it, because the tile's grid changes only by CellDiff.

`wire`: length-prefixed frames; `FrameDecoder` compacts its buffer and yields
`Err(TooLarge)` on a declared length past `MAX_FRAME` (an unrecoverable stream
desync). `MAX_FRAME` = 4 MiB, `MAX_TITLE` = 256.

The bin's shared state: libthyla-rs's growable `ThylaAlloc` ([[sub-thyla-heap]];
until B-1c a fixed 32 MiB `ThylaAllocN`, because the 4 MiB default could not hold
one capped `ScrollOff` and its two serializations -- B-F4),
`typed: Mutex<Typed>`, what the master has not taken ([[sub-ptyhold]]), and two
relaxed atomics — `app_cursor` and `pending_resize`. The input thread offers it
again while it listens, so a resize or a `^C` behind a refused key is not held up. The
output thread's replies go behind what is held; with nothing held they are written at
once, with 200 tries, for the input thread may be asleep.

## Concurrency

Two threads, a lock for each direction. The lock of `typed` serializes the
input thread's key writes against the output thread's terminal replies (CPR,
DSR, DA); a reply interleaved mid-keystroke would corrupt the app's stdin.
Master reads are lock-free. The two atomics are benign by design: `app_cursor`
(the input thread's key-encoding mode) and `pending_resize` (posted by input,
applied on output) — a late observation costs one frame and self-corrects. A
zero-count master write is back-pressure: what is refused is held, and the lock is
let go between two offers. Only a reply with nothing held is written with 200 tries a
millisecond apart under the lock (B-F8).

Either thread can end the process, and one of them reaps the app. When the app ends, the
output thread reads the end of the master, reaps it and reports its status. When the down
channel closes, the input thread kills the app (`killgrp`), reaps it and ends the whole process.
It does not wait for a job of the app's that still holds the slave: the master closes with this
process, and that is such a job's hangup (`tty:hup`, and the end of its input). A tag's program is
always such a job, since the shell runs it. The kernel lets both threads wait for one child, and
the one that does not get it leaves the end to the other.

## Invariants enforced

None of the enumerated §28 invariants directly — kaua-term is a userspace
client above the privilege boundary. What it enforces is the KT-1 seam's
security posture, prosecuted below: the untrusted parse is confined to this
process (crash-isolation), its output is bounded per record class (a malicious
or pathological app cannot exhaust halcyond's or its own heap), and it is
spawned AS the user with no ambient authority (`.caps(!T_CAP_SET_IDENTITY)` at
the halcyond spawn — I-2/I-22, enforced on the spawn side). It sits on the
`docs/AUDIT-TRIGGERS.md` "KT-1: the kaua-term seam" row; the round records are
`vault/record/audits/adt-kt1-r{1,2,3}.md`.

## Error paths

A down-channel frame the decoder refuses (`TooLarge`) ends the process cleanly
(`'down` break -> `t_exit_group`, B-F14) — halcyond never emits one, so the arm
is robustness against a corrupt stream. A parse error on an up-record is a
wire-format defect on kaua-term's own output, so it is a bug, not a runtime
path. The bin's exit ships a `Control::Exit(code)` before closing fd 1 so the
tile shows the status rather than a dead grid.

## Performance

The heap holds what the rehearsal took. The two copies of a record (cells
-> frame) are what `scroll_cap` and the sink budget are sized
against. The steady state is a `CellDiff` per boundary batch plus coalesced
`ScrollOff`s; the sink bounds the transient working set to `SCROLL_ACC_BYTES`
plus one capped record regardless of how much the app dumps at once.

## Prosecution

- **A closed pane.** With an editor in it that holds the terminal, the process ends in less than
  halcyond's two seconds, and the editor keeps its text (`kaua-term-probe --tag-tile`, "a closed
  pane takes its terminal along"). An app that does not end under the kill still holds the
  process, and halcyond's kill ends that.
- **The decoder against a hostile frame.** Malformed / oversize / truncated /
  interleaved down-frames: a length past `MAX_FRAME` yields `TooLarge` and
  tears down; a payload under-running its declared length is refused; a title
  past `MAX_TITLE` is truncated at parse. State the bytes.
- **The bounds against a pathological app.** `ESC [ N S` (N rows per few
  bytes) and `?1049h`/`?1049l` toggles (a full screen per eight bytes) are the
  amplifiers; `feed_into`'s sink must trigger on `cells_in` after EVERY
  boundary, counting BOTH ScrollOff rows and CellDiff entries, or a 4 KiB read
  piles tens of MiB before the first write.
- **The alt screen vs a one-grid consumer.** Enter and leave each ship a full
  diff; a missing one leaves the alt's frame bleeding through the restored
  main or vice versa. The enter's pre-swap diff must carry `main_wrapped()`:
  with `wrapped()` the shell's last frame shows its soft-wrapped rows split
  until the blank lands (`alt_enter_carries_the_main_wrap`).
- **The resize ordering.** `drain_pending` (rows only) must precede `resized`
  (the full diff), or an equal-cell-count resize diffs the new cells at the old
  pitch. The producer's shadow-length mismatch guard is a silent resync — a
  belt only; the bin's call order never diffs across a geometry change.
- **The master-write lock.** The two writers (keys, terminal replies) must not
  interleave a single write; the back-pressure nap is held under the lock, so
  the CPR latency bound is the reason the nap is bounded.
- **The erase's order.** `Control::ScreenErased` must follow the flush that
  ships the erased rows and the blank. Pushed first, the erase's own ScrollOff
  arrives after it and releases the tile's pin (the TC-1a sabotage leg V10 reds
  the producer's order test and the whole-seam test in halcyond). Its subtag is
  pinned to the LITERAL 6 by a byte-level test, so a renumbering on both sides
  at once still fails.
- **A frame's records flush first, and their subtags are literals.** Without
  the flush, the cells written before the open ship inside the frame and the
  frame's last cells after its close (sabotage S9 reds three producer tests).
  A renumbering of 7 and 8 on both sides at once passes the round trip and is
  caught only by the literal pin (S10); a one-sided one reds both (S11).
- **The identity of the spawned app.** Prosecuted on the halcyond spawn side
  (`.caps(!T_CAP_SET_IDENTITY)`), but kaua-term's own `Command::new` for the
  slave inherits caps by default — the KT-1 audit's recurring footgun.

## Seams

- **fd 2 is inherited by the untrusted parser** (B-F11, OPEN): the parser process
  shares the parent's stderr rather than a null sink. `Stdio::Null` was missing in
  libthyla-rs until 2026-12-25 and works now; its use here is still owed.
- **A terminal made larger at its account's limit** (S29-620): the new screens and longer lists are asked for
  then, and a refusal ends the process.

## Caveats

- **That the binding is retired when a pane closes is not looked at.** `tag-tile` sees that the terminal ends
  in time. Whether the input thread has given its clipboard binding back before that (`unbind`), and with which
  status the process ends, no test asks; the process's end retires the binding in any case.

- **`feed` accumulates the whole chunk's records; only the bin may use the
  accumulating form through a shipping sink.** A new caller that feeds bulk
  output through `feed` (not `feed_into`) re-opens the round-2 B2-F4 flood.
- **The producer's shadow is `cols x rows` cells**; a length mismatch in
  `emit_celldiff` resyncs silently. It is a guard only — the bin's call order
  (`drain_pending` without a diff, then `resized`) never diffs across a
  geometry change, equal cell counts included.
- **Currency (2026-09-28): this dossier was brought current for TC-1, TC-1b and FL-1 only.**
  The lib and wire changes between 2026-09-06 and 2026-09-22 (the PL-3/PL-4
  soft-wrap flags, `top_continues`, the OSC 7 report, the palette input) are
  corrected in the record lists above but not otherwise described. Dating this
  edit stopped `quaestor stale` from flagging the dossier, so the debt is
  recorded here instead.

## Tests

`cargo test -p kaua-term --lib --no-default-features --target
aarch64-apple-darwin` from `usr/` (55 host tests on 2026-09-28, `tools/
test-rust.sh kaua-term`; the "30" this row carried predates PL-3/PL-4 and TC-1).
TC-1 added `a_screen_erase_ships_the_erased_rows_then_the_blank_then_the_record`
(the three-record order) and `the_screen_erase_is_control_subtag_6_with_no_payload`
(the literal byte pin, the trailing byte and an unallocated subtag both
Malformed). FL-1 added `a_synchronized_frame_brackets_exactly_the_cells_written_inside_it`,
`a_cleared_slide_is_one_frame`, `a_reset_inside_a_frame_closes_it_after_its_erase`,
`only_a_change_of_the_mode_is_a_record_on_either_screen` and
`a_synchronized_frame_is_control_subtags_7_and_8_with_no_payload`. They pin: the codec round-trips + the malformed/oversize/truncated
frames; the producer's boundary order; `bulk_scroll_splits_into_bounded_
scrolloffs`; the alt-screen full diffs;
`feed_into_ships_each_capped_scrolloff_so_a_chunk_never_piles_them_up` (the
sink never holds more than the bound plus one capped record; the sink-less
control accumulates everything — the one-variable pair);
`feed_into_ships_alt_screen_full_diffs_too` (256 toggle pairs in one chunk);
`a_shrink_ships_its_scrolled_off_rows_before_the_full_celldiff`;
`an_equal_count_resize_ships_no_stale_geometry_diff` (exactly [ScrollOff,
WinsizeAck, CellDiff(full)]; the ack comes between the rows and the repaint). The bin's use of the sink and the resize call order are
guest-only. In-guest: `ls-gfx-session` (the tile spawn, the ingest, the
caps-probe, the zoom survival, the lone-tile and 1264/1280 geometry legs).

The rehearsal has three (2026-12-26): `a_rehearsed_terminal_asks_the_system_for_nothing_more` runs on the guest's own heap
([[sub-thyla-heap]], a dev-dependency) in place of the test program's, for that thread, with a backend that counts: at six sizes from 20x5 to 480x135,
output of every kind in random order commits nothing after the rehearsal, and does without one. `a_rehearsal_leaves_no_trace` compares the
records with a fresh terminal's, and `records_are_shipped_in_whole_frames` decodes each write by itself.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

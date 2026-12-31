---
id: sub-nora-engine
type: sub
title: "nora's editor engine — char-addressed text, an editor that raises requests instead of acting, and 238 tests the record called stranded"
parent: moc-userspace-shell-tui
code:
  - usr/nora/src/lib.rs
  - usr/nora/src/text.rs
  - usr/nora/src/cells.rs
  - usr/nora/src/editor.rs
  - usr/nora/src/wrap.rs
audit: light
guarded-by: []
validated-by: [prose, gate-interactive]
locks: []
hazards: []
abis: []
design: []
created: 2026-08-03
updated: 2026-12-31
area: userspace
---
## Purpose

What a keystroke does. The buffer that holds the text, the modal state machine
that interprets keys against it, and the soft-wrap arithmetic both the scroller
and the renderer share. This is the innermost of nora's three layers — the
rendering half and the process half are separate dossiers — and it is the layer
that decides what "pressing `d`" means.

**The organizing property is that it can neither act nor fail.** No function here
performs I/O, and no function here returns a `Result`. A save is not a save: it
is a `Request::Save` left in a field for someone else to execute. An out-of-range
cursor is not an error: it is clamped. Those two absences are what make the layer
exhaustively testable without a terminal, a filesystem, or a process — and unlike
most of the native tree, the tests genuinely run.

It sits on [[sub-kaua]] for the `KeyEvent` type it matches on and on
[[sub-textnav]] for what a word is, a rule it shares with halcyond's transcript.
No libthyla-rs, no syscall, no allocator beyond `alloc`.

## Contract

**Every position is a character index, never a byte offset.** `Pos` is
`(row, col)` with `col` a char index in `[0, char_len(row)]`. The engine is
char-addressed end to end so multi-byte UTF-8 can never split a grapheme, and the
two conversion functions (`byte_to_char_col` / `char_col_to_byte`) are the
declared bridge for anything arriving byte-addressed — a language server's
position, a byte-oriented tool's column. This is a contract rather than a
convention because the failure mode is invisible: on ASCII the two coordinates
coincide, so a mixup survives every ASCII test and lands the cursor off by
(bytes − chars) on the first accented character.

**The editor requests; it does not do.** File I/O is raised as a `Request`
(`Save` / `Open` / `ListDir`) for the binary to execute and report back through
`mark_saved` / `open_buffer` / `set_status`. Language-server queries are a
*separate* axis (`LspRequest`), and debugger commands a third (`DapRequest`). The
separation is deliberate and its reason is stated at the type: a `Request` is
synchronous work the binary completes, while the other two go to a child that may
be absent, slow, or never answer — so keeping them apart means the audited
save/open path is untouched by the language-server feature, and a server that
never replies can never wedge a save.

**The buffer is never empty and the cursor is always legal.** `lines` always
holds at least one line (an empty document is one empty line); `set_cursor`
clamps row to a valid line and col to that line's `[0, char_len]`. Deleting the
last line clears it rather than removing it.

**`rev` is a change detector, not a content hash.** It bumps on every content
mutation and never on cursor movement. Equal revisions imply equal content; a
different revision only implies a mutation happened — `replace_content` and a
successful `undo` both move it *forward*, because the content did change. It
exists so the LSP document-sync check on the typing path is O(1) instead of an
O(buffer) compare per keystroke.

**Undo is one user action, not one keystroke.** The editor pushes a checkpoint at
the start of an edit session — entering insert, before a structural normal-mode
edit — so a single `u` reverts a whole `3x` or `2d`. The stack is capped at 64.

**`readonly` disables edits, and the enforcement is at the doors.** See
Invariants.

## Mechanism

**Key dispatch is a fixed pipeline before it is a mode switch.** `handle_key`
clears the transient status, dismisses any hover popup *without consuming the
key* (so an unbidden popup — it lands whenever the server answers — never costs a
keystroke), then routes: an in-progress `s` pattern prompt wins first, then a
one-key pending prefix, then the mode's own handler. Eight modes have handlers;
`Menu` and `DebugMenu` share one.

**Normal mode resolves four things before it looks at the key.** Debug hot-keys
(F5/F10/F11) fire first when a session is live, regardless of which dashboard
pane has focus. Then a focused debug tile claims the navigation keys. Then a live
multi-cursor state collapses — any key but `,` collapses first and *then* acts,
so there is no stuck multi-state. Then a digit accumulates the count prefix,
where `0` counts as a digit only mid-count (bare `0` is the move-home motion),
the accumulation is `saturating_mul(10).saturating_add(d)` and additionally
`min(COUNT_MAX)`, and the running value echoes to the status line.

**`a` stays on its line.** It types behind the letter at the cursor; at a line's end there is none,
and on an empty line neither, so the cursor stays. It was a step to the right until 2026-12-31, which
goes over a line's end, and typed into the next line.

**The pending-prefix machine handles every two-key sequence** with one
`Option<Pending>`: a find-char target (`f`/`F`/`t`/`T`), the match/text-object
selector (`m` then `i`/`a`/`m`), the Helix goto prefix (`gg`/`ge`/`gd`), and the
bracket motions (`]d`/`[d`). It is `take`n at the top of `handle_key`, so a
prefix is always consumed by exactly the next key.

**An edit at every caret goes from the first to the last, and carries one displacement along.**
The text behind an edit is what it was, so what stood at the last caret before the round (`was`)
and where it stands now (`is`) say where the next one has gone: along the same line by the
difference of the columns, on a lower line by that of the lines (`multi_apply`). That holds for a
letter, a new line, a Backspace, and a Backspace at a line's start, which joins two lines. A second
pass, from the last to the first, puts right what an edit did to a caret above it: where two stand
at one place (`c` on matches that touch) the second Backspace takes what stood before the first,
and a mark joins the letter the first stands behind. Until 2026-12-31 a join moved no other caret,
so that what was typed next went into the wrong lines, and two carets at one place came apart. A
test compares random edits with a text that holds its carets as letters of its own. A round is
linear in the carets. For a range delete every later caret is shifted by `shift_after_delete`:
`delete_all_carets` shifts anchor and head *independently*, with the
reason recorded — collapsing both to the head would destroy a multi-char
selection's range. The arithmetic is underflow-safe by construction: every
subtraction sits behind a guard that establishes its operand ordering.

**Soft wrap is a shared coordinate system, not a rendering trick.** `wrap.rs`
holds the visual-line math — a line occupies the visual rows that `cells::rows` cuts it
into, which for plain letters is `ceil(L/tw)`, and a blank line occupies one — and both the scroll anchor
(`Editor::scroll_to`) and the renderer walk it through the same helpers. Keeping
them in one module is what keeps scroll and render agreeing on the geometry; a
disagreement would desync the on-screen cursor. The anchor can be older than the line it
points into (the line was cut, or the window is wider), so `scroll_to` first takes it back
to a row that the line still has. Vertical movement is wrap-aware
at key time, before the next render, which is why the editor caches the viewport
width from the last `scroll_to`.

**The text counts characters, the screen counts cells, and `cells.rs` is the one place where
they meet.** A wide letter has two cells, a mark none, for it is drawn over the letter before it;
a control character is one blank, and so is a mark with no letter before it. `letters` walks a
line by letters with their marks, `before` gives the cells before a column, `at` the column that
is drawn over a cell, `rows` the rows at a width, on which a wide letter is never parted. `rows`
is an iterator, and a row costs its own letters, whatever stands before it; in a line of ASCII
the `n`-th row is found by arithmetic. `wrap::place` answers for both halves of a cursor's
position in one walk (the sub-row, and the cells before it there), and `back_n` and `between` count
visual rows with one measurement of each line they pass. `down` and `up` take the cursor over
visual rows: each is a step of its own onto the letter under the last one (`Row::over`), so that
`4j` ends where four single `j` do, with wrap as without, and a line is still walked once. A text
of another program
(a hover, a completion's detail, the debugger's console) goes through `untabbed` first: a tab in
it is room, where a tab of the buffer is one character and one blank. Where such a text has one row,
in the status bar, `one_line` makes each run of line breaks and tabs one blank.
Positions stay character columns, for the language server and the debugger count so; the
horizontal scroll (`left`), the wrap and the vertical moves ask for cells, so Up and Down go
straight on the screen. Until 2026-12-31 all of it counted one cell for each character, and
behind a wide letter or a joined accent the cursor stood beside what it edited. A test compares
random lines, cut and scrolled, with what `vt` makes of them.

**The cursor stands on letters.** `set_cursor` takes a mark's column for its letter's, Left and
Right go over a letter with its marks (`textnav`'s groups), and `x`, Backspace and every range
take it whole (`TextBuffer::whole`), so no edit leaves an accent behind for the letter before. Where an edit
puts text before marks that a line began with, they join it, and `settle` takes the cursor behind
them; `delete_line` goes through `set_cursor`. A search back that stops short (`T`) stops behind
the marks of the letter it found.

**An edit takes what is lit, and a completion what was typed.** `s` selects by `find_letters`:
each match widened to all of its letters, and matches that share a letter made one, so that
several carets never delete the same letter twice. `accept_completion` uses `take_back`, which
deletes exactly as many characters as the prefix had: Backspace would take a letter with its
marks for each of them, and so letters that nobody had typed.

**Multiple buffers park and restore through one pair of functions.** The *active*
buffer lives in the `Editor`'s own fields, so every per-mode handler is unchanged
by multi-buffer existing; `save_active` mirrors those fields into `bufs[active]`
on switch-away and `load_active` restores them. `load_active` additionally
*clears* the transients that are keyed to a position in the file being left —
carets, the split prompt, the pending prefix, the count, diagnostics, hover, the
completion list and its prefix — each with its reason recorded at the line.

## Data structures

`TextBuffer` — a `Vec<String>` of logical lines, a `(row, col)` char cursor, a
bounded `Vec<Snapshot>` undo stack, and the `rev` counter. `Clone`, so a
backgrounded buffer parks its full state including undo history.

`Snapshot` — lines plus cursor. A checkpoint clones the whole line vector.

`Editor` — two field groups that are not marked apart by the type system. The
first mirrors `bufs[active]` (text, filename, readonly, modified, the three
scroll anchors, the visual anchor, the last search); the rest is editor-global
(mode, wrap, register, status, the three pending request slots, the debug view,
the dashboard state, the carets, the pending prefix, the count).

`DocState` — the parked half of that first group; twelve fields, and the pairing
with `save_active`/`load_active` is by hand.

`Sel { anchor, head }` — one selection, ordered on demand by `range()`. Multi-
cursor is a `Vec<Sel>` where `carets[0]` is primary and synced to the
`TextBuffer` cursor; *empty* means single-cursor mode, so the single-cursor paths
are untouched by the feature existing.

`Mode` — eight variants, three carrying state (the command line, the two picker
states, the completion selection).

`Request` / `LspRequest` / `DapRequest` — the three async axes. `LspRequest` is
deliberately position-free: the editor has no URI and no notion of the server's
position encoding, so it says "definition at my cursor" and the host translates.

`Pending`, `FindKind`, `MultiEdit`, `Class` — small closed enums for the
prefix machine, the find-char direction, the multi-cursor edit kind, and word
motion's character classes.

## Concurrency

None. Single-threaded by construction, no lock anywhere, no shared state — the
binary drives `handle_key` from one loop. Every async arrival (a diagnostic, a
completion list, a debugger stop) reaches the engine as a *method call* from that
same loop, never as a concurrent write.

## Invariants enforced

None of the enumerated system invariants — and that is worth stating plainly,
because this dossier is close to unique in the vault for it. The engine performs
no syscall, holds no capability, and touches no kernel surface. A bug here
corrupts the user's own unsaved text and nothing else.

The properties it does enforce are its own, and three are load-bearing enough to
name:

- **`lines` is never empty**, so every accessor can index line 0 unconditionally.
- **`rev` bumps on content mutation and only on content mutation** — enforced by
  a test that enumerates every mutator from a fresh buffer so one cannot mask
  another, and separately asserts that a battery of cursor moves does *not* bump.
  The test names its own purpose: a mutator added later without a bump silently
  costs the LSP client a document sync.
- **A read-only buffer cannot be edited** — but this one is enforced entirely at
  the *doors*, not at the mutators. Every key that would edit carries an explicit
  `if editable` guard, and every entrance to Insert mode is gated: `i`/`a`/`o`/`A`
  in Normal, and `change()` from Visual, which re-checks `readonly` at its top
  even though its only caller already did. There are seven assignments of
  `Mode::Insert` in the file and all seven are accounted for, so the property
  holds today. See Caveats for what that shape costs.

## Error paths

There are none, in the sense of a `Result`. No function in the engine can fail.
Out-of-range inputs clamp: `set_cursor` clamps both coordinates, `line()` returns
`""` past the end, `char_at` returns `None`, `byte_to_char_col` on an offset past
the end yields the line's char length, and an offset landing *inside* a character
rounds down to that character's column — so the result is always a column the
cursor may legally occupy.

The user-facing error channel is the transient `status` string, which the binary
also writes into when an I/O request it executed fails.

The one consequence of total clamping worth stating: a wrong position never
announces itself. It lands somewhere plausible instead.

## Performance

A checkpoint clones the entire line vector, so the undo stack's worst case is
roughly `UNDO_CAP * file_size` — 64 full copies. The cap exists for that reason
and is tested.

`char_len` is `chars().count()` — O(line) per call, and it is called on most
motions. `find_all` is O(buffer) and runs on each `s` prompt commit. Both are the cost of the
char-addressed contract; an index would be the optimization.

With soft wrap a frame walks the line under the cursor a few times, however many of its rows are
in view, and a page key walks it a few times more. Measured 2026-12-31 on the development Mac, on
a screen of 100 by 40 with the cursor at the end of one line of 1 MB: 0.5 ms a frame for ASCII, 51
for Czech and 34 for Chinese text. A test counts the characters that a frame walks (`WALKED`),
because a time says little on a shared machine.

The count prefix is bounded twice over (saturating arithmetic, then a cap), so
`999999999d` cannot spin.

## Prosecution

- **Does every new content mutator bump `rev`?** The enumerating test is the
  guard, and it only guards what it enumerates — a new mutator must be added to
  it, or the LSP client silently stops syncing.
- **Is every door into Insert still gated?** The property is enforced at seven
  sites, not at the mutators; `insert()` itself has no gate and no stated
  precondition. An eighth door added ungated makes a read-only buffer editable.
- **Does `pending_jump` disarm on every path out of a cross-file jump?** `land` takes it when the
  file is in sight and `open_failed` drops it. A new end of an open must do one of the two.
- **Can one file have two buffers?** Each save would undo the other's. `visit` looks for the name.
  Once the host has the file, `holds` asks whether a buffer's own name leads to that same file now
  (`Sight`, a stat by the host), which finds `f` again under `./f`, a link or the whole path that a
  language server says (`show_file`). It asks only about a buffer whose kept stamp has the device of
  that file: a file of another server is another file, and a server that is not asked cannot keep a
  save elsewhere waiting. `may_replace` refuses a save to a file that another buffer
  holds, also with an exclamation mark.
- **Is a kept `Stamp` ever taken for the identity of a file?** Stratum gives the number of a file
  that is gone to the next new one, so after `x` was replaced by a rename a new file can have the
  Qid path that the buffer of `x` remembers. Two names are one file only if both lead to it at the
  same moment. A whole stamp that is equal is safe: a number is used again with a higher version.
- **Does every way to a save ask `may_replace`?** A plain save replaces only the file that the text
  came from, with the content that it had then: another content means that somebody has written it
  since, and the editor asks. The host asks it twice, before the copy is made and before the file is
  emptied, for the copy is a commit of the whole pool. Every other name takes a new file, or an exclamation mark. The buffer
  keeps a stamp and a digest of that content (`save::Known`). The stamp is taken before the first byte
  is read and after the last one is saved, so what comes in between is asked about, not lost. An equal
  stamp with a version is enough. Another one is only a reason to look: Stratum counts a chmod, a chown
  and a new link too, so then the file is read, and the digests decide. They decide too where a server
  counts no versions, for a second change in the same second need not move the time, and where it has
  no stat. Behind a save that broke off there is no digest, for nobody knows what is there: then only
  the stamp can tell.
- **Does an advice name the file that it is about?** `:w!` without a name takes the buffer's own file.
  So the words of a refusal repeat every other name (`:w! b replaces it`): typed as it stands, an
  advice must never take a file that it does not speak of.
- **Do multi-cursor edits still shift anchor and head independently?** Collapsing
  both to the head destroys a multi-char selection, and the loop is the only
  thing keeping the not-yet-processed carets valid.
- **Do `scroll_to` and the renderer still walk the same wrap helpers?** A private
  copy of the visual-row math in either place desyncs the on-screen cursor from
  the text under it.
- **Is `readonly` still copied on both sides of the park/restore pair?** The twelve
  `DocState` fields are mirrored by hand in two functions; a field added to one
  and not the other silently loses state on a buffer switch.

## Seams

- **Tab renders as a single space.** A tab is one character in the buffer and
  round-trips to disk unchanged; expanding to a tabstop is the view's decision
  and is not made. Insert-mode Tab inserts four spaces.
- **The local register and the shared clipboard are separate.** Plain `y` and `p`
  use the register and never touch the clipboard. `Space y` and `Space p`, from the
  which-key menu over Normal or over a selection, raise a `ClipboardRequest` like any
  other request, several selections joined with LF and CRLF and CR exported as LF, which
  is scripture's rule for a text-export adapter. A second clipboard key before the binary
  has taken the first says so and keeps the first. The binary resolves a request and calls
  `paste_text` when the text arrives, which may be later, at the cursor as it is then and
  in the buffer that asked or nowhere: `ClipboardRequest::Paste` carries a `BufferId`, never
  reused, because closing a buffer moves the next one into its index. Under another buffer
  it says so and changes nothing, and so does an empty paste.
  `TextBuffer::try_paste` reserves everything first, so the paste is one undo step or
  no change at all, and it is linear in the text, where `insert_str` is quadratic in
  the length of a line. A paste arriving at a prompt or a picker is not applied.
  `Space N` is previous buffer, since `p` went to the clipboard.
- **Character indexing is linear.** Every `char_len` / `char_at` walks the line.
- **`find` and `find_all` are literal and single-line.** No regex, and a pattern
  is never matched across a newline. `find_all` lists matches that do not overlap;
  `find` goes to the nearest one that starts after the cursor's character, or
  before it (`N`), overlapping or not, and says whether it went round the text's
  end, which the status line then shows. Its loop visits the cursor's line twice:
  first what is on the way, last the rest. Both directions leave behind the accents
  drawn over the cursor's character, or `n` would find a match among them for ever.

A paste's answer goes to whoever asked for that paste: the binary's `Clip` keeps `PasteAskers`, a queue with one entry per paste the client has taken, because an answer can be waiting in the client's queue when the next paste is taken.

## Caveats

- **Nothing ends the editor over unsaved text but the person.** `:q`, the menu's quit and `:wq`
  go through `try_quit`, which asks every buffer, not the one in sight: a changed one comes to
  the front, and the message names it. `:q!` gives up the changes in sight and no others; `:qa!`
  gives up all. `:wq` only notes that it wants to leave; `mark_saved` carries that out.
  `save_refused` (no file was touched) and `save_failed` (the write broke off, or the file's
  server lost it) drop it and leave the text on the screen with the reason. If the path that failed
  is the buffer's own file, `save_failed` also marks the buffer as changed, unless it is empty (its
  file may hold less than it did, or be gone), and takes the stamp of what is there now, so that the
  next try needs no force. A failed `:w other` says nothing about the buffer. Either way the buffer
  remembers the copy that has its text, and which file it is for (`spares`). The host removes it behind
  the next save of that file that a disk has (`drop_spares`): one of another file says nothing about it.
  `mark_taken` is a save
  that no disk has (a server without fsync, as /env): the buffer counts as saved, and a `:wq` stays, so
  that the words are read.

- **An answer that comes late does not move a person who types.** A definition takes gopls up to
  seconds. `jump_to` goes there only in Normal mode with no key pending; otherwise the status line
  says where the definition is, and the person stays.

- **`insert()` has no read-only gate and no stated precondition.** Every arm of
  it — Enter, Backspace, Delete, Tab, and the catch-all `Char(c)` — mutates the
  buffer unconditionally. The read-only property is real and currently holds,
  because all seven entrances to Insert mode are gated; but nothing in `insert()`
  records that it depends on its callers, and the surface it would expose is the
  whole typing path. What makes this worth writing down rather than shrugging at
  is that the author's instinct was already the other way: `change()` re-checks
  `readonly` at its top *even though* its only caller has just checked it. The
  defense-in-depth was applied to the three-line function and not the fifty-line
  one. Task #125.

- **The record said this crate's 238 tests could not run. They all run.** An
  earlier sweep listed nora among the crates whose test functions are stranded by
  the workspace's bare-metal target. nora carries `#![cfg_attr(not(test),
  no_std)]`, gates libthyla-rs behind an optional `backend` feature, and
  documents the exact host-test invocation in its own `Cargo.toml` — including
  the parenthetical explaining why `--lib` is required (the bin needs the
  backend; the lib does not). Run that way, all 238 pass. The corrected
  cross-crate figure is 489 running and 389 stranded, and the two crates that
  genuinely cannot host-test — `libutopia` and `tapestryd` — are stranded for a
  different and real reason: both depend on libthyla-rs *unconditionally*, so the
  build reaches its aarch64 `_start` assembly. See
  [[chg-2026-08-03-nora-engine-sweep]] and task #105.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

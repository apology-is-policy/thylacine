# HI-3: text selection in a transcript

How sections 3 to 6 of [HALCYON-INTERACTION](HALCYON-INTERACTION.md) (approved
2026-09-24) are built for the transcript: a character caret, word motion, search,
mouse selection and copying in the read-only output of a terminal tile and of the
console renderer. Written 2026-12-24 on main cf01f8fa9, before the code. It adds no
syscall, no wire operation and no authority. Section 10 has the three points the
approved text did not settle, and what the operator decided.

## 1. What it replaces

Normal mode selects whole ROWS by index into a flat list of (block, item, row).
Output moves those indices, so `Sel::rebase` re-derives them after every change:
from the rows the budget dropped, the rows the grid showed leaving, the re-cuts of a
resize and the repaints that settle them. A tile's `y` and `p` do nothing, and `w`
and `b` step over Beacon objects instead of words.

A caret inside a row makes that following harder, not easier: a re-cut moves the
column too. Section 6 already says what to do instead: inspection captures an
immutable snapshot. Everything that follows output while inspecting goes away.

## 2. The frozen view

Entering NOR makes a still copy of what is read, and the reader's caret, selection and
search live in that copy (`usr/halcyond/src/inspect.rs`, `Tile::freeze`, `conview.rs`):

- the transcript as it stands, which shares its ended blocks with the live one and has a
  copy of the open block and of the pending line,
- in a tile, the live grid, as the block that `live_block` builds from it, and
- the view's place, and whether the screen had been cleared.

The memory for it is asked for whole before anything is copied. At the account's limit it comes from the part of the
session's ballast that is a reader's (SHARED-MEMORY-ACCOUNTING.md section 21); when that is not enough either, the tile stays in INS and
the status bar says so.

Output is still consumed as it arrives, goes into the live transcript, and is shown when
the inspection ends.

**An ended block still changes.** The first version of this section said that it does not. A row
that leaves the screen lands in the block of its own zone, also when that has ended; a
badge comes late, or stands in for a forgotten command; a structure frame makes a whole
zone a document. So the transcript keeps its ended blocks behind reference counts, and
whoever changes one gets a copy of its own if a view holds it. No list of the ways in
which a block can change is needed, and a new way cannot break the view. Without a view
nothing is ever copied. Rejected: copying at entry every block that can still change. It
is such a list, and each new cure in the transcript would have to know of it.

**A change copies what it changes.** One short frame of a program can make a zone of any
length a document, so a copy of whole blocks would let it copy the whole history at once,
under every reader and every button that is down, from a heap that ends the session when it
is empty. A block's three lists (its rows, their styles, its objects) therefore have counts
of their own. A mark, an exit or a badge copies the few fields beside them, some two hundred
bytes a block, which the reader's memory was asked for at entry. Only a row that lands
late copies the lists of its block. That is asked for first, and without the memory the row
goes into the next block, with its own zone's looks.

- **One flow.** The still copy of a tile is laid, painted, scrolled and asked for an object
  by the functions that do it for the live one (HALCYON.md, "One flow"). Margins, boxes
  and a table's columns go over a block's edge as they do on the screen, so nothing moves
  when an inspection begins.
- **The view stays put**, also when the wheel had been turned before. The caret then begins
  on the nearest line that shows whole. Over a full-screen program it begins at the end:
  that has no history to be turned back in.
- **The wheel** moves the view in the still copy and takes the caret along: the caret stays
  on its line while that shows whole or fills the view, and goes else to the nearest line
  that does. A selection goes with its moving end. A key and a notch that reach one frame
  both count, and what would count from the frame between them waits for it.
- **After a clear** the screen's page stands alone at the view's top, as it did.
- **A resize** lays the same blocks at the new width. Text and positions are unchanged, those
  of the caret and of a selection's ends too: when text is laid at another width or height,
  or a lower tile no longer shows the caret, the view goes to the caret and not the other way.
- **Another theme** changes the colours that are kept in cells, in both transcripts, and
  the blocks stay shared: it must not copy a whole history.
- **Retention.** The view pins nothing. What the budget drops from the transcript goes from
  the view in the same turn. What only the view holds is charged to the tile: its open block
  and its screen from the beginning, what of an ended block has changed since when that
  happens, until the block goes. A caret, selection or search
  match on a dropped row is cleared, the caret moves to the oldest row left, and the bar
  says HISTORY EXPIRED. The producer is never made to wait.
- **A picture** whose pixels the budget has dropped shows what the screen shows for it.
- **Without the memory for its copies** an inspection does not begin. The tile stays as it
  is and the bar says so. It is asked for whole, before anything is copied.
- **Forget** (Super+K) ends the inspection, because it deletes what is being shown.
- **An application that takes the alternate screen** does not end an inspection. The
  Inspect chord (section 3 of the approved text) takes the same snapshot of the
  application's grid, one plain line a row. Escape, with nothing selected, gives the
  application its screen back; over the transcript it stays in NOR.
- **The console renderer** uses the same object without a grid.

## 3. Positions

    Pos = (row, column)                 ordered by row, then column

`row` is the index in the list of rows made at entry. The list is never rebuilt, so the
number never changes; a row is gone exactly when it is below the count of rows the
transcript has dropped since. A row is one logical line: an unwrapped line, one line of a `pre` (today a whole `pre` is one row), one
table row, or an image. The transcript counts dropped rows by the same rule.

`col` counts characters of the row's text; the row's length is the position at its end.
A character of zero width belongs to the one before it, and a caret, a selection end
and a mouse hit only ever stop at the start of such a group.

Row text is what is copied:

- a line, or a line of a `pre`: its characters;
- a table row: the row as it stood on the terminal, cells at their source columns
  with spaces between. Laid table text already carries source columns, so hits,
  painting and copying agree;
- an image: one position and no text;
- a terminal's columns that hold nothing of their own are no text: the second column of
  a double-width character, and the one at a row's end that such a character did not
  fit. They are columns, so painting and hits count them, and `Lines::at` answers
  `REST` for them, which joins the character before. Copying, searching and the word
  rules leave them out.

The terminal keeps one character in a cell. A combining mark becomes one character with
the letter before it where Unicode has one for the two (e and U+0301 are U+00E9), and a
tile's text is read, found and copied so: the same text to Unicode, not the same bytes. A
mark for which there is none is dropped (S29-445). The console renderer's transcript has
every character as it came.

## 4. Word rules shared with Nora

`usr/lib/textnav`, a `no_std` crate with no dependencies, holds what Nora has today in
`text.rs`: the character classes (blank; alphanumeric or `_`; punctuation), `w` `W` `e`
`b`, and the word under a position. It reads text through

    trait Lines { rows(), len(row), at(row, col) }

Nora's `TextBuffer` and an `Inspection` implement it. Nora's methods delegate and its
tests stay as they are, which is the proof that the move changed nothing.

`w` `b` `e`, `0` `$` and `h` `l` follow the text. `j` and `k` follow displayed rows and
remember the x they started from.

## 5. Keys

One pure state machine in `input.rs`, used by tiles and the console renderer, holding
a count and a pending prefix (`g`, Space, `]`, `[`). The table is section 5 of the
approved text. Beyond it:

- `0` is a digit only while a count is being typed.
- Motions repeat while a key is held; everything else acts once per press.
- An unfinished prefix is dropped by any key that does not complete it, and by Escape,
  which then does nothing else.
- Bare editing keys (`d` `u` `x` `c` `o` `a` ...) show READ ONLY in the bar. Any other
  key does nothing. No key of NOR or VIS reaches the shell.
- A copy with no selection takes the logical line.
- **A key that was the reader's when it went down is the reader's until it comes up**
  (`HeldKey`). The Escape or the `i` that ends an inspection repeats while it is held,
  and none of those repeats is a program's. The other way round, a held Escape that
  went to a program does not begin an inspection.
- Ctrl+Shift+Escape is taken by the tile itself. The compositor's bindings all have
  Super, so none can be the same key. A config can give the action a second one, by
  the name `inspect`, in the compositor's table, whose own check then applies; it
  arrives as the history chord does (HALCYON-INSTRUMENT.md 9.3).

`w` and `b` stop stepping over objects; `]o` and `[o` do that. The scenarios and the
manual page that press `w` for an object change in the same commit.

## 6. Painting

As approved on October 2. VIS fills the real extent of each selected character and
outlines the moving end. NOR fills the character's laid width and draws its glyph again
in contrasting ink. A line's end, where there is no character, gets the width of an `n`:
a space of a proportional face is hardly wider than INS's bar. INS keeps its bar.
Colours come from `DisplayMode::colors`. The row bands go.

Geometry comes from the laid text's own pen positions, so kerning, wrapping and
proportional type need no second calculation: from a row and two columns to rectangles,
and from a point to a row and column (the nearest line; past its end, its last
position).

## 7. Search

`/` opens a query in the bar (CMD). Literal, case-sensitive UTF-8, at most 4096 bytes;
a longer one is refused and says so. The view follows the first match while typing;
Enter accepts it, Escape restores the caret, the selection and the scroll position.
`n` and `N` go on, and the bar says when a search wraps. A search examines a bounded
amount of text per turn of the event loop and continues on the next, so a long history
does not delay a key. It covers the frozen view and nothing newer.

As built (`usr/halcyond/src/find.rs`, `Inspection::{key, search}`):

- A match lies within one row: a query has no line break in it. The first match is the
  one that starts after the character the caret is on, as in Nora.
- The preview always starts from where `/` was typed, so what a query leads to depends
  on its text alone. With no match the caret is back there. Backspace on an empty query,
  like Escape, gives it up; Enter on an empty one changes nothing.
- The keys that edit a query drop an unfinished search and begin the next. After Enter,
  `n` or `N` the tile takes no further event until the search has ended, because the
  next key starts from its result; other tiles go on meanwhile. So typing ahead of a
  search always does what typing after it does.
- A turn reads at most 65,536 characters. The scan is Knuth-Morris-Pratt, which can stop
  and go on between any two characters and reads none twice, whatever the query is.
- A count goes to `n` and `N` as to any motion. Once round, only the remainder counts.
  A scan goes on past a match with what it has read, so a counted search costs one
  reading of the text a round, however many matches lie on it and however long they are.
- The query is kept for the tile's next inspection. While it is typed, the bar shows its
  end, a bar after it, and NO MATCH or SEARCH WRAPPED for as long as that is so.

## 8. Mouse

Press, move further than a small distance, release: a selection, entering NOR first.
Release ends the drag, not the selection. A double click selects a word, a triple click
a logical line. In NOR a plain click places the caret and drops the selection. In INS a
plain click on text does nothing: it must not take the keyboard from the shell.

A click on an object opens its menu when the button is released, so a drag may begin on
one. An application that asked for mouse reports keeps them.

As built (`usr/halcyond/src/mouse.rs`, `Tile::{pointer, press, drag, release}`):

- **The press freezes the view, unseen.** Output goes on while the button is down, and
  what the reader pressed on may have scrolled away before the press turns out to be a
  drag. A drag begins in the view of the press, and shows it again, as far from the end as
  it was; a click in INS drops it. It is charged to the tile's budget only when it is shown,
  for a click must cost no history; so is what of an ended block changes while the button is
  down. What the budget drops meanwhile goes from it at once, or
  a button held down would keep all that the budget lets go of.
- A press becomes a drag 4 logical pixels away from where it was made. Two presses within
  that distance and 500 ms follow each other, as on a divider. The second selects its word
  at once, the third its line, the fourth is a first one again. A drag from the second or
  third goes on by whole words or lines, and the one it began on stays whole.
- Both ends of a selection are included, as with `v`. The caret is the end that moves.
- A point between lines, or beside the text, counts as the nearest place there is.
- At the view's first or last row of pixels a drag goes on by a line every 40 ms, and by a
  line more each second it is held there. The pointer cannot tell how far past the edge it
  is: the compositor hands a surface no place outside itself (TAPESTRY.md).
- A click in NOR puts the caret on an object as well as opening its menu. The press after a
  menu is a first one. Where no menu opened, a second press on the object selects its word.
- A press while a search text is typed gives the text up, and the view stays where it is:
  what is pressed on must not move.
- Entering or leaving NOR by a key, a resize or another theme ends the press. So does a
  surface of another size, though the grid stays as it was, and the compositor's word
  that the pointer left (TEV_PTR_LEAVE): it stands before every release that nobody made
  on the tile, after which the release does nothing, and comes as soon as the tile leaves
  the screen, so a drag held at its edge does not go on there unseen.
- A press waits while a program holds its frame (a synchronized update), as a key or the
  `inspect` action that begins an inspection does, and so does what follows it on that
  tile. The view it freezes is a whole one. At a tile that has yet to show its first
  picture, or the first at a new size, a press is dropped and a key waits for the picture
  (TAPESTRY-STORAGE.md).
- No program is told of the mouse yet: the terminal knows no mouse reports. In a
  full-screen program's screen a drag does nothing.

## 9. Copying

Space `y` copies to the session's clipboard. The text is the selection's characters
with one LF between logical lines. Soft wraps, Beacon markup, colours and prompt
decoration are not in it. Space `p` returns to INS and sends the key by which ut
fetches the clipboard itself (vote 52, Alt-P), so no clipboard byte crosses the
terminal.

- **Whole or not at all.** The text is measured before it is made. Over 1 MiB the bar
  says so, and nothing is copied. The clipboard refuses control characters.
- **A refused copy gives the selection back.** `Space y` drops the selection when it
  hands the text over. If the clipboard then does not take it, the selection is there
  again, unless the reader has pressed another key or made another one meanwhile.
- **The session's own call.** Section 7 of the approved text has internal calls made by
  the renderer, not by an invented application peer. The tile hands the text to the
  service that owns the clipboard, which publishes it in one step.
- **What admits it** is the key. The compositor gives a key only to the focused tile of
  the normal seat, so a key that arrived is its decision, made in its own order. No
  focus check follows, so a copy is not lost because focus moved on right after it.
  The seat is asked when the copy is published: from the moment the service knows of a
  trusted episode until its end, nothing is copied, and a copy that waited is refused.
- **Against an application's copy** still being admitted, the reader's goes first and the
  application is told of a conflict. A paste being admitted keeps the text it pinned.
- **Space `p`** pastes only where ut can take it: the tile's program runs, its normal
  screen is shown and no command is running. Otherwise the bar says NO PROMPT TO PASTE
  AT and the view stays.
- **An object's command** is typed for the reader too, so it asks for the same: from
  the menu, whether a key or a click opened it, and once more when the command is
  chosen. Otherwise the bar says NO PROMPT TO RUN AT. The console renderer types its
  commands and its register ahead, as it always has: it runs no full-screen program.
- **`y` and `p` alone** have nothing to do in a tile, whose register has no route into
  ut (section 10). The bar names the key that does it and the selection stays. In the
  console renderer, which types its register at the prompt, they work.
- **Without a session clipboard** all four say so. That is every image today but the
  one built to qualify it.

## 10. Decided by the operator

On 2026-12-25, each as built (`dec-2026-12-25-transcript-selection`):

1. **`y` and `p` in a transcript** each name their key with Space and do nothing else,
   and a tile keeps no register. The register would have no route into ut: ut takes no
   bracketed paste, paste is never replayed keys, and Alt-P fetches the shared
   clipboard. The other choice was a new operation by which ut fetches the register.
2. **Expired history** leaves the tile in NOR and drops only what expired (section 2
   above). The approved text said to cancel the inspection: the tile would fall back to
   INS and the reader's next `j` would go to the shell. Its section 6 is corrected.
3. **What admits a reader's own copy** is the key (section 9 above). The approved text
   had the compositor check focus for every copy. The other choice was a new request on
   the compositor's control channel, which would refuse a copy when focus moved on
   before the check. Its section 9 now says so.

## 11. Order

Each step is its own commit with its host tests, and each new test is shown to fail
against a planted fault.

Steps a to e are built (2026-12-24), the findings of both audit rounds are fixed, and all
of it has run in a guest (2026-12-25). A tile whose program has ended is inspected since b.
On 2026-12-29 it was moved over one flow of history and screen and over the wheel, which
main had got meanwhile; section 2 is of that day, as its review left it.

| Step | What |
|---|---|
| a | `textnav`; Nora on it |
| b | `inspect.rs`, geometry, painting, the key machine; tiles and console on them; the row-following machinery removed; scenarios changed |
| c | Search |
| d | Mouse |
| e | The clipboard's keys, the Inspect chord |
| f | A witness scenario in a real session, the manual, the dossiers, an audit round |

The witness is HI-3's row in the approved plan: mixed Beacon, Unicode and wrapped
text, output that continues while text is selected, history that expires, and a paste
that submits nothing.

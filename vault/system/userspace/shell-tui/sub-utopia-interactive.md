---
id: sub-utopia-interactive
type: sub
title: "ut's interactive layer — the line editor, the REPL loop, and the console the shell must hand back"
parent: moc-userspace-shell-tui
code:
  - usr/utopia/libutopia/src/line_editor.rs
  - usr/utopia/libutopia/src/repl.rs
  - usr/utopia/libutopia/src/invocation.rs
  - usr/utopia/shell/src/clip_host.rs
  - usr/utopia/libutopia/src/completion.rs
  - usr/utopia/libutopia/src/palette.rs
  - usr/utopia/libutopia/src/ansi.rs
  - usr/utopia/libutopia/src/path.rs
  - usr/utopia/libutopia/src/lib.rs
  - usr/utopia/shell/src/main.rs
  - usr/u-repl-test/src/main.rs
audit: light
guarded-by: [inv-i9, inv-i19, inv-i20, inv-i27]
validated-by: [prose, gate-interactive]
locks: []
hazards: []
abis: []
design: []
created: 2026-08-03
updated: 2026-12-31
area: userspace
---
## Graphical elevation banner

The interactive shell writes its banner through live stdout so a newly
conferred Imperium shell appears inside its Halcyon terminal. The early boot
probe without live stdout retains the kernel-console fallback. Elevated prompt
state comes from the kernel scope through [[sub-imperium]]; the shell does not
read or draw the trusted authorization prompt.

## Purpose

The surface a person actually touches. [[sub-utopia-parser]] turns text into an
AST and [[sub-utopia-eval]] turns the AST into effects; this layer produces the
text in the first place — it reads bytes from a terminal, maintains an editable
line, paints it back, and decides when a line is finished.

Three tiers, deliberately separable. The **line editor** is a pure state machine:
bytes in, `EditorAction` out, no syscall anywhere. The **REPL** is fd-agnostic: it
consumes an already-read byte chunk and writes its rendering to an injected sink,
so it can be driven from a `Vec<u8>` in a test. Only the **`ut` binary** owns real
file descriptors, and it is the thinnest of the three.

What makes the layer more than presentation is that it owns the console's *mode*.
The editor draws its own echo, so the shell must put the terminal into raw
byte-at-a-time with kernel echo off — a state the user cannot type their way out
of — and must put it back around every foreground child and at every exit. That
is not a capability question: nothing in the kernel stops the shell from getting
it wrong, and a native binary is `panic = abort`, so a crashed child's own
cleanup never runs. The shell is the authoritative restorer of a console it does
not own.

## Contract

**The editor is pure.** `feed_byte`/`feed_bytes` take bytes and return an
`EditorAction`; `render(prompt)` returns a `String` of terminal bytes. Nothing in
`line_editor.rs` performs I/O, and the module holds no fd. A caller that never
installs a completion source or a command index gets byte-identical output to one
that does — both `set_completion_source` and `set_known_commands` default to
inert, which is what keeps the host tests and the bare-spawn boot check stable.

**The REPL is fd-agnostic.** `Repl::feed(bytes, out)` returns `Some(exit_code)`
when the session should end. Rendering goes to the injected sink; evaluation
*output* does not — a builtin's or a child's stdout goes to fd 1 directly. On a
real terminal `out` *is* fd 1, so the two interleave correctly; in a test the sink
captures only the shell's own painting.

**A read is drawn as it was typed, however many bytes it has.** A session on a
terminal of its own reads one byte at a time, but the console session takes what
is there, and that can be a whole command with its Enter, or two. `Repl::feed`
gives the editor one byte at a time, draws what is typed so far before a control
byte (every byte that can take the line away is one, or begins with one), and
draws once more at the read's end. So an edit stands on the screen as after as many
single reads, and a long read without a control byte costs one draw. Two things differ.
A search whose first letters find a match of more rows than all its letters do is drawn
once, so at the bottom of the screen it does not scroll for the longer one. And a read with many
control bytes costs more than the one draw that it had before 2026-12-31, though never more
than its bytes read one by one: the console's read has at most 256.

**`ut` owns the descriptors** and the startup order. It decides whether this is a
session (a live fd 1) or the bare-spawn boot check, opens the note queue, runs the
session dance, installs completion and history, and drives the poll loop. At its end it closes
fd 1 and says what that close refused ([[sub-utopia-eval]]).

**`$cwd` starts as the kernel's cwd, in every mode.** `Env` initialises `$cwd`
to `/`, and `cd`, a relative glob and the prompt all read that variable rather
than the kernel. So the first thing `ut` does after `Repl::new()` is
`Repl::adopt_kernel_cwd()`: a `SYS_GETCWD`, and the answer into `$cwd`. It syncs
the variable only; it never chdirs. `--home` then overrides it on a login
shell. A shell spawned without `--home` keeps the directory its parent was in:
imperium's elevated shell, haul's sub-shell, a nested `ut`, and a `#!` script,
through `run_script`. Before 2026-09-23 only script mode adopted it. An
interactive shell started away from `/` joined `cd imcwd-dir` onto `/`, walked
the root for `*`, and showed `/` in its prompt, while its children ran in the
real directory. A failed read keeps `/`, as before.

A nested foreground shell keeps the PTY's existing controlling session. The
kernel-gated `TTY_GET_FG` proves membership; the caller must already be in the
foreground group. It establishes its own group and seats that group before
opening the same control/readiness siblings. It does not call `setsid` and then
try to acquire an already-owned terminal. This applies equally to a plain nested
`ut` and Imperium's elevated shell, preserving job control, Beacon and palette
roles while keeping Ctrl-C off the waiting parent tool's group.

The membership check WAITS, bounded at 500 ms. A parent that seats a job after
starting it, as a fork-and-exec shell may, can be late, and a child that samples
the foreground once at startup would read its parent's group and refuse itself;
a start that is genuinely in the background never converges and is refused at
the bound. ut's own jobs have the terminal from birth ([[sub-utopia-eval]]), and
`caps-probe`'s seat probe fails when its first look does not find it.

**The session's beacon tier is inherited, not probed (H-4d).** Part of the session
dance is reading `/env/BEACON` -- the render tier its pts host declared and the
kernel deep-copied in at spawn (a tile's `kaua-term --beacon rich` is the word; the
console's own `/dev/beacon` leaf describes a *different* renderer and is not
consulted for a tile). If the inherited word is `rich` AND stdout is a terminal
(`libthyla-rs::stdout_is_terminal()`, i.e. the console `'c'` OR a pts slave `'t'`),
`ut` arms its transcript zones (`set_beacon_rich`); otherwise it stays plain. It is
decided once at startup -- a tile's tier is fixed for its host's life, so there is
no per-prompt re-read. Degradation as everywhere: an unadvertised word or a
non-terminal fd yields plain.

**The width is read again after every command.** The session shell learns its terminal's width at
the start (`probe_winsize`): from the ctl of its pts, or from `/dev/winsize`, and only when the
console's says `0 0` by the size question, whose answer the line editor's parser takes. `tty:winch`
goes to the foreground group. A resize at the prompt reaches the shell, which reads the size again. One under a
command reaches the command's group, or is dropped with the other notes when the shell drains them
after it. So `learn_width` reads the file before each prompt, and beside a job's report. A shell that kept the old
width drew a wrapped line again below itself or erased output above it. `nora-tile.exp` is the
witness: it resizes a tile under nora and types a line that wraps once nora has gone. On a serial console the
file has no size, and the answer from the start stands. F3 with a modifier has the shape of that answer
and is not taken for one ([[sub-kaua]]). A cursor report is taken for the size only
when the shell has asked for one (`asks_size`), each question for one report, and none once a file
has given the size: the answer to a program that asked and has ended comes to the shell as well.

**A prompt begins on a row of its own (2026-12-28).** The prompt erases the row it begins on, so the last
line of a command that ended without a line break was gone as soon as it was written: `cat` of a file of one
such line showed nothing. `fresh_row` writes `ESC[m`, `ESC[?7h`, a row's width of blanks and `\r` after a
command, after a note's handler, before the report of a job that ended or stopped, and before a session's
first prompt. The prompt erases from there; before a report ut writes that `ESC[J` itself, for it is what
makes the blanks no text ([[sub-lib-vt]]). From the middle of a
row that ends at the start of the next one; from column 0 it ends where it began. The shell cannot ask for
the column: children write to the terminal themselves. zsh does the same, with a sign at the end of the
unfinished line; there is none here, since it would be copied with the text. The blanks lie inside the output
zone, before the exit mark.

They are written where a grid with a right edge shows them: not to a file or a pipe (`set_on_terminal`), and
not on a console that draws zones, whose screen is halcyond's transcript: it has no edge to go round, and ends
the line with the zone. The line is still lost where the width is unknown (a serial console that gave no size)
or over 4096, where the terminal is wider than the shell takes it to be, with the cursor on the last row below
a scroll region that a program left, and behind an escape sequence that a program did not finish. A terminal
that is narrower gets an empty row before each prompt instead; that lasts where the width came from the
terminal's one answer at the start and the window was made smaller since.

The host tests put a command's text and the prompt after it on a [[sub-lib-vt]] screen; `ls-last-line.exp` is
the image's own shell, at two widths; halcyond's `a_last_line_without_a_line_break_is_a_line_of_the_output`
holds what a tile keeps of it.

**Degradation is the house style.** Every optional facility — completion, history,
the pts dance, the consctl mode-set, `$home` — fails to *absent*, never to fatal.
A missing home leaves history in memory; a failed `/bin` scan leaves builtins and
aliases completable; a rejected mode-set leaves the shell in whatever mode it
inherited. Nothing in this layer can fail startup.

## Mechanism

**Elevated prompt and hangup (2026-09-17).** The REPL obtains its scope
from `/proc` and renders the fasces through [[sub-imperium]]. Outside a scope
it retains main's Instrument prompt behavior. Session hangup exits the console
shell. The evaluator's foreground input passthrough prevents the waiting parent
from discarding bytes intended for the trusted corvus episode.


**The byte pipeline.** `ParserState` is a five-state machine: `Ground`, `Escape`,
`Csi`, `Ss3`, `Utf8`. Alt-P (`ESC p`) yields `EditorAction::PasteWanted`; it changes nothing and holds no clipboard (AS-4e, vote 52). `Repl` keeps the wish and an edit counter, and `usr/utopia/shell/src/clip_host.rs` opens one private ring per paste, reads `HALCYON_INTERACTION` then, and drops the ring when the answer comes or the edit ends. `Repl::feed_announcing` tells the binary a line was accepted before it runs, so a foreground command never holds a ring its loop cannot pump. `LineEditor::paste_text` lands text at the cursor whole or not at all: past `MAX_BUFFER_LEN`, with a tab or control character (`render` echoes the buffer as it is), or without memory for it, it refuses and `Repl::notice` says so above the prompt. A line feed stays in the buffer and nothing submits. Witness: `ls-ut-paste`, which passed (313 s) on a ci image with private rings in the whole-fleet run of 2026-11-13 at 7da0341f4. Ground maps C0 controls to emacs bindings (`Ctrl-A/E/B/F/K/U/W/Y/D`,
`Ctrl-C`, `Ctrl-L`, `Ctrl-R`, Tab) and enters `Escape` on ESC or `Utf8` on a
multi-byte leading byte. CSI collects up to four numeric parameters and dispatches
on the final byte (arrows, Home/End, Delete via `CSI 3~`). `Ss3` (ESC `O`) takes one byte more: the same
arrows from a terminal in application mode, and F1 to F4, which mean nothing here. Until 2026-12-28 the
state was missing and F1 typed a `P`. A control byte ends either sequence and does what it does in
Ground: Enter after a lone `ESC O` or `ESC [` accepts the line. A stray ESC aborts to
Ground; an invalid UTF-8 continuation drops the sequence rather than inserting
garbage. Because a paste arrives byte-at-a-time, the UTF-8 state is what lets a
multi-byte character be inserted as one `char` rather than four broken ones.

**Deciding a line is finished.** Enter does not submit unconditionally. `balance()`
walks the buffer once tracking per-type bracket depth, single- and double-quote
state, backslash escapes, `#` comments, and whether the buffer ends in an
unescaped backslash. Unbalanced means insert a newline instead of submitting; a
trailing backslash is stripped before the newline (the rc/sh continuation). Depth
counters are signed, and `is_balanced` treats negative depth as balanced — a stray
`}` submits and lets the parser produce a real error, which is the natural shell
experience. The tracker is deliberately *not* a tokenizer; [[sub-utopia-parser]]
is authoritative, and this only has to decide "more input?". It does know `$#name` and
`$"name`, which it would otherwise read as a comment and a quote. A heredoc's finished body
is removed before the walk, since no quote or bracket in it opens anything. The parser then
decides: if it says more input would finish the line (`if (c)`, `a &&`, `cat <<EOF`,
`try { a }`), Enter waits. If it accepts the line, only `[` and a trailing `\` still wait,
because they are this editor's own rules, and whatever else the walk finds open is its own
misreading of a comment or a quote inside a substitution. If it refuses the line, the walk
decides, so an unclosed quote waits; a refused line the walk misreads waits too, until Ctrl-C.

**Rendering.** Single-line is `\r` + erase-to-end-of-line + prompt + buffer, then
`\r` and a cursor-right to `prompt_width + visible_columns_before_cursor`.
Multi-line emits the prompt on line 0 and a continuation prefix on each subsequent
line — padding plus a `⋮` at `prompt_width - 2` so the user's text aligns down the
column — then moves up to the cursor's line and right to its column. All column
arithmetic runs through `ansi::visible_width`, which treats CSI sequences as
zero-width, so inserting colour escapes cannot disturb the cursor.

**Command-line validity colouring.** `colorize_line0` takes line 0's first token
and binary-searches the installed command index: found renders `Fen` (green),
missing renders `Cinnabar` (red), live as the user types. A token containing `/` is
left uncoloured — a command-by-path is something a *name* index cannot speak to,
so it is left default rather than mis-flagged. An empty index disables colouring
entirely.

**Completion.** Tab dispatches to a `CompletionSource`. `ShellCompletionSource`
reads the word under the cursor as the lexer will (below) and classifies it: a
name with no `/` in command position — the first word of a command, after
`| ; & { (`, a newline, or inside a `$(` — completes against the command index;
anything else — a later argument, a redirect's target, or a command-by-path —
splits the name at its last `/` and reads the directory live. `cd` restricts to
directories, keyed on the command the word belongs to, so `ls; cd <TAB>`
restricts and a quoted `'cd'` counts. Each candidate carries its terminator, a
space for a command or file and `/` for a directory, so a unique pick lands ready
for the next token and a directory can be drilled with a second Tab. The source,
not the engine, supplies what every match shares (`extension`), already spelled
for the line; the engine applies it, and when there is none it enters the
zsh-style cycling menu — apply candidate 0, emit `MenuShow`, and the editor's
own render paints a one-line strip below the block (below). Tab cycles, Shift+Tab
(`CSI Z`) goes back and is a Tab where no menu is, Enter
finalizes without submitting, any other key dismisses and is re-dispatched.

**The directory read is injected, not called (2026-09-23).** The source reads
directories through a `ListDir` -- `fn(dir, visit)`, calling `visit(name,
is_dir)` once per entry. `ShellCompletionSource::new` hands in the live
`fs::read_dir` (the one `backend`-gated item left in the module); the unit tests
hand in a fixed tree, so path completion -- routing, terminators, `cd`'s
directories-only rule, dotfile hiding, the directory prefix -- is tested on the
host rather than only at boot. It STREAMS rather than returning a listing so the
source holds at most 256 names however large the directory is. The seam's first
version let the visitor stop the read at the cap, and a test pinned that it did;
that stop was the defect the next paragraph records, and the test now pins the
opposite (`the_cap_bounds_what_is_held_not_what_is_read`: 300 entries read, 256
held, 44 counted). The seam also exposed a test
that could not fail: `command_token_with_slash_is_not_command_completion` asserted
an EMPTY result for `./scr`, which is what BOTH routes return -- the index cannot
hold a name with a `/` -- so a sabotage sending slash tokens to the index passed
it. It now asserts `./script` from the tree, and that sabotage fails it.

**The cap bounds what is held, never what is matched (2026-09-23).** Both
completion paths used to stop collecting at 256 matches, and the engine extended
the line to the longest common prefix of whatever it was handed -- so in a
directory, or an index, of more than 256 matches, Tab could extend the line past
matches the cap had dropped, leaving them unreachable. The path path collected in
filesystem order and sorted afterwards; the command path's index is already
sorted, and this dossier used to call it unaffected for that reason. It was not:
the first 256 of a sorted set can share a longer prefix than the whole set does
(`aa000`..`aa299` plus `ab`: the first 256 share `aa`, all of them only `a`).
Deterministic is not correct. Both failing tests were written before the fix
(`tab_never_extends_past_a_match_the_cap_left_out`,
`a_sorted_command_index_is_not_safe_either`) and both reproduced it.

The prior art is unanimous that the prefix must come from every match: bash,
zsh and Plan 9's `libcomplete` all read the whole directory and extend to the
common prefix of all of it. zsh's `LISTMAX`, the cap this one was modelled on,
bounds only what is *listed*, and UT-NORA-ERGONOMICS.md specified exactly that
for this menu: "show N + ... M more". The as-built capped the matching and dropped
the count. Now:

- A `Gather` (in `completion.rs`) sees every match, keeps the first 256
  alphabetically in a max-heap, counts the rest, and tracks the least and the
  greatest match. The longest common prefix of a set is that of its least and
  greatest members, so the prefix every match shares costs two extra strings
  rather than every match. Which entries are kept depends only on their names,
  never on read order.
- `Completions` carries that prefix, spelled, as `extension`, and the number of
  matches it does not list as `unlisted`. (This first landed as an `extent` --
  `Complete` or `Truncated { unlisted, shared }` -- with the engine computing the
  prefix itself for a complete set; the quoting fix below moved all of it to the
  source.) A lone listed candidate of a larger set is not taken as the unique
  completion.
- `MenuShow` carries `unlisted`, and `menu_strip` ends the strip with `+N more`
  in the `Path` ink. The window's `<` / `>` mean "cycle to see more"; the count
  means "no Tab reaches these", and without it a partial menu reads as the whole
  set. The window gives way to the count, and the strip keeps to one row of
  the terminal (below).

The heap keeps the worst case at O(log 256) per entry even for a directory read in
reverse order, and a candidate is copied only when it is kept. Ten sabotages were
run against the change and all ten are caught; the first run caught nine, and the
tenth -- not budgeting the count's columns -- exposed a test whose 19-column
candidates left slack either way. It now also drives two-column candidates, which
fill the window to within a column of its budget.

**The editor draws the strip, below its block, and comes back relatively
(2026-09-23).** The REPL used to paint it after the prompt with a save and restore
of the ABSOLUTE cursor position (`ESC 7`, `\r\n`, the strip, `ESC 8`). Wherever
the prompt sat on the bottom row -- where it lives once a session has filled the
screen -- the `\r\n` scrolled the screen and the restore returned to the strip's
row, not the prompt's: typing landed on the strip, every further Tab scrolled
again and left a copy of the prompt behind, and a dismiss left the last strip on
screen for good. Measured on `vt`, Halcyon's own terminal model, not argued: three
Tabs left three prompts. Nothing had seen it, because every gate asserts on the
bytes a render emits, never on the screen they leave. Two more faults sat in the
same four lines: the strip went below the CURSOR's row, which a completion in the
middle of a multi-line buffer leaves above other rows of the block, so it
overwrote them; and it assumed 80 columns, so in a narrow tile it wrapped and the
one-row erase left the rest.

Now `render` draws the strip whenever the editor is in `Menu` mode: down to the
block's last row, `\r\n` (scrolling if it must), the strip, then back up by a
relative count and across to the cursor's column -- relative moves are unaffected
by the scroll. The strip is clipped to one row short of the known width
(`clip_visible` measures as `ansi::visible_width` does), so it is always one row.
A key that leaves the menu always redraws, also one that changes nothing (Right at the
line's end), for the strip has to go.
The editor records where it drew it (`strip: Option<StripAt>`) and erases it
itself: the width-known render's erase-below takes it, the width-unknown render
erases it first, and `clear_menu()` gives the REPL the bytes to erase it before
the REPL moves the cursor on its own -- an accepted line's `\r\n`, a
notification. `reset_render_position` and `reset` forget it, because after the
caller has moved the cursor its recorded place names nothing. The REPL's
`menu_shown` flag is gone; the editor is the one owner.

**An edit is left from its last row.** Until 2026-12-31 an Enter, a Ctrl-C and a
notice wrote their `\r\n` from the cursor's row. With the cursor above the last row
of a wrapped or many-lined command (Home, then Enter) the output began on the
command's own next row and wrote over it. Every render records how many rows stand
`below` the cursor's, and `leave_block()` gives the bytes that go down there, the
strip erased. The REPL has one way out, `leave_edit`, and writes no `\r\n` of its
own from inside an edit. On a screen that got lower the strip may have no row any more: its
erase goes to the block's last row and makes one with a line feed, for a move down would stop
at the edge and take the edit's own last row.

**The reverse search is laid out as the edit is.** It used to clear the cursor's row
and write its line, so once that was wider than the screen each key left the rows
before it standing: a match of some 57 characters at 80 columns. `lay` is the one
function that puts a block on wrapped rows, for the edit and for the search, and
both record where it left the cursor, so going into a search from a wrapped edit and
back takes the whole of the other's block away.

**A search shows as much of its match as has room, and says what is missing.** Enter runs
the whole match. `search_shows` counts the rows below the search's own line, and where the
match has more it stops at the last line that fits and writes ` [+3 lines]` behind it; a line
that has no room even alone is cut between two letters and goes on with `...`. Until
2026-12-31 a match higher than the screen pushed the search itself off it, so nobody saw what
they were typing. Without a known width the search stays on one row: a match's first line and
the same mark. The rows come from where the width comes (`set_rows`): the pts's ctl,
`/dev/winsize`, or the terminal's report.

**Without a known width a row is a line of the text.** `render_unwrapped` goes up to
the row where the block on screen begins and erases the rows that it had more. Until
2026-12-31 it began at the cursor's row, so an edit of several lines came again one
row lower with each key. A line that is wider than the screen is still taken for one
row there: nothing better can be known. An edit of one line is written with the bytes
that it always had. The erase that takes the rows below with it goes out before the last
row's text: behind a text that ends in the last column the cursor still stands on its last
letter, and the erase would take that.

**A letter has the width that the terminal gives it.** `ansi::letters` takes it from
`vt::char_width`, the table of every display of ours, so a mark that joins the letter before it
has no column and a double-width letter has two. `Pen` puts one letter behind another as the
terminal does: a wide one that has no room left goes to the next row whole. Until 2026-12-31 each
`char` counted as one column. A name with its accents as characters of their own, as a program on
a Mac can write it into a shared folder, put the cursor too far right by their number, and in a
narrow window the edit was drawn over the line above it. A key goes over a letter with its marks,
and Backspace and Delete take both.

**A window that changes its size under an edit.** The terminal cuts the block's rows anew
at once ([[sub-lib-vt]], `reflow`); the shell hears of it by `tty:winch`. Until 2026-12-31 it
went on counting the rows of the old width: a wrapped command in a window made wider was
drawn over the last line of the output above it, and in one made narrower its first row stood
there twice. Every render now records what it drew by its lines and not by its rows
(`Drawn`: the cells of each letter, the blanks at its end, the line and the letter of the cursor), and
`set_size` counts the rows again from that (`recut`), by the rules of `reflow`: the cursor
keeps its cell, and the blanks at the end of a line's last row are gone (a mark over one goes
with it), except on a terminal that is sent Beacon frames, where a blank behind a frame is text
(`set_keeps_blanks`). Another height alone cuts the rows anew too: a last row that held nothing
but blanks is gone, and an edit that still counted it erased a row of the output above. The
shell follows its own tier there. One that is not rich, in a tile that another program has sent
frames, does not know that the blanks stay, and its first row can stand there twice. The
same count serves a width that comes to be known only after a block was drawn. The note's
path learns the width before it leaves the edit. A terminal that does not cut its rows anew
(xterm) is not served by this: no display of ours is one. Two changes that the shell hears of
as one are counted as one, which differs where a run of blanks went over a row's end.
`nora-tile.exp` is the witness in a guest: a wrapped line stands in a tile that gets wider and
narrower, and after each step a key shows it whole, once, below what stood above it.

`libutopia` depends on `vt` for the width of a letter, and its tests draw on it: the
bottom-row scroll and its control with room below, a paste that ends in the menu,
the strip below the block, a narrow tile, the erase before a notification, and a
render that leaves the menu erasing it unaided assert on the screen; an eighth
pins that a moved cursor forgets the strip. Eleven sabotages, all caught --
and the first run of them proved the scroll test blind: it fed `app` and Tab as ONE
read, so every action rendered the final state, and the erase before each redraw
moved up one row from the wrong position and landed on the prompt by luck. It now
feeds one byte per read, as typing arrives, and a separate test drives the paste.

**Completion reads the word as the lexer does, and spells what it inserts
(2026-09-23).** It used to find the word by the last blank before the cursor and
insert names byte for byte, so a file called `my file` completed to two words; a
name holding a quote, `$`, `;`, `|` or `#` broke the line, one holding `*`, `?`
or `[` expanded as a glob, and one holding an ESC went raw into the line and the
strip, and from there to the terminal -- under Halcyon, into a stream whose
escape frames are parsed. Three failing tests came first: a name with a space
completed to two words, and an ESC reached the line.

`word_at` now reads the word with the lexer's own rules. It is a second scanner,
because the lexer is built for complete input and completion is about the
incomplete kind -- an open quote, an escape the cursor has not finished -- but it
shares the lexer's character predicates (`is_word_char_byte` and the
variable-name pair, made `pub(crate)` for this), and `word_at_agrees_with_the_lexer`
checks that on complete input the two read the same word from the same byte.
It removes escapes and quotes to give the text a name must begin with; tracks
`$(`, `{`, `(`, `((`, `` `{ `` and process substitutions as nested levels; knows
the command position, the command a word belongs to, and a redirect's target;
and answers nothing where the lexer reads no standalone literal word -- a
comment, a `$var`, a double quote that expands, a heredoc tag, and
a word glued to what precedes it. That last is `$home/fo`, `~/fo`, `'a'b` and
`a^b`: ut joins adjacent pieces only with `^`, `~` and `=`, so `$home/fo` is two
words here (HAUL-DESIGN.md records the same fact for `$host!$port`), and
completing its second half as a path would complete the wrong word. The one
deliberate difference from the lexer: a `\` at the cursor is an escape not yet
finished, where the lexer, at the end of its input, keeps a literal backslash.

`quote_word` spells each match as rc and Plan 9's `%q` do: as it is when every
character is a lexer word character and the glob matcher's own `has_meta` finds
no meta; otherwise whole, in single quotes, with `''` for a quote. A double quote
the user opened is continued with its escapes (`\\`, `\"`, `\$`, `\t`,
`\n`), and a tab or newline, which only double quotes can spell, forces one. A
directory is left open with its `/` inside (`'my dir/`), as bash leaves it:
`'my dir'/` would be two words. A command named like a reserved word is quoted,
because bare the parser reads the keyword. Single quotes rather than bash's
backslashes for three reasons: they are the literal form scripture documents
(UTOPIA-SHELL-DESIGN.md 6.4, where backslash-in-a-word does not appear at all);
they are the heritage's; and when this was written a backslash-escaped glob
character still globbed in ut, because the escape was gone by the time
`glob_candidate` looked at the word. That was its own defect, found reading for
this one and fixed the same day: a word now keeps its backslash for the
evaluator ([[sub-utopia-parser]], [[sub-utopia-eval]]), so a backslash would
work -- single quotes stay because the first two reasons do.

The prefix every match shares is taken from the NAMES and then spelled --
readline's order. The pre-fix design note said the reverse ("quote before the
common prefix is taken, since quoting changes it") and it was wrong: spelled,
`'abc 2' ` and `abc1 ` share nothing though both names begin `abc`, and a
backslash-spelled prefix can end in half an escape, which would make the line a
continuation. Working one example caught it before any code. So the engine no
longer computes a prefix at all: `Extent` is gone, and the source hands over
`extension` and `unlisted` (the cap paragraph above).

A name holding a control character other than tab or newline has no spelling in
ut -- a single-quoted string would carry the raw byte, and the editor draws its
line verbatim. Such a match is counted among the unlisted but never listed or
inserted; it still bounds the shared prefix, which stops before its first
control character, so Tab never extends past a name it cannot write.

**What runs where.** Since the `backend` split (2026-09-22) the crate builds for
the host, and `line_editor`, `completion`, `palette`, `ansi` and `path` run their
unit tests under `tools/test-rust.sh`. `repl` -- the syscall loop -- stays
device-only, witnessed at boot by `u-repl-test`, whose step 8 also reads a REAL
directory through `ShellCompletionSource::new`, the one thing the host tests
cannot. The menu strip's renderer lived in `repl` too, so its two tests had never
run -- while `u-repl-test` described it as "host-tested". It moved into the line
editor (2026-09-23), where they run, and where `render` now draws the strip itself. The line editor's `ESC ESC` restarts the escape sequence (the VT rule)
and consumes the next byte as `ESC <byte>`, the slot reserved for Alt bindings;
its header documents the transition. That behaviour was once a failing test
(UT-EDIT-1) and the test was the side that was wrong.

**The command index is built once per accepted line** — builtins plus aliases plus
functions plus a cached scan of the five `$path` directories (`/bin`, `/goroot/bin`,
`/clade/bin`, `/viv/bin`, `/viv/abin`), sorted and deduped — and the
*same* sorted vector is handed to both the completion source and the validity
colouring. One index, two consumers, which is why a drift in it produces two
symptoms at once.

**Startup, in the order `ut` performs it, and the order matters.** Probe fd 1 to
discriminate a session from the boot check. Open the shell's note queue *first* —
the reason is written at both ends: once the session dance seats this shell as a
pts's foreground group, a `^C` posts `interrupt`, and a shell that is not yet
self-managing would be default-terminated by its very first keystroke. Then the
pts dance: if fd 0 is a pts slave, `setsid` → `t_tty_acquire(0)` →
`t_tty_set_fg(0, own_pgid)` → open `/dev/pts/<n>ctl` as the line-discipline fd. Any
partial failure degrades to the plain console path — no job control, no ldisc fd,
the shell still runs. On the console instead, the dance detects nothing and `ut`
uses login's forwarded `--consctl-fd`; a `!jc` gate keeps a stray forwarded fd from
clobbering the pts ctl. Either way the *same* `console_apply_default` writes the
*same* `PROMPT_MODE` vocabulary, defined once in `eval::console` and shared with
the foreground-child restore, so the two cannot drift apart.

**Who the terminal belongs to.** Under job control the pts is the line editor's at a
prompt and the command's from the moment a line is accepted. `set_line_running` writes
`CHILD_MODE` first thing in the Accept arm, before the announcement and before anything
is parsed or spawned, and `PROMPT_MODE` just before the next prompt is drawn. The gaps
between one line's commands stay cooked: `mode_after_child` is what every finished child
is followed by, so a child that left the terminal strange is corrected on either side. A
mode write does not reinterpret bytes already in the ring, so an Enter typed while the
pts is still raw stays a bare CR, and a line reader waits on a line that has ended. A
note handler at an idle prompt gets the same window around it, so a job writes no mode
of its own once it is running. A console session never moves the mode.

Under job control the loop reads one byte per read: what follows an Enter is the
command's, and bytes a shell has already read cannot be given back. A shell that leaves
writes `CHILD_MODE` (`leave_terminal`), so a nested one such as Imperium's hands its
parent's next command a cooked terminal. It also seats the group it found in front
(`JobControlState.found_pgid`), when it had made a group of its own: that one is empty
once the shell has gone, and every later reader would be in the background. It does both only while its own group has
the terminal: an outer shell takes it back when the program between the two stops, and must not lose it to that program.
The terminal is taken as the last step of `init_pts_session`, and only from the group the shell was started in, or from its
own where it leads that one (a job's first program, as in `ut | tee log`): a `^Z` can have stopped the job while the ctl was
opened. The kernel compares and seats in one step (`t_tty_set_fg_if`, PTY-DESIGN 4.3, [[sub-kernel-pts]]). A shell that is
refused goes back into the group it came from. `leave_terminal` gives the terminal back by the same call and expects its own
group: the mode it writes first goes to a server, and the terminal can be another's by the answer. No test on the device reaches either
refusal, whose moment is a call to that server; the kernel's tests have the comparison. On the device: `jc-probe`'s leg nested, a shell in a script that leaves once in front and once
with the outer shell in front (green on the Pi, 2026-12-25). A shell that runs a script file tells its evaluator whether it was started
with an input (`set_script_input`), which its commands then get ([[sub-utopia-eval]]). A pts read that ends on a line limit is a
known gap: a canonical read is not yet bounded to one line, and the line limit is 256
bytes (OPEN-BUGS 2026-11-03T23:41:33Z).

**The loop** polls fd 0 and the note fd together. A note wake is serviced first —
a finished background job prints `[N]+ Done`, an idle `Ctrl-C` cancels the line —
and a simultaneous keystroke repaints over the notification. A note fd that errors
is removed rather than allowed to spin, degrading notes to sync-point delivery. A
poll error falls through to the read, which surfaces the same EOF and breaks.

**Script mode is the REPL without the loop.** `ut SCRIPT [args…]` runs a file
non-interactively through `Repl::run_script(arg0, args, src)`, which shares the
`Env` and evaluator with the interactive path but strips everything this layer
adds: no line editor, no prompt, no notes loop, no banner, and no fd-0 read at
all. It binds the positional parameters (`0`/`1`/`2`/`*`) at the script's global
scope (mirroring a function call), sets `interactive = false` so a non-zero
`$status` **fail-fast-propagates** (scripture §8.9 — the opposite of the
interactive REPL, which suppresses it), evaluates the whole source in one
`eval_source` multi-statement parse (after `adopt_kernel_cwd`, since a
shebang spawn passes no `--home`), and returns the exit code (an explicit
`exit N` wins, else the last statement's `$status`; a parse/eval error is
reported on stderr and yields non-zero). A `#!/bin/ut` spawn arrives
here the same way — `ut <script> <args>` with no flags — so the shell-side
shebang ([[sub-utopia-eval]]) and script mode compose into a working `./s.ut`.

**One program (`ut --run PROGRAM [ARG...]`).** The hosts of a terminal start a
program through the shell, for only `ut` claims a pts and sets its line mode
([[dec-2026-12-25-the-shell-runs-a-tag]]). `rs_main` does the whole setup of a
session first (the note queue, the pts dance, the tier, `--home` with its `/tmp`),
but for the line mode, which is a command's from the start: what is typed while the
shell comes up is the program's, and an Enter that came raw would never end a line.
Then `Repl::run_program` runs the words as an accepted line runs, inside an output
zone with the command's mark. The
words go to `eval::run_program` as they are, past the parser, past functions and
built-ins. The program's status is the shell's, and the shell ends with it. If the
job list is not empty afterwards the program was stopped: completion, history, the
width and the first prompt follow, and the session is an ordinary one from there.
`tag-tile.exp` drives it in a tile.

**The command line** is read in one place, `invocation::parse`, which is pure:
options, then a script, `--run` with its words, or nothing. What follows the operand
belongs to it, also a word that looks like an option of the shell's; of an option
given twice the last counts, which `libhalcyon::tag::hosted` rests on; a word that
is no UTF-8 is refused, with status 2.

## Data structures

`LineEditor` — the buffer plus a byte cursor always on a UTF-8 boundary, the kill
buffer, in-memory history with a navigation position and a saved current line, the
parser state, the mode, a desired column for vertical navigation, an optional
boxed completion source, the command index, the known width, the row the last
render left the cursor on, and where a drawn menu strip sits (`StripAt { down,
col }`, relative to the cursor).

`LineEditorMode` — `Normal`, `Search { query, match_index, saved_buffer,
saved_cursor }`, and `Menu { candidates, selected, anchor, unlisted }`. The saved buffer is
how Ctrl-R cancels restore; the anchor is where the applied candidate begins.

`BalanceState` — three signed depths, two quote flags, and the trailing-backslash
flag.

`EditorAction` — `NoChange`, `Redraw`, `Accept(String)`, `Cancel`, `Eof`,
`ClearScreen`, `MenuShow { candidates, selected, unlisted }`.

`Completions` — a byte range to replace; the listed matches, each as the text
that replaces it; `extension`, what every match shares as that text, when it says
more than the buffer does; and `unlisted`, the matches no Tab reaches.

In `completion.rs`: `WordAt { start, text, quote, command_position, command }`,
the word the cursor ends with its quoting removed; `Quote` -- `Bare`, `Single` or
`Double`, how the user began the word and so how its completion is spelled;
`Gather { kept, unlisted, least, greatest }`, the capped heap of `(name,
is_dir)` plus the two names that bound the shared prefix; and the reader's
`Level` (one open code level: its closer, whether the next word begins a command,
the command's name, a pending redirect target) and `Dq` (a double quote being
read), stacked as `Frame`s.

`Repl` — the `Env`, the editor, the cached `/bin` scan, whether completion was
installed, and an optional history path.

`Role` and `Rgb` — nineteen semantic colour roles resolved by a `const fn` match.
The role *names* are the stable interface; hex is not, so a retheme changes one
file. Utopia's own disciplined programs use only four of the nineteen; the rest
exist for third-party and host-editor use, with the shell's validity colouring the
one deliberate exception.

## Concurrency

Single-threaded throughout, and no lock exists anywhere in this layer. The editor
is a value; the REPL owns it; `ut` drives one loop.

The concurrency that *does* exist is asynchronous note arrival, and it is handled
by ordering rather than locking. Notes reach the shell at three points: the poll
loop's idle service, a drain immediately before evaluating an accepted line, and a
drain after the command returns. The pre-evaluation drain is load-bearing and was
an audit finding — an `interrupt` queued while idle at the prompt, left in the
queue, would be forwarded by the next command's interruptible wait to a
just-spawned child and kill it spuriously. Draining first fires any handler and
discards an unhandled idle interrupt, so each command starts from a clean queue.

The layer consumes [[inv-i9]] rather than establishing it: the poll loop's
correctness rests on the kernel's readiness edges not being lost, which is the
console's deferred-wake relay and the note queue's wake.

## Invariants enforced

None of its own. This layer is a consumer:

- [[inv-i27]] — it is a client of the console, never an authority over it. The
  consctl fd is *forwarded* by login; the shell cannot mint one. Holding it confers
  the five mode flags and nothing else — not console attach, not the elevation
  gate.
- [[inv-i20]] — the pts dance is a sequence of kernel-gated calls, each of which
  can refuse; the shell's contribution is to attempt them in the right order and to
  degrade cleanly when one refuses.
- [[inv-i19]] — note delivery order and exactly-once consumption are the kernel's;
  the shell's obligation is to be self-managing *before* it becomes a signal target,
  which is the startup ordering above.
- [[inv-i9]] — the poll loop depends on readiness edges surviving the gap between
  sampling and blocking.

The one property this layer owes on its own is not an invariant with a number: the
console must end up cooked, with the cursor shown and the alternate screen left,
on every path out — clean exit, error, or a child that died mid-edit.

**No text that is not the shell's own drives the terminal from one of its lines.** The working directory in the
prompt, the words of a job or of a trace, an error's text and the name of a command that was not run go through
`ansi::shown`, which makes a `?` of each control character. A typed line and a script have one function for the text of
an error (`error_line`). The edit itself is drawn as it is, so it cannot hold
one: typing inserts none, `paste_text` refuses it, completion does not write it, and `push_history` leaves out a
line of `~/.ut_history` that has one, which only another program can have written. What a built-in prints as its
result (`pwd`) keeps its bytes, as a file's text does.

## Error paths

There is essentially one policy: absent, not fatal.

A missing `$home` returns `None` from the history path and no append ever happens.
An unreadable history file leaves history empty. A failed `/bin` scan leaves the
index with builtins, aliases and functions. A rejected consctl mode-set returns
false and the shell runs in whatever mode it inherited, printing a witness line
either way. Any step of the pts dance failing returns false and the whole session
falls back to the console path. A `read_dir` failure during completion yields no
candidates, so Tab is simply inert. A completion that would exceed the 64 KiB
buffer cap returns `NoChange` rather than truncating. A history append failure is
ignored entirely — append-only, so a torn write loses at most the trailing line.

The two paths that *do* end the session are Ctrl-D on an empty buffer (exit with
the last command's status) and a read returning EOF or an error. When that is the
very first read of a shell with a live stdout, the shell says so (`ut: the input ended
before anything was typed, so this shell ends`): what the console's shell starts gets an
input that has ended, so a second `ut` there draws a prompt and is gone, and the next line
typed goes to the first one.

## Performance

`balance()` is one pass per Enter. `render` is O(buffer) with a `visible_width`
pass over the prefix before the cursor. `refresh_command_index` runs after every
accepted line and is deliberately syscall-free — the `/bin` scan is cached at
install and only the alias and function tables are re-walked, then sorted and
deduped. Completion reads the line once up to the cursor to find the word, then
takes exactly one `read_dir` per Tab in argument position and none in command
position. The read runs to the end of the directory, however
large: the prefix every match shares cannot be known otherwise, and `ls` and glob
expansion read whole directories too. What the 256 cap bounds is memory -- at most
256 names held, each entry O(log 256) -- and the menu strip.

The history cap is 10 000 entries in memory, with on-disk history appended
line-by-line at `~/.ut_history`, mode 0600 — the encrypted home already gates
access, and the per-file mode is defence in depth against a future where it does
not.

## Prosecution

- **Does the console get restored on every path?** Including a child that aborts,
  a parse error, and Ctrl-D mid-edit. `panic = abort` means a child's own `Drop`
  never runs, so the shell is the only restorer.
- **Is the startup order preserved?** `open_notes` before the pts dance is a real
  precondition, not a preference: seating the shell as foreground makes it a signal
  target, and an un-self-managing target is terminated by its first `^C`.
- **Can `$cwd` and the kernel's cwd disagree?** The kernel's is where children run
  and what relative opens resolve against; `$cwd` is what `cd`, globs and the
  prompt use. Every mode adopts the kernel's at startup, before `--home`, and `cd`
  sets both. A new startup path must adopt too: u-6-test flow 9 witnesses the
  method from `/proc`, and ls-imperium arm (1b) the interactive call site. A
  plain assignment to `cwd` still moves only the variable.
- **Do the two console paths stay one grammar?** The console (`--consctl-fd`) and
  pts (`/dev/pts/<n>ctl`) paths must write the same mode vocabulary; the restore
  after a foreground child must be byte-identical to the prompt-mode apply.
- **Does the cursor arithmetic survive colour?** Every escape the shell inserts
  into a *measured* string must be CSI, because `visible_width` recognizes nothing
  else.
- **Is the command index the same set the resolver searches?** Two consumers read
  it — completion and validity colouring — so a divergence produces both a missing
  completion and a wrong colour.
- **Does every path that moves the cursor itself erase the strip first?** The
  editor knows where the strip is only relative to where its last render left
  the cursor. The REPL erases it before any action that leaves the menu and
  before a notification; a new path that writes `\r\n` without `leave_edit`
  strands a strip on screen, and writes over the rest of a wrapped command.
- **Does every source supply its own extension?** The engine takes no prefix
  from the candidates -- it cannot, since they are spelled -- so a source that
  leaves `extension` empty simply never extends, and one that computes it from
  a capped subset reintroduces the 2026-09-23 defect. Every capping source should
  go through `Gather`, which takes the prefix from every match's name.
- **Does every name the source inserts read back as itself?** Plain, quoted or
  double-quoted, the inserted word must lex to one token whose value is the name,
  not glued to its neighbour, not a keyword, not a glob. `AWKWARD` in the tests
  is the list of characters that have broken it; a new special character in the
  lexer belongs there too.
- **Do the two scanners still read one grammar?** `word_at` mirrors the lexer by
  hand for incomplete input. A lexer change to what a word is -- a new word
  character, a new quote or escape, a new gluing rule -- must change both, and
  `word_at_agrees_with_the_lexer` only covers the forms on its list. It compares
  `word_at`'s reading with the VALUE of the lexer's word (`lexer::unescape`),
  since the lexer's text keeps its escapes for the evaluator.
- **Are the editor's bounds defensive?** The buffer cap, the menu anchor's char
  boundaries, and the CSI parameter array are all fixed-size.

## Seams

- **Multi-line vertical navigation.** Up and Down are history-only; column-
  preserving cursor motion across a multi-line buffer is unbuilt (`desired_col`
  exists for it). This matches bash; zsh and fish do the other thing.
- **Non-CSI escapes are unrecognized by `visible_width`** — OSC and DCS would be
  over-counted. Currently safe only because nothing measured contains them.
- **The user's `prompt` function is not called.** `ut` emits a built-in default
  that mirrors the shipped rc prompt; capturing a user function's stdout needs rc
  loading plus function-output capture.
- **Path abbreviation is HOME-prefix only.** Bound-namespace abbreviation and
  width-budget middle-ellipsis truncation are unbuilt.
- **Multi-line history entries are not persisted** — an embedded newline would
  split into separate entries on reload, so such lines are skipped.
- **vi mode, bracketed paste, and modifier-key recognition** (Ctrl-arrow, Alt-x other than Alt-P)
  are unbuilt.

## Caveats

**The header of `repl.rs` denies a mechanism its only caller implements.** It
states that `/dev/cons` is "a blocking-read-only Dev with NO `.poll` hook", that
the `ut` loop therefore blocks in `read()`, and that the multi-fd poll across the
input and note fds is a later chunk's work. All three are false. `devcons` carries
a `.poll` slot; `ut` polls both fds and breaks out of the loop on an idle note; and
the comment at that loop says so by name — "LS-8a made /dev/cons pollable (a
`.poll` hook + the deferred poll-wake relay), so the shell now polls stdin AND its
own note fd together". The correction was written, and written by someone looking
at the same subject; it was simply written at the call site instead of at the claim.
See the arc note in [[chg-2026-08-03-utopia-interactive-sweep]].

**The completion index and the command resolver search the same five directories,
and nothing holds them together.** `install_completion` (`repl.rs`) scans `/bin`,
`/goroot/bin`, `/clade/bin`, `/viv/bin` and `/viv/abin`, describing itself as
"matching `resolve_command`'s search list so a resolvable command is a completable
one", and `resolve_command` (`eval/stmt.rs`) searches that list in that order. They
are two literals, and no test compares them. Until B-1d they disagreed by one
directory: the resolver also searched `/`, the initrd root, where the programs lived
until they moved to its `bin/`. Because the same index drives validity colouring, a
command reachable only via `/` would have failed to complete *and* rendered cinnabar
while running fine. That stayed latent (the session root held only data files, and
the one shell running from a root-level namespace, the bare-spawn boot check, never
installs completion), and B-1d removed `/` from the resolver. A later drift between
the two lists would show the same pair of symptoms, or their inverse: a name that
completes and colours as valid but does not run.

**A name holding a control character is unreachable by Tab.** ut has no quoted
form for one -- no `$'\e'` as zsh inserts -- so completion counts it among the
`+N more` and stops the shared prefix short of it; a glob reaches it. The menu's
count does not say why a name is unlisted, whether past the cap or unspellable.

**Tab leaves a quote open where a word goes on.** A directory, or a shared
prefix that needed quoting, is inserted with its quote open (`'my dir/`), as
bash does, so Enter on such a line continues it rather than submitting. The
alternative, closing the quote, would make anything typed next a separate word.

**Completion expands neither `$var` nor `~`.** A word glued to either completes
to nothing: in ut `$home/fo` is two words, and `~/fo` is one word whose leading
`~` only eval expands. Variable-name completion after `$` (scripture 11.5) is
unbuilt. The reader also does not track heredoc bodies, so Tab on a body line
completes shell words there, as bash's does.

**Construction snapshots again, now outside the eval modules.** `lib.rs` lists
`line_editor` under "modules deferred to later U-* chunks" four lines above the
`pub mod line_editor;` that declares it. `line_editor.rs` lists Tab completion as
deferred, fifty lines above the `MenuShow` variant that implements the menu, and
opens with the strategic claim that "v1.0 has no PTY surface" — the PTY arc has
landed, kernel seam and userspace server both. `path.rs` promises richer
abbreviation "at U-4 (the line editor)", which landed without it. This is the same
family as the eval-module headers and extends it to the crate's front door.

**The Bonfire palette rename reached the definition and nothing else.** The
migration commit touched exactly one file — `palette.rs`, which now opens "Bonfire
supersedes the U-1 *Pale Fire* palette". Twelve descriptions of the palette as
"Pale Fire" survive across seven files, including the shell's own `Cargo.toml` and
the banner in `main.rs`. Every colour is correct; every account of what the colours
are called is stale in six of the seven files that give one.

**`ansi.rs`'s CSI-only discipline now holds in the shell.** It documents that
non-CSI escapes would be over-counted and rests on "disciplined Utopia programs
emit only CSI 24-bit-color SGR + reset". The menu strip's `ESC 7` / `ESC 8` were
the shell's one exception, harmless only because the strip was never measured.
The 2026-09-23 strip fix removed both; a search of `libutopia` and the shell for
them finds none (the same search finds three lines in the old `repl.rs`).

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

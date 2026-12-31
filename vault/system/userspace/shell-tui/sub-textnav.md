---
id: sub-textnav
type: sub
title: "textnav -- what a word is, once for the editor and the transcript"
parent: moc-userspace-shell-tui
code:
  - usr/lib/textnav/src/lib.rs
  - usr/lib/textnav/Cargo.toml
audit: light
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/HALCYON-INTERACTION-TRANSCRIPT.md section 4"]
created: 2026-12-24
updated: 2026-12-31
area: userspace
---
## Purpose

The rules for `w`, `W`, `e`, `b` and the word under a position, in one place.
They were private to nora's text buffer. Halcyon's approved interaction design
gives the transcript the same motions, and two copies would come to disagree
about what a word is.

## Contract

A caller says how to read its text through `trait Lines`: how many lines, how
many characters in one, and the character at a column. Positions are (row,
column) in characters; the column equal to a line's length is the place after
its last character.

- A small word is a maximal run of one class: alphanumeric or `_` in any
  script, or anything else that is not blank. A long word is a maximal run of
  non-blanks. A line's end is a blank, so no word spans two lines.
- `word_forward` (`w`, `W` when `long`), `word_end` (`e`) and `word_back` (`b`)
  return the position they reach, and the end or the start of the text when
  there is no such word.
- `word_span` is the run around a position on its own line, both ends
  inclusive. A run of blanks counts. It is `None` only on an empty line.
- `next_pos` and `prev_pos` step one character, over line ends.

A character that takes no place of its own, a combining accent, is drawn over the
one before it. The two are one group of the first one's class, so an accent never
ends a word. `group_start` and `group_end` give the columns a caret and a selection
must stop at. Which characters those are is [[sub-lib-vt]]'s table, the one that
decides what gets a cell. `joins` answers it for one character, for a caller that
walks its own cells: the transcript begins an object's run at the first column with a
character of its own. Nora's motions, its `h` and `l` among them, and its edits follow this.

`Lines::group_edge` is what the two ask: the first or the last column of a group. The trait's own
form asks `at` for one column after the other. A text whose `at` walks the line gives its own, in
one walk, because a group can be as long as the line: with the common form a letter with 100,000
marks cost nora 376 ms a key.

`REST` (NUL) is what a `Lines` says of a column that has no character, as the second
column of a wide glyph in a terminal's row. It has no width, so by the same rule it is
part of the character before it. No terminal's text holds a NUL, for the terminal drops it. A file
can, and nora says another control character for it, so that it stays a character with a cell.

A position outside the text is answered, not followed: it has no character and
nothing after it.

## Mechanism

Each motion is a walk: step one character at a time, forward or back, while the
class under it passes a test. `e` and `b` are the same walk in two directions,
past blanks and then to the far edge of the run found there.

A walk reads each character a fixed number of times, whatever the text: the class of an
accent is the one before it, which the walk already has (`class_beside`). Asked for on
its own it is read back to its base, and a program can print a line, or a table row of a
million characters, that is one letter and its accents (S29-429).

## Data structures

`Pos` and the private `Class` (word, punctuation, blank). The end of the text
needs no class of its own: it is a blank with nothing after it.

## Concurrency

None. The crate holds nothing between calls.

## Invariants enforced

None of the numbered ones. Its own: a motion never leaves the text it was asked
about, because every step goes through `next_pos` or `prev_pos`.

## Error paths

None. A motion with nowhere to go returns where it stopped.

## Performance

The distance moved, times what the caller charges for one character. Nora's
buffer stores strings and pays the column's length for each; a transcript
indexes its cells.

## Prosecution

- **A `Lines` whose `len` and `at` disagree.** `len` bounds the steps and `at`
  names the class; a caller that counts bytes in one and characters in the other
  ends words in the wrong place.
- **The rules must stay here.** A motion written again in nora or in the
  transcript brings back the disagreement this crate removes.

The tests take every text of up to six characters over one of each class and a
line break (5461 of them), from every position, against the rules stated another
way: over one flat string, a word starts where a non-blank follows another class.
The host command is in the crate's `Cargo.toml`.

## Seams

- The transcript half of the design (HI-3) is the second user, on a side branch.

## Caveats

- **Languages written without spaces.** A run of Chinese or Japanese letters is
  one word: the rule looks at classes, not at a dictionary.
- **See also** [[sub-nora-engine]], the first user: its buffer implements `Lines`.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

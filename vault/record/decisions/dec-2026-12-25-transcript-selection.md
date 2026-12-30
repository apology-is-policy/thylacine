---
id: dec-2026-12-25-transcript-selection
type: dec
title: "Selecting text in a transcript: no register in a tile, expired history stays in NOR, the key admits a copy"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: [sub-halcyond]
created: 2026-12-25
---
## Fork

`docs/HALCYON-INTERACTION.md` (approved 2026-09-24) left one point open for text selection in a
terminal tile, and on two others the thing built differs from its words.

## Options

1. `y` and `p` in a tile: each names its Space key and does nothing else, or a new operation by
   which ut fetches a tile's register.
2. The history under an inspection expires: the tile stays in Normal mode and drops only what
   expired, or the inspection is cancelled as the approved text said.
3. A reader's own copy: the key that asks for it admits it, or the compositor is asked about focus
   for each copy.

## The call

The operator, 2026-12-25: the first of each, as built and as recommended.

## Rationale

A tile's register has no route into ut that is not replayed keys. An inspection that ends by itself
sends the reader's next key to the shell. A key reaches only the focused tile of the normal seat, so
it is the compositor's focus decision already; the seat is still asked when the copy is published.

An application's copy is not touched: its commit still needs the focus check of section 9.

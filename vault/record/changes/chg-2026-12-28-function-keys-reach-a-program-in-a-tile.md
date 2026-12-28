---
id: chg-2026-12-28-function-keys-reach-a-program-in-a-tile
type: chg
title: "Function keys, Shift+Tab and modified arrows reach a program"
date: 2026-12-28
arc: arc-mac-runner
commits: ["2e021ba9f"]
touched:
  - sub-aurora
  - sub-halcyond
  - sub-kaua-term
  - sub-stratum-session
  - sub-utopia-interactive
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
The operator wrote of the first walk that Shift+Tab does not arrive. Command-Tab was meant, most likely, for that is the key that opens the next tile of a stack and macOS keeps it. Reading the way of the plain Shift+Tab showed that it arrives as a Tab, and that the function keys do not arrive at all.

The gap had stood since the first session tile. Nora's keys were tested with a terminal that sends the bytes itself, and the seam's encoder with events made by hand; the one table between the compositor's event and the encoder had a test that listed what it knew.

There were three such tables: the tile's, and one in each console renderer. Curing the first would have left the other two, so there is one now, in the terminal's crate. Aurora's settings key, F10, had been free to take because no table knew it; it is kept out by name now, with its autorepeat.

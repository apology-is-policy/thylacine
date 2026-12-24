---
id: chg-2026-12-22-bound-picture
type: chg
title: "A closed window's picture leaves the display with it, whatever its client named last"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-tapestryd
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-22
---
The compositor kept which resource the device scans, and not whose picture it is. When a surface retired it looked that up through the client's present consent. A client that had withdrawn or changed its image, and closed before it presented again, left its last picture on the display until something else was bound ([[sub-tapestryd]]).

**What it is now.** Every accepted bind records the surface with the resource (`usr/tapestryd/src/bound.rs`), and `retire` asks that. Two tests in `retire` became one. The display is also turned off where nothing is to be shown and something is still bound, and a disable that a stall kept from the device is sent again.

**Found by** audit round 4 of the stall work (F1), which named the re-target. Withdrawing the image reaches the same state and needs no second buffer.

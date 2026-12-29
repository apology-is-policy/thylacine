---
id: chg-2026-12-29-the-wheel-in-a-low-tile
type: chg
title: "In Normal mode the wheel passes over nothing in a low tile"
date: 2026-12-29
arc: arc-mac-runner
commits: ["6936a0d0e"]
touched:
  - sub-halcyond
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-29
---
Review VVV found it with random tiles: a view of 60 pixels, a step of 42 and a picture of 60. The cure of the review before had looked at the cursor's own row only, and its test at one view of 200 pixels, where the wheel's step is small.

The same random test, with the cure in and a few hundred sessions more, found the line that is half in the history: no reviewer and no test of mine had looked at it.

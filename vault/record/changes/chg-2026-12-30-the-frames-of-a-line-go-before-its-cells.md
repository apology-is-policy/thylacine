---
id: chg-2026-12-30-the-frames-of-a-line-go-before-its-cells
type: chg
title: "The frames of a line go before its cells"
date: 2026-12-30
arc: arc-mac-runner
commits: ["a1e2c557c"]
touched:
  - sub-halcyond
  - sub-kaua-term
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-30
---
The order of the records is what tells a tile which cells belong to which block, and it stays so for whatever begins or ends one. For `row`, `cell`, `obj` and `em` the order said nothing that the cells do not say themselves (`Cell::span`).

A test feeds one stream to two tiles, once with the frames of a line first and once with the screen sent before each, and compares all that they keep and show.

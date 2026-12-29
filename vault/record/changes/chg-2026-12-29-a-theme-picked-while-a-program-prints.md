---
id: chg-2026-12-29-a-theme-picked-while-a-program-prints
type: chg
title: "A theme picked while a program prints is whole"
date: 2026-12-29
arc: arc-mac-runner
commits: ["43a9c2df3"]
touched:
  - sub-halcyond
  - sub-kaua-term
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-29
---
On the test bench a program printed while a theme was picked, and five of its rows stayed in the history in the old colours. The tile and its terminal are two processes, and nothing on the wire says when the second has changed.

It is read from the cells: a colour that only the later palette has, or its plain cell. That is a guess with known gaps (a theme with the same plain cell, a program that paints in the colours of a theme that was passed over), and they stand in the dossier.

The torn palette was found by asking what else crosses between the two threads in pieces. A size had been put under a lock before for the same reason.

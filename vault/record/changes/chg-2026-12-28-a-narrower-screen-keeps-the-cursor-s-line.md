---
id: chg-2026-12-28-a-narrower-screen-keeps-the-cursor-s-line
type: chg
title: "A narrower screen keeps the end of the cursor's line"
date: 2026-12-28
arc: arc-mac-runner
commits: ["11b07bbbd"]
touched:
  - sub-lib-vt
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
A random session on two tiles, one of three rows and one of 480, differed by two letters after a change of the width. The first suspect was the new history. A direct test of the terminal alone showed the same loss without any history: 107 characters and a carriage return, cut from 52 columns to 21, kept 105.

The comment above the function said that every cell of every logical line is preserved, and further down that the rows below the window are dropped. Both were true of what their writer had in mind, a prompt with the cursor at its end.

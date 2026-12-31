---
id: chg-2026-12-31-a-letter-has-its-cells-in-kaua-and-nora
type: chg
title: "A letter has the cells that the terminal gives it, in kaua and in nora"
date: 2026-12-31
arc: arc-mac-runner
commits: ["7c4e3c1a0"]
touched:
  - sub-kaua
  - sub-nora-engine
  - sub-nora-host
  - sub-nora-view
  - sub-textnav
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-31
---
The library's design had named it as a gap: one cell for each character, whatever the terminal draws. A wide letter is a cell and a rest now, a mark is folded into its letter, and neither half is ever sent alone.

In nora the text goes on counting characters, since the language server, the debugger and every edit do. Characters and cells meet in one file, `cells.rs`, and its tests compare the wrap and the places of the letters with the terminal's own.

Round AAAAA found what the first form had made worse. Backspace takes a letter with its marks now, and a completion had used it once for each typed character: with accents in the word it deleted letters before it. Several selections from one search could share a letter and delete its neighbour. And each row of a wrapped line was found by walking the line from its start, once for each row and more: 1.6 seconds a frame at the end of a line of 1 MB, where main's code took 7 ms. A row costs its own letters now, and the frame takes 0.5 ms; with Czech text it takes 51 ms, which is more than before this landing (6.8) and the price of looking at the marks. A test counts the characters that a frame walks, since a time says little on a machine that others use.

The planted faults were run again over the rewritten code. One went by unseen: that a NUL of a file ends a word was watched only through a function that nora no longer uses. It has a test of its own now.

Round BBBBB tried the rows, the wrap, the frames and the keys against models of its own, more than a million cases, and they held. What it found lay beside them: `4j` over wrapped lines ended in another column than four single `j`, two cursors at one place parted a letter from a mark, and a frame walked a long line once for every cursor on it. Curing the second led to an older fault in the same function, whose comment had called it rare: a Backspace that joins two lines moved no other cursor. One displacement is carried from cursor to cursor now, which needs no case for each kind of edit, and a test compares random edits with a text that holds its cursors as letters of its own. Three guards that we had written into the first form of it were never reached, as their planted faults showed, and are gone.

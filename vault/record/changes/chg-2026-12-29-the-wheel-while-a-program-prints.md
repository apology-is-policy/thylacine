---
id: chg-2026-12-29-the-wheel-while-a-program-prints
type: chg
title: "The wheel in Normal mode while a program prints"
date: 2026-12-29
arc: arc-mac-runner
commits: ["46a7fb1a4"]
touched:
  - sub-halcyond
  - sub-kaua-term
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-29
---
A review of other work ran the wheel in Normal mode while rows landed, which no test had done, and saw the view slide. The hold that Insert mode had was left out in Normal mode, because there the marked row places the view; but the marked row only has to be in view, and says nothing about where the view stands.

The cure passed its tests and failed in a guest by 12 px. The bench had handed the tile whole pieces of a program's output; a guest hands it one record at a time, and may paint between two. Between the rows that leave and the repaint behind them every such row was in the flow twice, for everybody and not only in Normal mode. The rows that have arrived are left out of the screen now, wherever it is spoken of. Holding the paint back until the repaint would have been smaller, and a key pressed in that moment would still have met the doubled list.

The test for it has two tiles, one repainted at once, compared after every record. Six seeds were green and 57 of the next 300 were not: the wheel went to empty rows below the text, and a screen of which all rows had left had no row where the repaint shows one. A random test that runs a handful of seeds has said what those seeds say.

The last review found two events that one frame cannot serve: a jump to the first row and a step of the wheel behind it, and a step and Enter. The first idea was a finer reckoning of the step. It would have opened the menu where the name had been, so the second event waits for the frame instead, and everything behind it. An event that gives a tile its pixels back can stand behind it too; a tile without pixels therefore waits for nothing.

A review of that cure turned the wheel beside a held key, in a simulation: a frame for each change of kind put the events 18 seconds behind while paints were put off, and ended the surface when its queue was full. Three frames in a row are waited for at most now. The first count of them went up each time the session woke and not with each frame, and the same simulation showed it, by a delay that was too good. It also showed that the step of the guest's scenario written for this could not fail: its program opened one synchronized frame and no other, so one paint was put off and no more.

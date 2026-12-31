---
id: chg-2026-12-31-a-frame-counts-cells
type: chg
title: "A frame counts cells, and no drawn name drives a terminal"
date: 2026-12-31
arc: arc-mac-runner
commits: ["8c5c0ec66"]
touched:
  - sub-beacon
  - sub-coreutils-lib
  - sub-coreutils-presenters
  - sub-lib-vt
  - sub-substrate-interactive
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-31
---
The listings counted one column for each character. Our terminal draws a joined accent over the letter before it and gives a wide letter two cells, so a frame was out of line behind such a name. The count is the terminal's own table now (`vt::str_width`), in the one place where the drawing library sets a cell of a table.

A name with an escape sequence in it was found while that was read: five programs wrote it to the terminal as it is. The rule was there already, for `ns` alone.

Round AAAAA found nothing wrong in the listings. It found that the new scenario would have been red on a right system: a frame goes to the console line by line, and a service's own line may come between two of them. The scenario passes such a line over now, and still refuses a crooked frame and a line that nobody knows.

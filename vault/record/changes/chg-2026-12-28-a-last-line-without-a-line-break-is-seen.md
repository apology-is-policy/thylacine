---
id: chg-2026-12-28-a-last-line-without-a-line-break-is-seen
type: chg
title: "A command's last line without a line break is seen"
date: 2026-12-28
arc: arc-mac-runner
commits: ["209ceaffd"]
touched:
  - sub-halcyond
  - sub-kaua-term
  - sub-lib-vt
  - sub-utopia-interactive
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
The operator tried the first disk image of the Mac app and read the Mac's clipboard with `cat /mnt/mac/snarf`. It printed nothing, and every text of more lines lacked its last. Redirected to a file, all of it was there.

The prompt begins with `\r` and an erase to the end of the screen, on whatever row the command left the cursor. A last line without a line break stands on that row. The prompt goes to a row of its own first.

Two reviews found what the first form left: the blanks were text in a tile that rejoins wrapped lines, a console that is a transcript got a line of blanks after every command, and the report of a finished job joined the line above it. The row that is erased from column 0 ends the join now, the transcript gets nothing, and the report erases for itself.

`ls-halcyon` looks for a missing file from the login on. The boot's own tests of the shell print the same words since the shell writes its errors to the console in both cases.

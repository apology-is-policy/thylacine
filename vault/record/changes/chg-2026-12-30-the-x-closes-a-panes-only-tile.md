---
id: chg-2026-12-30-the-x-closes-a-panes-only-tile
type: chg
title: "The x closes a pane's only tile"
date: 2026-12-30
arc: arc-mac-runner
commits: ["81e7fa1a2"]
touched:
  - sub-halcyond
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-30
---
The first form asked the layout file which tile was the last. The console's leaf stands hosted behind the session, so the first workspace is listed without a tile of the session on it, and the x of the last tile on workspace 2 would have logged the person out. The session's own map is what ends the session, so it is what is asked.

Review BBBB found the other hole: a tile leaves that map in a later pass than the press, so two presses in one pass on the last two tiles ended the session. A tile whose close was taken is marked and not counted. The marking itself is device code that no unit test reaches.

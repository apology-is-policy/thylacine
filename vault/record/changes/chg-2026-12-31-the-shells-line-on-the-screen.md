---
id: chg-2026-12-31-the-shells-line-on-the-screen
type: chg
title: "What is typed is drawn, and nothing is drawn over it"
date: 2026-12-31
arc: arc-mac-runner
commits: ["d78882b0d"]
touched:
  - sub-lib-vt
  - sub-utopia-eval
  - sub-utopia-interactive
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-31
---
Round YYYY read the first form of it: two P2, one of them in the test scenarios, and seven P3. Three of those were planted faults that no test saw, and the others small places where the drawing was still wrong: the last letter of a row that is full, a match that is higher than the screen, the strip of a menu that is left by a key that changes nothing, and moves by rows that left the scroll region.

Round ZZZZ read the cures and ran them against the terminal's own code. It found the sibling of a cured case: a window that changes its height alone, with an edit whose last row is blank. The terminal drops that row, the shell still counted it, and the next redraw took a row of the output above. It also found that a mark over a blank was not counted as a blank, that a low screen cuts off the menu's strip, that the dots of a search can push the search off a low screen, and that a cursor report which nobody in the shell had asked for was taken for the window's size.

Round AAAAA read the whole of it once more, with the listings and the editor. A screen that is too low for the command and for its menu had cut off rows of the edit, and taking the menu down counted them all the same: it went up by rows that were not there, over the output above. It goes down by line feeds first now, which make those rows again. Beside that round our own reading found that the shell said names as they are in its prompt, in the lines about jobs, under `set -x` and in errors, while the listings of the same landing no longer did.

Round BBBBB held 6048 cases of the menu on low screens against a model and found none wrong. It planted a fault in the text of a script's error that no test saw, because a typed line had the same text from another place; both take it from one function now. `type` says a name without its control characters too.

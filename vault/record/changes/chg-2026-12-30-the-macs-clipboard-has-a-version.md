---
id: chg-2026-12-30-the-macs-clipboard-has-a-version
type: chg
title: "The Mac's clipboard has a version"
date: 2026-12-30
arc: arc-mac-runner
commits: ["93e376364"]
touched:
  - sub-mac-app-line
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-30
---
The version is a number that macOS keeps, so nothing in the app has to notice a copy. What the app has to hold is the order: a text is never older than a version that was told before it, whichever process of the app reads and whichever sets, and a count that was told goes back only where macOS's own counts do.

0 says less than it seems to: not that the clipboard is empty, but that nothing may be concluded. Review NNNN found the case that needs it: another program clears the pasteboard and writes its text a moment later, both at one count, and a read in between made the empty text the known one for good. Review OOOO found the same with two readers: the second one's read of the late text brought the number back, and the first kept its empty one. A number that came once with no text is not told again now. Review PPPP found the last of these: a process whose look was behind told the higher count that another had named before, and marked its own lower one alone, so the empty text stood under the higher. Both are marked now. And a read that was refused for want of memory says nothing about the text: its version is not to be kept (MAC-RUNNER 4.4).

The same review found a walk that waited 10 s for a process that stood. The wait went into a thread of its own (`Counts` in board.rs), and with it the lock that a long set holds.

Known: 2^32 copies later a version comes again. No one waits on this number; whoever wants to hear of a copy asks now and then.

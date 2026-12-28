---
id: chg-2026-12-28-an-hour-with-the-mac-app
type: chg
title: "A key with Command is the guest's before it is macOS's, and a test uses the Mac app for an hour"
date: 2026-12-28
arc: arc-mac-runner
commits: ["8b57f1231"]
touched:
  - sub-macrunner-app
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
The alpha is to be a machine that a stranger uses for an hour. Taking that sentence apart showed two holes: nobody had used the app for an hour, and the chord that closes a tile, Shift-Command-Q on a Mac, is macOS's Log Out.

**The chord.** AppKit asks no view about Shift-Command-Q. It passes NSApplication's `sendEvent:`, and a key that stays there never becomes a Log Out (measured on GitHub's Macs, macOS 15 and 26, with keys that another process posts). So the app takes a key with Command there, asks its own menus, and gives the guest what they do not want. Command-Tab, Command-Space and Shift-Command-3 to 5 never reach an app; whether Thylacine may have them is asked of the operator.

**The hour.** The first run had 70 rounds, and every step of each was right. It was red all the same, because the app held 37 MB in the first 37 rounds and 95 in the rest. The Mac's display had been off until then, and an app without a window on a screen draws nothing. So the first half had proven nothing of the window, and the rule compares rounds of one kind now. One answer of that hour took 4.3 s where 0.02 is usual. The test did not look at it; it does now, and writes down who had the processors. The cause is open, and so is an hour that is green.

**What the first review found in the tests** weighs as much as the code. The check that the recovery phrase is not in the log could not have seen it as the guest writes it. A round was green with both chords dead, for any shell answers. A build that failed was green, with the program of the round before. Each step proves itself now: by the compositor's list of panes, by the round's number in the program, by the text of the page.

**What the memory did.** The guest took 6 MB more in each round and stood still from the 46th on, at 617 to 619 MB. Two caches fill up: the files of the login's mount, and the programs that nobody runs, since each round builds a new one. That second cache also kept the removed programs' files on the disk, which is a fault of its own and has a branch of its own.

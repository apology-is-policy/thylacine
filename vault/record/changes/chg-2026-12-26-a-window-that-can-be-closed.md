---
id: chg-2026-12-26-a-window-that-can-be-closed
type: chg
title: "Closing the Mac app's window puts the machine away, a new version's system comes beside the old one, and the app brings itself up to date"
date: 2026-12-26
arc: arc-mac-runner
commits: ["fb1ff5a1b", "79c4d7960", "e1d7d7a29"]
touched:
  - sub-mac-app-line
  - sub-mac-app-machine
  - sub-macrunner-app
  - sub-substrate-build
established:
  - dec-2026-12-25-a-new-system-beside-the-old
  - dec-2026-12-25-closing-the-window-saves-the-machine
  - dec-2026-12-25-the-operator-holds-the-update-key
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
Three things that a person expects of an app, each with a way to lose what they have.

**Close.** The window's button shut the guest down. It has QEMU write the machine to a socket now, and the app seals the stream under a key that is made for that one state and lies in the keychain ([[dec-2026-12-25-closing-the-window-saves-the-machine]]). One rule holds it together: a state is used once, and never beside disks that went on without it. Two types carry that rule through the code. `Free` is the word that no saved memory waits beside the disks, and starting a machine takes one; `Ended` is the word that QEMU has ended, and naming a state takes one ([[sub-mac-app-machine]]).

**A new version's system.** What a newer app brings was never seen, because it went on with the old system. For the test versions the new one comes beside it, and two directories trade their names in one step of the file system ([[dec-2026-12-25-a-new-system-beside-the-old]]).

**Updates.** Sparkle replaces the app by a version that the operator has signed ([[dec-2026-12-25-the-operator-holds-the-update-key]]). A version that waits for the app's end changes what a Close may do, since it could not go on with what this one saves: the app asks ([[sub-macrunner-app]]). For a release to be traced to one commit the kernel, the ramfs and the pool each say which commits they were made from ([[sub-substrate-build]]).

**What the reviews changed.** A machine that was being put away could be told to run on, and its state was then named beside disks that had gone on. One "Deny" in the keychain's question destroyed the state for good. From the first "Install Update" on, every Close shut the machine down, whether or not anything was installed. A machine that died while it was saved was lost without a word.

Not covered: no keychain of a person was used in a test on this Mac, and M145's own run in a guest is with throwaway keys. The update that a test saw was of an app without a system in it. Whether macOS asks before an app in Applications replaces itself, and the sleep of a real Mac, need a person.

Reviews JJ (1 P1, 11 P3), KK (2 P2, 10 P3), LL (1 P2, 16 P3) and MM (9 P3), all by the author's own model family, each over more than this change. Measured: the app's 245 tests, here and on a Mac of GitHub's. Of 59 faults planted in the app each is found by a test. Seven legs of boot.sh with a real machine, 161 to 207 MB saved in about a second: it goes on, also later and for a new app; an app or a helper that is killed in the middle, and a disk that is too full, cost nothing that was there; with OpenGL it waits in memory. Two more legs change to another system and back. The update: on a Mac of GitHub's, by its windows: the app took a signed version and replaced itself. It refused a changed archive, a feed that another key has signed, one of another app, and a bad signature that has gone on for months. The app in that test has no system in it.

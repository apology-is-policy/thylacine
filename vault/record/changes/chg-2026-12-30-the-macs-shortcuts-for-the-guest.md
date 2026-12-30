---
id: chg-2026-12-30-the-macs-shortcuts-for-the-guest
type: chg
title: "The Mac's own shortcuts can go to the guest"
date: 2026-12-30
arc: arc-mac-runner
commits: ["7df40276d"]
touched:
  - gate-macrunner-headless
  - sub-macrunner-app
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-30
---
What macOS does with the call was measured on GitHub's macOS 15 and 26 before the switch was built. It holds for the whole Mac: in a program that never takes it back, Command-Space does nothing with Finder in front. Two modes give the same keys, and the one that spares the shortcuts for accessibility was taken.

Review BBBB found that an app whose main thread hangs would have kept the whole Mac without its shortcuts, since it does not hear that another app has come to the front. The watch beside it is the cure, and `headless.sh`'s leg on real keys hangs the app on purpose. A control run, built without the watch, was red in that step alone.

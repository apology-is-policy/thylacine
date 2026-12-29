---
id: chg-2026-12-29-the-guests-caps-lock-is-the-macs
type: chg
title: "The guest's Caps Lock is the Mac's"
date: 2026-12-29
arc: arc-mac-runner
commits: ["634658dac"]
touched:
  - gate-mac-app-hour
  - gate-macrunner-headless
  - sub-mac-app-machine
  - sub-macrunner-app
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-29
---
Review VVV read QEMU's loader and found that the first form of patch 0031 made a machine that no QEMU could load: a subsection of the device's own description comes behind those of `virtio`, whose loader takes every name that begins with `virtio` for one of its own. The app would have thrown the saved machine away. The leg that saves and loads a machine with the lamp lit had never run, for it needs a QEMU with the patch and says SKIP without.

It found also that a system from before sets no lamp, which reads like one that is out: the app would have pressed the key every two seconds. Num Lock's lamp tells the two apart.

The assert that patch 0032 takes away was found while the first one was tried by hand: the test had sent the lamp to the wrong device.

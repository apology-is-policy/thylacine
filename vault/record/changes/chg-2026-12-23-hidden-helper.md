---
id: chg-2026-12-23-hidden-helper
type: chg
title: "The Mac app starts its guest itself: our QEMU, in a hidden helper"
date: 2026-12-23
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-mac-app-machine
  - sub-macrunner-app
  - sub-substrate-machine
established:
  - gate-mac-app-boot
  - gate-mac-app-helper
closed: []
opened: []
mirrors-checked:
  - "macrunner/app/src/vm.rs against tools/run-vm.sh: macrunner/app/test/machine.py holds the two command lines against each other, and its list of differences"
  - "docs/MAC-RUNNER.md 4.1, 4.2 and 4.5 to 4.8 say what was built"
depth: skeletal
created: 2026-12-23
---
Until now the app showed a machine that somebody else had started. With `--boot` it starts one: a QEMU 11.1.4 of our own build, run by macOS as an XPC service in the app's bundle, with no window of its own ([[sub-mac-app-machine]]). Votes M1, M3 and M8.

**What our QEMU has that the release has not.** Five patches: the display's first client is an inherited socket; the program that is the service; a guest's flush reaches the medium (`F_FULLFSYNC`); an access QEMU cannot carry out ends in the guest and not in QEMU; the guest does not reach servers that listen on the Mac's loopback alone (`host-loopback=off`). Everything the machine does not use is left out, the emulator of other CPUs with it.

**What the first runs with a guest changed.** macOS ran the helper as background work, on the slow cores alone: a service that owes nobody an answer is that to macOS. The app now sends a message that is answered only by the process's end, and the guest is as fast as under a plain QEMU (93 s against 92 to boot the test image, 98% of the time on fast cores in both). The CPU itself refuses an exclusive access to a device before QEMU is asked. A slow machine also showed that a boot check of ours took a fast one for granted; it is mended apart from this.

**What the first review changed.** QEMU stops a guest whose write finds the Mac's disk full, and the app did not listen: the window stood still with nothing said. A thread now reads QEMU's monitor from the first line to the last, and the app asks whether to go on. That also ended a second silence: a guest that makes events enough could keep QEMU's word of its power-off from the app. Keys go over the monitor and no longer over the display connection, which drops the release of a key while the machine is stopped, so that the key stayed down in the guest. A second app on the same images took the running one's logs away; logs are now locked by the app that writes them. An app that was killed left a directory behind, a Restart a thread and a frame, and Control-C did not end the app in order.

**What it leaves.** Quit cuts the guest's power, until the guest can be asked (M12, M16). There is no guest in the bundle yet, and the picture is drawn without the GPU. Any program of the same Mac user can take the guest's line to the Mac, as it could write the images.

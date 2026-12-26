---
id: chg-2026-12-26-the-key-goes-before-the-log-line
type: chg
title: "The key for the guest's input probe goes out before the injector writes its log"
date: 2026-12-26
arc: arc-boosty
commits: ["92880f895"]
touched:
  - sub-substrate-build
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
`tools/test.sh` sends the guest a key and fails the boot when the guest's probe has not seen it within 3 s. A whole boot on the Pi failed so with every kernel test green. `tools/qmp-inject-key.py` had read the cue and had QEMU's answer 4.3 s later.

Between the two it wrote a line to its log, on the disk that takes the pool image copied just before the boot. Linux writes that out 30 to 35 s after the copy, and the cue comes at 31 to 33. With stamps around each step the line took 0.1 ms in 16 of 17 boots, and 224 ms in the one whose cue fell into the write-out. The 4.3 s were not seen a second time; that they went into the same line follows from the other step, a wait for QEMU's answer, which ends in an error after 2 s.

The key goes first now, and the line after it carries the time of the cue. `tools/test-qmp-inject-key.py`, which `tools/build.sh` runs, fills the injector's output to the last byte and asks whether the key still comes. With the old injector it does not. Older audit notes have this failure as a flake of the host.

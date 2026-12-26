---
id: chg-2026-12-26-an-image-for-people
type: chg
title: "An image for people holds what a list lets in, and brings the notices of what others made"
date: 2026-12-26
arc: arc-mac-runner
commits: ["6eaf5310f", "668f08d56", "7a3f9a9c6", "7dc11853c", "6b4f00c97", "71b7a0778"]
touched:
  - sub-dosbox
  - sub-mac-app-machine
  - sub-substrate-build
  - sub-substrate-interactive
established:
  - dec-2026-12-25-what-an-image-for-people-holds
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
The Mac app gives an image away that `tools/build.sh` makes, and that script makes images for tests. What was left out for people was what somebody had thought of leaving out. `tools/people-image.list` names each file of the ramfs and the pool with an `in` or an `out` now ([[dec-2026-12-25-what-an-image-for-people-holds]]), a build of any configuration ends at a name without a line, and one for people also at an `in` that is not there ([[sub-substrate-build]]).

**Two faults on the way, both found by reading and neither by a bake.** The switches for Quake and for the Alpine containers had been exported under names that no script reads, so the image that was configured without them had both. And the answer to the first review, that what is `in` must be there, had made a file required that no setting for people brings: no image for people could have been built. The list, the settings and the conditions in the build are asked of each other on the host since then, before anything is baked.

**What the licences changed.** DOSBox-X has one part under the Affero GPL, the driver of a sound board on a serial port. It is not built in ([[sub-dosbox]]). GNU make stays out, because its recipes need a `/bin/sh` that the system does not have. The app carries the notices of all that is `in`, collected from the crates that are linked and from a table for the rest ([[sub-mac-app-machine]]).

Reviews HH and JJ, both by the author's own model family: HH (1 P1, 4 P2, 6 P3) and JJ (1 P1 and 11 P3), each over more than this change. Measured: 170 files of the ramfs stay out of the image, and the guest is 253 MiB in the app. ls-people is the image as its owner uses it: the login starts Halcyon, Go builds a program that runs, DOSBox-X writes a file, the power button switches the machine off, and all of it is there after the next start.

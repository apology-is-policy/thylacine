---
id: chg-2026-12-26-a-disk-for-the-system
type: chg
title: "The system's files are on a read-only disk of their own, behind the person's in one tree"
date: 2026-12-26
arc: arc-mac-runner
commits: ["2d51eb729", "02044f86a", "d30a45c56", "ecd24a392"]
touched:
  - sub-kernel-devsrv
  - sub-mac-app-machine
  - sub-stratum-bdev
  - sub-stratum-boot
  - sub-substrate-build
  - sub-substrate-interactive
  - sub-substrate-machine
established: []
closed: [seam-kobj-handle-release]
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
What [[dec-2026-12-25-a-disk-for-the-system]] asked for, as far as the start of a machine goes. A bake makes two pools ([[sub-substrate-build]]), run-vm.sh and the Mac app attach the second one for reading ([[sub-substrate-machine]], [[sub-mac-app-machine]]), and joey serves it by a stratumd of its own and puts it behind the pool's directories ([[sub-stratum-boot]]).

Two servers in one machine were not possible: each claimed the whole virtio-mmio bank. The driver claims the page of its own slot now, and gives back what it claimed when it closes ([[sub-stratum-bdev]]), which is what [[seam-kobj-handle-release]] had asked for.

What stands in the pool where a directory of the system's belongs stays in front, with a line, and the start goes on. What is wrong with the system's own disk ends the start: a disk of another build, none in the slot that the command line names, one that no server can read.

Reviews NN and OO (Opus 5.6 on Opus) found 0/4/2/6 and then, in the cures, 0/1/2/6. Four of the five P1 stood before anything could run: the build ended at a source check of its own, the bake at `mkdir /tmp`, the start at a probe that writes below /lib, and after the first cures the build again. The fifth was a person's system from before there was such a disk, which the new app would not have started. The only witness in a guest, ls-system-disk, could not have passed in either state, for words that nobody prints. All are cured. Round RR over those cures found seven P3, and five more in what was made of them.

What no review saw, the first full image did. The boot registry of services had 16 places, a trusted name keeps its place until the next boot, and a start of the test image posts 17: the second file server's name was one too many. It has 24 now, which is what fits into the two pages that a registry has always had ([[sub-kernel-devsrv]]). A trusted post without a place has a line in the log, and each gate takes that line for a failure.

Not built: the update, the copy of the pool from before it, and the way back (section 7 of the design).

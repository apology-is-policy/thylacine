---
id: chg-2026-12-25-an-image-that-does-not-name-its-builder
type: chg
title: "No program of the image says on whose machine it was built, and an image for people is refused if one does"
date: 2026-12-25
arc: arc-mac-runner
commits: ["702ade3ed", "d59156b46"]
touched:
  - sub-substrate-build
  - sub-mac-app-machine
  - sub-sdl-port
  - sub-webkit
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
The image carried the home directory of whoever built it: 181 files of a ci image's ramfs, 5,055 times, 13 programs of the Go tree in the pool, one file of the Go cache and two of the vivarium's. The Mac app gives an image to people who did not build it.

The compilers are told other names ([[sub-substrate-build]]): the tree is `/thylacine`, and the rest of the builder's home `/build`. What is staged is looked at by `tools/check-builder-paths.py`: the ramfs, each tree on its way into the pool, and the single files written there. An image for people is refused with one path in it, and with the public password or the imperium key of the test account, which stand in this repository. Its pool's record says `builder-paths=none` and `test-secrets=none`, and `macrunner/pack-guest.py` packs nothing without those lines ([[sub-mac-app-machine]]).

The password was in six programs. Four had it from the header that asks corvus for the right to make code at run time: when corvus refused a program's own principal, the header logged in as a test account ([[sub-sdl-port]]). It has the one form now that quotes nothing. The other two are provers of the boot probes and stay out of an image for people.

Three reviews, all by the author's own model family. The first found that no bake of any configuration would have ended: the pool's single files were looked at after they had been removed (1 P0, 1 P2, 7 P3). The bake keeps a copy of each until the end now, and `tools/test-builder-paths.py` drives that part of the script, which nothing had tested. The second, of those answers: 7 P3. The third, of the password's part: 6 P3, among them that a pool baked before the second look had the same record as one that was looked at. The record has a line of its own for it, `test-secrets=none`.

An image for people was baked and packed: `builder-paths=none`, `test-secrets=none`. The first bake had shown the password: six programs of its ramfs carried it, and `pack-guest.py` refused the image. A ci image was baked too, and names the builder in one file of its ramfs, a Vulkan probe that is fetched and that an image for people goes without. On that image the four guest scenarios of the Go tree and the editor pass (`go6`, `nora-demo`, `dap-nora`, `go8d`), and so does `ls-gfx-dosbox-dynarec`, where DOSBox gets its right to translate code without a password. `tools/test-builder-paths.py` turns red for each of its planted faults.

`ls-gfx-gl` was not run: it needs an image with the clade. DOSBox has the right from the same header as its probe.

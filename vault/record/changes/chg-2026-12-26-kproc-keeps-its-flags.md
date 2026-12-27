---
id: chg-2026-12-26-kproc-keeps-its-flags
type: chg
title: "Five tests left marks on the kernel's own process"
date: 2026-12-26
arc: arc-mac-runner
commits: ["8a2824e7a"]
touched:
  - sub-substrate-kernel-suite
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
Four tests of the permission spawn attach `kproc` to the console, since only an attached parent may hand on certain rights, and none took the mark back. The file said that this was harmless, because a child does not inherit it. That was true for children. The kernel's own threads are not children: they run in `kproc`, and since a trusted episode keeps the log lines of whoever is not attached, the mark decides where a line of theirs goes. Every image with the suite, and so every image the gates run, cut those lines into the episode for the rest of the boot. The image that ships keeps them. No gate could have seen a fault there.

It showed when the whole suite was run a second time in one boot, with nothing sabotaged, as the control of a probe of the runner: thirteen console tests that want a reader or a writer that is not attached were red.

With those marks taken back two were red still. A fifth test opens `/ctl/power` for writing as `kproc`, and the kernel marks who does that as a keeper, whose lines are shown in an episode too.

Each of the five takes its mark back as soon as it has its answer. The runner does not look for these two marks: it compares all of `kproc`'s flags after every test with those before the first, puts them back and names it (`KPROC-FLAGS`), so a mark that the kernel learns later is covered as well. In a second run of the suite no console test is red now. Four others are, each for a reason of its own: two ask that a fixture be made for the first time, one counts the Devs that a test before it has added, and one finds the connection that a test leaves only where it fails for want of a system image.

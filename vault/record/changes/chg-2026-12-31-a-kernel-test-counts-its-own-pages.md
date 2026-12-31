---
id: chg-2026-12-31-a-kernel-test-counts-its-own-pages
type: chg
title: "A kernel test counts the pages of the pool by its own steps"
date: 2026-12-31
arc: arc-mac-runner
commits: ["2e6e6bb4a"]
touched:
  - sub-kernel-mm-phys
  - sub-kernel-retention
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-31
---
Three tests turned red on GitHub's machines, each time the same three, and the list of bugs had them as "somebody else moves the pool". Printing who moved it named one caller: when a thread of a program ends, whoever runs next on its CPU gives its five pages back, and behind a refused charge that is the thread that tells of memory pressure. So it was no accident but the order of things, and a test's own count has to follow the threads that the test made.

The second mistake was in the conversion. A test that fills the pool must know what is free in it, and that is the whole machine's figure, never the test's own. A version of the kernel that leaves a page behind at each look showed it: six tests of the page cache stayed green.

The third was in the reading of the results. Three tests that compare the whole pool once had been set aside as red by design in the version with artificial noise. They were not: a reaper returns the pool and the ledger a moment apart, as an older test had known all along. A tool of ours had hidden one of them, since it took a test for red whose first line was not its verdict. Two more of the kind stood beside them. A version in which five pages come and go at every fourth look turns the old tests red and none of the new ones, and one that keeps a page back is still seen.

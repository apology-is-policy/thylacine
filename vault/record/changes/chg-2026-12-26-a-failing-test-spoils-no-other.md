---
id: chg-2026-12-26-a-failing-test-spoils-no-other
type: chg
title: "The kernel suite's runner puts back what a failing test leaves"
date: 2026-12-26
arc: arc-mac-runner
commits: ["f3a421f00"]
touched:
  - sub-substrate-kernel-suite
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
A failing assertion returns from its test, past the lines that would have put back what the test changed, so one red kernel test could redden others. The runner puts that state back after every test, names it, and reddens a test that passed and left it ([[sub-substrate-kernel-suite]] lists the names).

The measure was a throwaway runner that made each test fail at its first, middle and last assertion, ran it again, and ran the whole suite after that. At the start 103 tests failed on their own second run, and one early failure reddened 57 others through an allowance left narrow on `kproc`. At the end no test is red because of another. Two still spoil a second run of themselves with an object that they leaked, `devsrv.registry_lifecycle` and `pci.msi_allocator`. The suite runs each test once, so that stays.

The first reading of that measure was wrong. It took a test that was red in its second run for one that had spoiled itself, and eleven looked like that. With a few tests run again after every failure as canaries, seven of the eleven turned out to be spoiled by others: two that held a charge with nothing behind it while they asserted, and one that left a sleeper with a deadline of a minute, which every test of the timer queue reads. One more was red in one probe out of four, by a thread that had not run yet when its test returned; the runner lets such threads come to rest now.

Whether all is at rest is asked with every CPU's run lock held. A CPU that takes a thread out of another's tree says only afterwards that it is not idle, and in between no tree has the thread and nobody seems to run it. The wait ends after a second and 64 turns, both: a machine that stood still for the second has not given the thread its turn.

A child that a test leaves behind is killed and reaped. When it is gone, its own children and whatever it held come to light in the round of a later test, and they are laid to no test. Two reviews found cases where that rule laid the blame on the wrong test, and each has a test of its own now.

A Weft binding that a test registered has no witness of its release.

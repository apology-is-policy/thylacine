---
id: chg-2026-12-27-an-update-of-a-persons-system
type: chg
title: "A newer Mac app brings its system into the person's, and there is a way back"
date: 2026-12-27
arc: arc-mac-runner
commits: ["5d32d53d0", "81fb53269", "38fba7357"]
touched:
  - sub-founding
  - sub-mac-app-machine
  - sub-macrunner-app
  - sub-stratum-boot
  - sub-stratum-session
  - sub-substrate-build
  - sub-substrate-interactive
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-27
---
[[dec-2026-12-26-an-update-keeps-the-persons-disk]] as it is built. The app has versions, which are everybody's, and systems, which are a person's: a disk, its key, and a page that names the version ([[sub-mac-app-machine]]). An update is one rename of that page, with a clone of the disk beside it. The bundle has no disk and no key in it any more. It has Stratum's program that makes both ([[sub-substrate-build]]), and joey makes in the empty pool what a first start needs ([[sub-stratum-boot]]).

The numbers of kept systems are used again. By a number alone the app would have taken a system that somebody had made since for the old copy, and removed it. So a copy has a word drawn at random, in its own page and in the page that names it.

Whether a new version works, the app cannot know. It knows whether a guest has come so far that it asks a person for something, since login and the first start's program write a line for that ([[sub-stratum-session]], [[sub-founding]]). A version that never did is nothing to go back to.

One review (VV): no P0, one P1, one P2, ten P3, and four points of the author's own beside it, two of them the same.
The P1: a way back leaves two copies of one disk that both go on writing under one key, and a pool's nonce is made
of where a block lies and of a count that begins again at each start. Under `aegis256` two writes with one nonce
give away what the two blocks have in common, to whoever can copy the folder. A person's disk has `xchacha20-siv`
now, which shows only whether two blocks are the same (vote M152). It is slower, some 380 MiB/s a core on an M2. The
P2 was in a test: the menu that the harness chooses from was filled once and not again. Of the P3s the way back had
the most: it declines every version that was gone back from, and what the app brings, and it stays offered until a
machine starts with the copy. Versions that no system names go after an update that failed too. The host tests look
at each name that is given, whether what has it was on the disk before, and end the app or have the disk refuse at
each step; 25 planted faults are each red in their own test.

What a pool keeps about its files has a place whose size is fixed when it is made. `stratum-mkfs` gave every volume from 4 GiB on
256 MiB, which 265,000 small files fill (measured: 1013 bytes a file). By Stratum's rule since 12c07fe1 a disk of 64 GB has 2 GiB, for some two
million files, and `disk-maker.sh` refuses a program that gives another size.

On a guest `ls-first-start` ran its nine legs three times on an image for people: with a key for imperium and the cut 80 ms after the fill began, without one and after 40 ms, and with the cut at once. The first two left a founded system and the third one that asks its questions again. The leg that makes a pool look cut had to learn one thing: corvus had already written its `cap-smoke` there in an earlier start, and joey is right to take a pool with anything else in corvus's directory for one that has been used.

Not built: a file of the host owner's in front of the system's (section 7.6 of the design needs two rules of the kernel changed), and the kept disk of each version that is given out (7.7), which has to be there before the first one is.

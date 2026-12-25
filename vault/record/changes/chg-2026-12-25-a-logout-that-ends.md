---
id: chg-2026-12-25-a-logout-that-ends
type: chg
title: "A logout ends all that the session started, and the home is let go of when nobody uses it"
date: 2026-12-25
arc: arc-mac-runner
commits: ["f59c117b1", "ad48ecfea", "a68f0b24e"]
touched:
  - sub-kernel-death
  - sub-kernel-proc
  - sub-kernel-image
  - sub-kernel-burrow
  - sub-kernel-vma
  - sub-kernel-dev
  - sub-kernel-ninep-attach
  - sub-kernel-ninep-dev9p
  - sub-stratum-boot
  - sub-stratum-session
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
Three defects of the logout, all older than this arc, were seen on a guest. A program that had called `setsid` kept the home's mount, and no login came any more. One that had let the home go read what the next person typed at the login. And whoever ran a program that lies in their own home could not log out, though no program was left.

A process has a second session number that it cannot change, and the logout goes by it too ([[sub-kernel-death]], [[dec-2026-12-25-logout-ends-all]]). A 9P session counts its holders apart from the image cache's opens and has the cache drop its files when nobody else holds it ([[sub-kernel-ninep-attach]], [[sub-kernel-image]]). joey reaps while a session runs ([[sub-stratum-boot]]), and login ends the home's server after ten seconds ([[sub-stratum-session]]).

Two reviews, both by the author's own model family. The first, of the second session number: no P0 or P1, 1 P2 and 5 P3. The number itself was sound; the P2 was the third defect above. The second, of the home that is let go of: no P0 or P1, 2 P2 and 4 P3. A walk that was answered after its thread had been killed took one from the holders' count for good, so that the image cache kept nothing of a mounted session any more. And three scenarios took what comes after a logout for the proof that nothing held the home, which it is no longer since login ends the server itself; login's line about a held home fails every scenario now. One P3 was withdrawn as a loss of data: a home is attached strictly, so the kernel holds back no write that was accepted.

The kernel suite passes, 2985 of 2985, and each of 24 planted faults of the kernel's half turns it red. On a guest `ls-logout` and `ls-3b` pass, and so do two scenarios of one case each, a program from the home that has ended and one that still runs. The same two are red on the system as it was, where no login comes, and red with the new login on the old kernel, where login says that the home is still in use after 10 s and goes on. The kernel of each of the three commits was built by itself; the guests ran the last one.

`specs/burrow.tla` and `specs/fid_table.tla` have not been run again: their text is unchanged, and there is no host for TLC at present. They do not model the holders' count.

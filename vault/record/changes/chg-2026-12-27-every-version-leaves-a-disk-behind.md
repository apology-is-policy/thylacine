---
id: chg-2026-12-27-every-version-leaves-a-disk-behind
type: chg
title: "Every version for people leaves a used disk behind, and later builds start on it"
date: 2026-12-27
arc: arc-mac-runner
commits: ["da07d4ad0"]
touched:
  - sub-mac-app-machine
  - sub-substrate-interactive
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-27
---
From the beta on a person's disk has to be read by every later version. A test that makes its disk with the build it is testing cannot see a change that only an older disk shows. So each version that goes out leaves the disk that its own guest made and used, as a file of its release, and `ls-kept-disk` starts a later build on each of them.

The disk has a page that says what is on it. A scenario of a later version asks an older disk for what that one has, a thing on the page that it does not know is a failure, and so is one that it did not look at.

One review (WW, together with another matter): no P0, one P1, two P2, five P3 here. All three of the first were ways to a green line without a look. The disk was left before anything had started on it, so a build that failed on an older disk could still hand its own to a release. A second attempt then met the directory of the first and called the red one a wrong image. And with no older disk there the scenario passed in the same words as with twenty. Now the disk appears by one rename after the last start, its page names the versions that it was tried with, the list of what is out has to be there, and `release.sh` holds the one against the other.

On a guest the scenario passes in 62 s, and 18 disks that each lack one thing of their page, or have it wrong, are red in the check of that thing. The first run of those showed a hole: a file whose content had changed was not noticed, since the scenario read it together with another one and looked at that one's text. It also showed how slow the harness's own disk was to make: 200,000 lines written one by one took more than a minute, which is Stratum's write buffer and an entry of its own.

Not kept: programs that people built with an older Go. Nobody has promised yet which of those a newer kernel runs.

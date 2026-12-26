---
id: dec-2026-12-25-a-new-system-beside-the-old
type: dec
title: "A newer version of the Mac app makes its system beside the one a person has, and keeps the old one"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

A person's system in the Mac app is four files of one bake. The pool's key lies in the ramfs, the programs in
`/bin` are the ramfs's and `/lib` is the pool's, and Stratum refuses a pool of an older format. An app with a
newer guest therefore goes on with the system that is there: no file is lost, and no fix ever arrives.

## Options

1. **(A)** For the test versions: the app makes a new system beside the old one when the person asks for it. The
   old one is kept and can be gone back to. Files go across by a shared folder.
2. **(B)** From the beta on: the system's own files leave the person's pool for a read-only disk of the app's,
   which an update replaces. joey binds it under the person's tree.
3. **(C)** From the same moment Stratum opens every pool format that was given out.

A program in the guest that writes the new `/lib` over the old one in the person's pool was looked at and not
proposed: an update can stop half way, and a file that its owner changed is overwritten or left old without a word.

## The call

The operator, 2026-12-25: (A) now, with a sentence about it in `Open me first.txt` (vote M142), then (B) and (C)
from the beta on (vote M143). The three follow each other and do not exclude one another.

## Rationale

(A) needs no change of the guest and touches nothing that a person has. (B) is a change of the boot path with a
review of its own. (C) binds Stratum's work, so it is to be agreed there.

MAC-RUNNER.md 4.7 has the design.

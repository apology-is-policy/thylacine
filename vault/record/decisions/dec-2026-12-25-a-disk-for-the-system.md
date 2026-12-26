---
id: dec-2026-12-25-a-disk-for-the-system
type: dec
title: "From the beta on the system's files are on a read-only disk, and Stratum opens every format that was given out"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

An image has one pool, and it holds the Go tree and the manual beside the person's home. A newer system is a newer pool,
and two pools cannot be merged. For the test versions of the Mac app the answer is a new, empty system beside the old one
(vote M142). For a version that people live in, a way was needed by which the system changes and the person's files stay.

## The call

The operator, 2026-12-25, as recommended (vote M143): from the beta on the system's files are on a read-only disk of their
own, bound into the person's tree with the host owner's own file first; and every later Stratum opens every pool format
that was given out to people.

## Rationale

With the system's files apart an update replaces a file of the app and leaves the person's disk alone. A disk that takes no
writes is the same for everybody, can be checked by its sum, and cannot be damaged by the system that runs from it. The
host owner's file comes first, so that a change of theirs survives an update, and taking it away brings the system's back.

The second half is what the first rests on: the person's pool outlives the version that made it.

How it is built is [[sub-stratum-boot]] and docs/SYSTEM-DISK-DESIGN.md. The update itself, the copy from before it and the
way back are not built yet.

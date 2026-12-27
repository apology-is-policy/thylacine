---
id: dec-2026-12-26-an-update-keeps-the-persons-disk
type: dec
title: "Each person's disk has a key of its own, and an update keeps a copy from before it until the next one"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-mac-app-machine
  - sub-macrunner-app
created: 2026-12-26
---
## Fork

[[dec-2026-12-25-a-disk-for-the-system]] took the system's files off the person's disk, so that an update of the Mac app can
bring new ones and leave the person's alone. What was left open is where the key of that disk is, how long one can go back,
and what the app asks.

## The call

The operator, 2026-12-26, as recommended (votes M148 to M150, and M152):

- Each person's disk gets a key of its own, kept in a file beside the disk. The passphrase that opens the pool
  (docs/INSTALLER.md) stays a later step.
- The copy from before an update stays until the next update. The menu shows its size and can remove it.
- After "Install Update" there is no second question. The new system comes at the next start, and the menu has "Go Back".
- A person's disk is sealed with `xchacha20-siv`, not with the `aegis256` of the system's disk (vote M152, the same day, after the
  review had found that the kept copy and the disk write under one key).

A fourth of the same day, M151, is about who may put files in front of the system's. It is not built.

## Rationale

A key that is the same in every copy of the app protects nothing. One beside the disk protects the disk alone, when it
is copied or lost without its directory, and it makes the later step possible, since no two people share one any more.

A copy costs what has changed since, because both are clones of the same blocks. Two updates back nobody has asked for a way.

The person has said yes to the update already. What a second question would guard against is a system that does not start,
and that one is asked about when it has not.

A disk keeps its cipher for good, so the choice had to come before the first disk is given out. AES instructions make `aegis256` the
faster one by far; a person's disk holds their files and not the system's programs, and 380 MiB/s a core is enough for it.

How it is built is [[sub-mac-app-machine]] and docs/SYSTEM-DISK-DESIGN.md section 7.

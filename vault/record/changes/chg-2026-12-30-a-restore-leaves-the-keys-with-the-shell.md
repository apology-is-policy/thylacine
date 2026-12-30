---
id: chg-2026-12-30-a-restore-leaves-the-keys-with-the-shell
type: chg
title: "A layout that is restored leaves the keys with the shell"
date: 2026-12-30
arc: arc-mac-runner
commits: ["5d02b4da4"]
touched:
  - sub-halcyond
  - sub-libhalcyon
  - sub-tapestryd
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-30
---
Seen once on the Mac app (2026-12-27): `echo here`, typed as soon as the session was up, stood in the shell as `echhere`. The scenario writes down when each key was sent and counts those between the tool's start and its end; a run with none in between says nothing and fails.

Review BBBB: the restore still set the focus at its end, which took the keys from a person who had gone to another tile meanwhile. It sets none now.

The scenario, once ten panes stood beside the shell, was still red: `echo w1 w2` arrived as `chow2`. The compositor had sent each key to the shell's tile, and halcyond dropped five of them, for a tile with a new size is not ready until it has painted. A build that named every dropped key showed the five; that rule was older than this change, and it cost keys at every split beside a shell. They are kept now and read behind the picture (docs/TAPESTRY-STORAGE.md), never before it.

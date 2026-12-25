---
id: chg-2026-12-25-saved-means-saved
type: chg
title: "What was not saved is said not to be saved: corvus, nora, and the programs that replace a file"
date: 2026-12-25
arc: arc-mac-runner
commits: ["c5d11a5f6", "2e31adc9c", "3c0c09f33", "f83db7948", "1dad6973c"]
touched:
  - sub-aurora
  - sub-coreutils-filters
  - sub-corvus
  - sub-corvus-mint
  - sub-halcyond
  - sub-libhalcyon
  - sub-libthyla-rs
  - sub-net-clients
  - sub-nora-engine
  - sub-nora-host
  - sub-stratum-boot
  - sub-stratum-session
  - sub-substrate-interactive
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/CORVUS-DESIGN.md 16.5 and 16.6: what a load takes for absence, the order of a save, what is owed"
depth: skeletal
created: 2026-12-25
---
corvus took every failure to open its user table for a first start, and nora every failure to open a file for a new one. Only "no such name" is absence now ([[sub-corvus]], [[sub-nora-engine]]).

**A refused change is still the server's.** Stratum keeps what it could not save and saves it with the next sync that passes, whoever asks. So a change is taken back at once, by a rename of the old content that lies on the disk already, and what cannot be taken back is owed and tried again.

**An editor saves in place.** A name need not stand for the file of its own directory here, and a rename looks at no mount. nora writes the file itself, beside a synced copy, reads it back, and knows the file by a digest of its content ([[sub-nora-host]]).

**Four review rounds** (Opus 5.6): K 2 P1, 10 P2, 19 P3; K2 8 P2, 9 P3; K3 7 P2, 9 P3; K4 4 P2, 8 P3, a clean close. Nearly every finding after K stood in the fixes of the round before. All P2 are answered in code. The answers to K4 are read in the round over the first start.

**Settled by a measurement.** With a kernel that answers EIO to corvus's syncs after the commit, the old table is back at once after one refusal and a second later after three.

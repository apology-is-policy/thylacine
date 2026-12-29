---
id: dec-2026-12-28-on-the-disk-in-six-seconds
type: dec
title: "What a program has written is on the disk about 6 seconds later, synced or not"
date: 2026-12-28
status: standing
decided-by: user-vote
affects:
  - sub-kernel-ninep-dev9p
  - sub-stratum-boot
created: 2026-12-28
---
## Fork

A change that no program synced stayed in memory until memory ran short or the machine was shut down in order. After a power cut it was gone, however
old it was. How old may it get?

## Options

About 6 seconds, 1 in the kernel and 5 in the file server; about 30 seconds, with fewer saves and less wear on an SD card; only when a program asks.

## The call

The operator, 2026-12-28 (vote 45), as recommended: about 6 seconds. `thylacine.commit-interval=S` on the kernel's command line changes the 5, and 0 switches
saving by the clock off in both places.

## Rationale

The first real machine runs on a battery and has its disks on a card. The age is counted from the oldest change, so an idle machine writes nothing.

## Consequences

While something is written all the time the disk gets a save each 5 seconds. A program that has to know that its bytes are safe still calls `fsync`.

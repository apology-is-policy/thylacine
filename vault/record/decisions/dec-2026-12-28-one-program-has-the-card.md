---
id: dec-2026-12-28-one-program-has-the-card
type: dec
title: "One program has the SD card and serves its two disks as files; when it dies the machine asks for a restart"
date: 2026-12-28
status: standing
decided-by: user-vote
affects:
  - sub-warden
  - sub-kernel-joey
created: 2026-12-28
---
## Fork

On QEMU each stratumd drives a virtio disk of its own. A board has one card, one set of registers and one
interrupt, and the system's disk and the pool both lie on it.

## Options

One card server that offers the partitions as files over 9P; a block protocol of our own; rings in shared
memory; a card driver inside stratumd with one pool for everything; two drivers that take turns. For a server that
dies: a sentence and a restart, or a design first by which Stratum finds its way back to a new server.

## The call

The operator, 2026-12-28 (votes 41 and 42), as recommended. One server, posted as `/srv/card`, and two files.
joey hands each stratumd its one file, open, at birth. The kernel's command line names them `card/2` and `card/3`.
No new protocol. When the server dies, the machine says what happened and that it wants a restart.

## Rationale

9P has everything that a block protocol needs and its client in the kernel has been reviewed many times. Stratum's
file backend is that client already, and a stratumd gets no hardware at all. With the driver inside stratumd the
system's files and the people's would share a pool again, and the program that parses a file system would hold the device.

## Consequences

Two more switches for each request, to be measured. Work that was not synced is lost when the server dies.
Starting it again under a living system is a later design. docs/BOARD-STORAGE-DESIGN.md has all of it.

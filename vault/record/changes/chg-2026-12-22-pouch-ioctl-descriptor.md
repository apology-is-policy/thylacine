---
id: chg-2026-12-22-pouch-ioctl-descriptor
type: chg
title: "ioctl serves FIOCLEX, FIONCLEX and FIONBIO on any open file"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-pouch-tty
  - sub-pouch-seam
  - sub-pouch-fs
  - sub-pouch-net
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-22
---
Pouch's `ioctl` answered `ENOTTY` for the three requests that belong to the descriptor. Patch 0078 sends them to `fcntl` ([[sub-pouch-tty]]).

**How it was found.** The first run of Rust's `Command` legs on a device: `status()` worked, `output()` failed with "Not a tty". `std` makes a pipe with `pipe()` and flags both ends by `ioctl(FIOCLEX)` on every system it does not list by name. It flags a new socket the same way, so `TcpStream::connect` had never worked here either. The R-1 witness printed `R1-TCP: skip (43)`, 43 being `std`'s number for an error it has no name for, and passed, because the leg accepted any error.

**What changed in the witness.** `r1hello`'s file and TCP legs gate its verdict: the program reads its own file whole, and connects to itself over the loopback interface.

**Alternative.** `std` could name this system in its `pipe2`, `accept4` and `SOCK_CLOEXEC` lists. That would mend Rust alone; a ported C program that uses the BSD idiom would still fail.

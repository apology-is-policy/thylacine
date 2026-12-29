---
id: sub-emc1
type: sub
parent: moc-userspace-boot-chain
title: "EMC1 — the CM4 board owner's private record"
code:
  - usr/lib/emc1/src/lib.rs
  - usr/lib/emc1/Cargo.toml
  - tools/test-board-guards.py
audit: hard
guarded-by: [inv-i34, inv-i15]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/BOARD-STORAGE-DESIGN.md sections 11-12"]
created: 2026-12-28
updated: 2026-12-29
---
## Purpose

The board owner and [[sub-warden]] share the 104-byte property query
and a 16-byte private reply for the RAM read test and owner rehearsals. No allocation, I/O
or hardware grant is made here. Keep this crate independent of the
mailbox transport and of [[sub-cardfs]].

## Contract

The owner passes a CPU-owned copy of a completed property transaction.
A high selector means 1.8 V and is reportable. Only a low selector,
an independently reset and settled 3.3 V slot, and a clock held within
the exact 71 to 140 MHz profile admit a record. The caller must establish
those guarantees for the lifetime of the card. Neither a sample nor a
successful decode can do it.

The four ASCII bytes EMC1 precede the little-endian 32-bit physical
controller address, upper input rate and millivolts. Both ends compare
the complete grant address before narrowing. The upper rate identifies
one fixed pair. A different lower limit with the same upper limit would
need a new agreement. The receiver accepts one record on a fresh pipe
only at EOF and rejects even a separately delivered trailing byte.
Warden must also require READY and continued owner life. Never reuse
bytes from a previous launch. The output includes the mandatory
`read-only` argument for every RAM comparison. Only the separate
`qemu-owner-card` example may explicitly select the two writable
arguments from this result. Its owner is simulated. The record grants
no authority to select a writable profile or admit physical writes.

## Mechanism

`QUERY` asks for clock state and measured rate on 12 and GPIO configuration
and level on 132. `Observation::from_reply` requires the entire ordered
reply. `Observation::record` checks the slot, the measured rate and the
owner's maintained interval. `ClockBounds::admits` verifies that the
identification divider works at both ends of that interval.

## Data structures

`SlotState` records reset and settling independently of `Observation`.
`Receiver` owns one fixed byte array and a length. A length beyond
`SIZE` permanently invalidates that receiver.

## Concurrency

There is no shared mutable state or lock. One consumer owns one receiver
per spawn. On child death, timeout or I/O error, discard it. Only call
`Receiver::finish` on EOF. Continued supervision is Warden's responsibility.

## Invariants enforced

![[inv-i15#Statement]]

![[inv-i34#Statement]]

`record` and `finish` compare the full translated address with
`CONTROLLER`. The caller obtains that address from its resolved grant.
No information carried here can confer a handle or enlarge an allowance.

## Error paths

`from_reply`, `record` and `finish` return None on a failed check.
`Receiver::feed` returns false on overflow even across separate reads.

## Performance

26 words for the transaction and 16 bytes for the private record. The
decoder allocates nothing and waits on no device.

## Prosecution

- Can a high selector or an observation alone become a 3.3 V record?
- Can a different lower limit hide under the same encoded upper limit?
- Can a truncated address, a valid prefix with a later byte or an old
  record authorize a launch? Freshness depends on the inherited pipe.

## Seams

The owner must prove reset, settling and rate bounds independently.
A second profile sharing the ceiling requires a revised protocol.

## Caveats

Even exact record bytes and a fresh sample cannot exclude clock changes
between observations. The physical experiment still needs evidence that
the slot remains within the supported profile.

## Tests

`python3 -B tools/test-board-guards.py --mutants` challenges both GPIO
response statuses, clock identity and state, reset, voltage, bounds,
the two address checks and the exact record. Each change must compile
and fail its designated test. This also runs the pure driver clock suite.

All nine standalone tests passed on ARM64 Linux with Rust 1.98.1.
They cover the reported reply and low-selector controls, all divider
codes, address truncation, changed profile, short and extra reads and
message splits. The library compiled for `aarch64-unknown-none`.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

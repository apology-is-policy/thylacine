---
id: dec-2026-12-10-fid-table-share
type: dec
title: "The shared fid table grows to the server's cap, each Proc has a share of 1024, the TCB keeps the last 256, and the kernel's fids are reclaimed before a refusal"
date: 2026-12-10
status: standing
decided-by: user-vote
affects: [inv-i32, abi-errno, spec-fid-table, sub-kernel-ninep-session, sub-kernel-ninep-client, sub-kernel-ninep-dev9p]
created: 2026-12-14
---
## Fork

`dec-2026-11-25-fid-table` voted (M51) that a 9P session's fid table grow to the server's
4096 and charge each slot to the Proc that bound it, and left the charge's design to its own
sub-chunk, FT-3: the share and its error, who pays for the fids the kernel holds, the charge
across `fork` and transfer, and a per-user bound. The root session is shared by every Proc,
and a Proc's handles do not bound its fids (a mapping keeps its Spoor past the close, a cached
open can hold a second fid, a lock clones one, a Territory's mounts hold their own), so one
Proc could fill the table.

## Research

- Plan 9: `growfd` refuses past 5000 descriptors with `Enofd` (port/sysfile.c); fids come
  from a kernel-wide counter with no cap; there is no privileged reserve. The image cache
  reclaims image channels before it refuses (`attachimage`, port/segment.c), deferred closes
  go to `closeproc` through an unbounded queue charged to nobody, and `dupfgrp` increfs each
  Chan at fork with nothing charged.
- POSIX: `EMFILE` is the process's descriptors, `ENFILE` the system's. Linux answers `EMFILE`
  at RLIMIT_NOFILE and `ENFILE` at file-max, which privilege may pass; fork copies references,
  the system counts each object once, and where an object is charged to a subject the subject
  is durable and held by reference (descriptors in flight charge the sender's user). FreeBSD
  answers `ENFILE` at maxfiles with the last twentieth kept for privilege, and `rctl` can deny
  per user, login class or jail. OpenBSD has a global cap and no reserve.
- 9P clients: Linux v9fs takes fids from an IDR (lowest free id) with no client cap and drops
  idle fids with their dentries; QEMU's 9p server reclaims the host descriptors behind idle
  fids at a high-water mark. Stratum caps a session at 4096 (`STM_9P_MAX_FIDS`).
- The tree: every fid is allocated before its slot is reserved, by eight callers; the dir-fid
  cache (64), the closer's queue and the image cache (128) hold fids no Proc can close; fid
  numbers came from a per-client counter never reused, so a session that reached `P9_NOFID`
  refused every walk for good.

## Options

- The share: a constant 1024 per Proc; a fraction of the current table (rejected by I-32's
  rule that a bound must not depend on scheduling); a per-Proc budget set at spawn (new spawn
  ABI); the constant plus a reserve for exempt Procs. Counted over all sessions, or per session.
- The kernel's fids: charged to nobody and reclaimed before a refusal; charged to the binder;
  charged to a kernel budget.
- Growth: chunked at the reservation, never shrinking, `ENOMEM` when no chunk can be had and
  no reply is owed, with an index that recycles fid numbers.
- Who pays across fork and transfer: the binder, its charge lapsing at its exit (the fork-chain
  residue, recorded in I-32); each holder per reference; the binder's memory account, a durable
  subject that outlives the Proc, with a count ceiling that closes the fork-chain and per-user
  residues.

## The call

The operator, 2026-12-10 (answered by 14:16:05Z), each as recommended:
- M76, "Accept the set": a per-Proc share of 1024 counted over all sessions, charged at the
  slot's reservation and released at the Tclunk's build; the last 256 slots kept for
  `proc_resource_exempt` Procs; `EMFILE` past the share, `ENFILE` at a full table or the reserve
  boundary (the `ERRORS.md` text change ratified); the kernel's fids charged to nobody and
  reclaimed before `ENFILE`, growth tried first; growth to 4096 in 64-slot chunks at the
  reservation, never shrinking, `ENOMEM` when no chunk can be had and no reply is owed, the cap
  checked against Stratum's header; fid numbers recycled by an index; `specs/fid_table.tla`
  remodelled with growth and `ENOMEM`, its buggy cfgs re-run.
- M77, "Memory account": each slot also charges the binder's memory account
  (SHARED-MEMORY-ACCOUNTING), a refcounted record named by incarnation and uncharged at the
  Tclunk's build, with a count ceiling beside the page classes. Not chosen: binder-pays with a
  lapse alone; holder-pays per reference.

When the ceiling starts to refuse is `dec-2026-12-14-fid-count-staging`.

## Rationale

The constant plus a reserve is I-32's idiom (a per-Proc floor, the TCB exempt), regresses
nothing measured (the whole table was 1024), and keeps a full table from stopping the TCB.
Charging at the reservation and uncharging at the Tclunk's build keeps FT-2's wedge from
returning per Proc: a Proc at its share whose last charges are unread Rclunks is refused at
once instead of waiting. Reclaim before refusal is the heritage rule (`attachimage`) and the
tree's rule for image pages. The account is the durable subject the tree already has, so the
charge outlives the Proc that bound the fid. ARCH 21.12 parts 3 to 7 hold the design; the I-32
row, `ERRORS.md` and SHARED-MEMORY-ACCOUNTING section 15 carry it.

---
id: dec-2026-12-15-fid-reserve-boundary
type: dec
title: "At the fid table's reserve boundary a walk waits only for what is owed to Procs that are not exempt, then ENFILE"
date: 2026-12-15
status: standing
decided-by: user-vote
affects: [inv-i32, abi-errno, spec-fid-table, sub-kernel-ninep-session, sub-kernel-ninep-client]
created: 2026-12-15
---
## Fork

`dec-2026-12-10-fid-table-share` keeps the last 256 of a session's 4096 fid slots for exempt Procs,
counted over all slots as FreeBSD counts, and refused a walk from a Proc that is not exempt `ENFILE`
at that boundary "as at the cap": after waiting while any reply is owed. The remodelled
`specs/fid_table.tla` (3 walkers, two of them exempt) found that this wait need not end: two exempt
walks that overlap without a pause keep some reply owed forever, while the slots in use never drop
below the boundary. The walk that is not exempt never finds a free slot under its limit, and never a
quiet table to be refused in. No fairness helps, since its take is never enabled. ARCH 21.12's "Why the
wait ends" was false there.

## Research

- FreeBSD's `falloc` compares the system's open count with the unprivileged limit and refuses at
  once; it does not wait for anything.
- FT-2 made the wait at the cap read the replies owed, because a process's own unread Rclunks
  otherwise refused its next walk (the measured wedge). That reason holds at the boundary only for
  replies owed to Procs that are not exempt.
- A reservation does not otherwise know its Proc's class: a Tclunk's slot is uncharged at its build,
  so the payer record cannot tell.

## Options

- Wait only for users' replies: at the boundary a walk from a Proc that is not exempt waits only
  for replies owed to, and fids queued for, requests of such Procs (its own unread Rclunks
  included), with one reclaim pass per walk, otherwise `ENFILE` at once. Each reservation records
  its Proc's class.
- Keep the wait on every reply and state the condition: the liveness claim for such walks holds
  only once the TCB's walks pause; the wait is killable.
- Reserve per class: Procs that are not exempt hold at most 3840 slots whatever the TCB holds; the
  last 256 are no longer guaranteed free for the TCB.

## The call

The operator, 2026-12-15 (answered by 06:20:32Z), as recommended: M95, "Wait only for users'
replies". ARCH 21.12 part 6, its "Why the wait ends", order and Model paragraphs, and `ERRORS.md`'s
`ENFILE` row say so; `fid_table.tla` models the class of each reservation, the one reclaim pass
and the boundary's rule, and keeps the old rule as its `wait_on_tcb` buggy cfg.

## Rationale

It keeps the reserve's purpose, the last 256 slots free for the TCB, and FT-2's fix for a
process's own unread Rclunks, and it removes the only wait the TCB's traffic could prolong. The
replies such a walk still waits for come to an end: they belong to walks that found a slot below
the boundary, which the waiter could have taken, and to the closes of the fids those walks bound.
The cost is one class bit per reservation and a refusal that does not wait for the TCB's replies,
which is FreeBSD's behaviour at the same boundary.

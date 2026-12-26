---
id: spec-fork-copy
type: spec
title: "fork_copy.tla"
models: [sub-kernel-addrspace, sub-kernel-burrow, sub-kernel-fault]
pins: [inv-i44, inv-i9]
cfgs:
  - "fork_copy.cfg -- clean, two pages, two other threads, two forks: CopyIsTheEnd + ChildIsAlone + ShareIsHolders + FlagHasAFork + WaitsOnce + WaitersGoOn + ForksGoOn; 647337 distinct states"
  - "fork_copy_three.cfg -- clean, three pages, one fork, maps and unmaps: 1325881 distinct states"
  - "fork_copy_buggy_fault_goes_on.cfg -- a page fault does not wait for the copy, and puts a writable leaf back on a copied page: ChildIsAlone"
  - "fork_copy_buggy_change_goes_on.cfg -- a map or an unmap does not wait: CopyIsTheEnd"
  - "fork_copy_buggy_exit_uncounted.cfg -- a copy does not wait for an exiting thread, whose fault does the same: ChildIsAlone"
  - "fork_copy_buggy_leaf_stays.cfg -- a piece shares the page and leaves the leaf: ChildIsAlone"
  - "fork_copy_buggy_flag_late.cfg -- the mappings are flagged after the others were let go: ChildIsAlone"
  - "fork_copy_buggy_fail_flags.cfg -- a failed fork flags what it copied: FlagHasAFork"
  - "fork_copy_buggy_late_register.cfg -- a waiter looks in one hold and registers in another: WaitersGoOn (temporal)"
  - "fork_copy_buggy_fail_stays_shut.cfg -- a failed fork wakes nobody: WaitersGoOn (temporal)"
  - "fork_copy_buggy_forks_first.cfg -- a copy begins though a thread that the last one woke has not had the lock: WaitsOnce"
  - "fork_copy_buggy_stopped_holds.cfg -- a copy waits for a thread that is stopped: ForksGoOn (temporal)"
gate: "any change to the order of a fork's copy, to who waits for it, or to the exit's clear-child-tid store; specs/check-fork-copy.sh runs the twelve cfgs, pins the clean and the temporal counts, judges each buggy cfg by the NAME TLC reports, and refuses a cfg it does not name"
created: 2026-12-26
updated: 2026-12-26
---
## Abstraction

[[spec-cow]] begins where a fork has ended. This is the fork: a copy that lets the
address space's lock go between two pieces, and the parent's other threads in the
middle of it. One step is one hold of that lock, or one store in hardware.

A page stands for a mapping of one page. `slot` is the parent's frame of it, `leaf`
its page table entry, `cow` the routing to the break, `val` what a frame holds. The
child is the frames it was given (`child`), and `snap` what they held when the copy
ended.

- **CopyIsTheEnd**: at its end the child has every page and every mapping as the
  parent has them at that instant.
- **ChildIsAlone**: nothing the parent does after it reaches a frame of the child.
- **FlagHasAFork**: a mapping is flagged only if a fork that succeeded copied it.
- **WaitersGoOn**: whoever waits for a copy goes on. The fairness it needs is
  a CPU, for the fork's next piece and for a thread that was woken.
- **WaitsOnce**: it goes on after that one copy, however many forks its siblings ask for.
  A copy begins only when everybody that the last one woke has had the lock.
- **ForksGoOn**: a fork that is asked for begins, though a thread that waited may be stopped
  for good. Such a one is `parked` and counts for nobody. A fork that finds somebody who holds
  it off looks again by itself, at a tick, so here `Begin` is not enabled yet and no wake can
  be lost. Forks come one after another; which one is next is [[spec-fork-turns]].

Beneath the model, said so the green reads no larger: the free of a frame and the
break against a peer in ANOTHER space ([[spec-cow]]), who pays ([[spec-payer]],
[[spec-capacity]]), the cursors a copy parks on Burrows and stakes, and how a
sleeper is registered and woken (one step here). Whether every caller that changes
a space waits is a question to the code, where the four functions that change it ask.

The parent is flagged in one step here, the hold that ends the copy. The code flags in
several holds before that one, which nobody can tell apart: a fault waits until the last.

A load under a counted lock is refused while a copy runs and has no step here: its
caller tries again without the lock, which is `Wait`.

## What the model found

The first draft let an access that may not sleep go on in the middle of a copy. An
exiting thread's store to its thread-id word would then have put a writable leaf back
on a page already copied, and every thread could have stored through it: the child
would miss that store and have a later one. Hence `ExitSays`. It was found in writing
the action down; `BUGGY_EXIT_UNCOUNTED` keeps it.

The flags went from each piece to the end of the copy, so that a fork that fails has none
to take back. That made the wait of a fault carry more. While pieces flagged, a fault that
went on would have broken the share, and only made the child differ from the parent. With
nothing flagged before the end it maps the shared frame writable, and the parent stores
into the child's memory for as long as that leaf stays. TLC said so, by the invariant that
bugs 1 and 8 break: ChildIsAlone, where it had been CopyIsTheEnd.

The first draft of the cure for forks without a pause let everybody who waits hold copies off.
A stopped thread is in that wait as well, for as long as its debugger likes, and another Proc on
the space could not have forked. It was found in the code of the sleep, before the model;
`Park` and `BUGGY_STOPPED_HOLDS` keep it.

Two things the model claimed the code of 762fc3df1 did not do (audit round 37). `Resume` looks
again, but the code went back to its old sleep, uncounted. And `WF(Pass)` says that a woken
thread gets a CPU, while the fork waited for it awake and could have kept it from one. The code
was changed to what the model says. For a day a fork slept until the last of those who held it off
woke it, and the model had that wake and a bug that lost it. The wake is gone (audit round 39).

And one thing it does not claim, which cost another round (audit round 38). `Pass` is the end of a
wait and not of what the thread waited for: after a page fault the instruction has still to run, and
a fork could take the page back before it did. The rest that the code gives the space then
(`copy_rest_until`, [[sub-kernel-addrspace]]) is time, which the module does not have.

## Action-site map

[[dec-2026-12-26-standstill]] has the operator's vote. `specs/SPEC-TO-CODE.md`, section
"fork_copy.tla", names the function behind each action.

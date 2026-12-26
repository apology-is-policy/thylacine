---
id: spec-fork-turns
type: spec
title: "fork_turns.tla"
models: [sub-kernel-addrspace]
pins: [inv-i8, inv-i9]
cfgs:
  - "fork_turns.cfg -- clean, three threads that fork twice, two holds, two stops: TurnsAreTheirs + OneAtATime + EachHasATurn; 658576 distinct states"
  - "fork_turns_buggy_no_turns.cfg -- a fork does not ask whether it is the first: OneAtATime"
  - "fork_turns_buggy_end_is_silent.cfg -- a copy ends and calls nobody: EachHasATurn (temporal)"
  - "fork_turns_buggy_gives_up_silently.cfg -- one that leaves the front without a copy calls nobody: EachHasATurn (temporal)"
  - "fork_turns_buggy_stopped_keeps.cfg -- a stopped fork keeps its turn: EachHasATurn (temporal)"
  - "fork_turns_buggy_call_forgotten.cfg -- the mark of a call is taken back after the lock is let go: EachHasATurn (temporal)"
  - "fork_turns_buggy_first_sleeps.cfg -- the first sleeps beside a hold with nobody to call it: EachHasATurn (temporal)"
gate: "any change to who copies a space next, or to how a fork waits for that; specs/check-fork-turns.sh runs the seven cfgs, pins the clean and the temporal counts, judges each buggy cfg by the NAME TLC reports, and refuses a cfg it does not name"
created: 2026-12-26
updated: 2026-12-26
---
## Abstraction

[[spec-fork-copy]] is one copy and those who wait for its end; its forks come one after
another. This module is how they do. A step is one hold of the address space's lock, but for
`Falls`: the sleep's own look at `called`, which it makes with that lock let go. `held` stands
for a thread that holds copies off and for a space that rests.

- **OneAtATime**: a fork that copies is the first of `turns`, so no other can.
- **EachHasATurn**: a fork that waits copies, or gives up, or is stopped. It needs a CPU for
  each fork, a tick for the one that naps, an end of each hold, **and an end of the holds**: there
  are `MaxHolds` of them, two. With no such bound the property is false, for every look of the
  first may fall into another hold (audit round 40, F4; [[sub-kernel-addrspace]], Caveats). It
  does not need that a stopped thread ever goes on.
- **TurnsAreTheirs**: `turns` has those that wait or copy, each once, and nobody else. They
  are on the stacks of the calls, so one that stayed there would be a pointer into a stack that
  is gone.

Beneath the model: how long a turn waits. The order bounds that by the forks before it, and
each of those by its copy and by the holds it meets; in seconds it is the scheduler's.
`next/prev` and the ring are the code's own, asked by `burrow-ranges`' "a turn outlived its
fork" and by `fork_copy.forks_take_turns`.

`specs/SPEC-TO-CODE.md`, section "fork_turns.tla", names the function behind each action.

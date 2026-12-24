---
id: spec-hypha
type: spec
title: "hypha.tla"
models: [sub-kernel-hypha]
pins: [inv-i9]
cfgs:
  - "hypha.cfg -- clean, 13,158 distinct states and 141,475 generated, both pinned (2026-12-22). The design: every change wakes everybody it could help, and everybody looks again. Two threads on each side, a queue of two of the largest messages."
  - "hypha_wide.cfg -- clean, 925,931 distinct states and 11,175,727 generated, both pinned (2026-12-22). The design with three writers and a largest message of three bytes, so three waiters can each want something different."
  - "hypha_mixed.cfg -- Not a bug: the control for the two above. A writer sleeps on a large message while a woken one with a small message has room. Expected: NeverMixed VIOLATED."
  - "hypha_buggy_wake_one_writer.cfg -- A read wakes one waiting writer. If its message is too large it sleeps again, and one whose message would fit is never told. Expected: NoStuckWriter VIOLATED."
  - "hypha_buggy_short_read_no_wake.cfg -- Only a finished message wakes the writers, though a short read already made room. Expected: NoStuckWriter VIOLATED."
  - "hypha_buggy_write_no_wake.cfg -- A write wakes nobody. Expected: NoStuckReader VIOLATED."
  - "hypha_buggy_reader_close_no_wake.cfg -- The reading end closes and tells nobody, so a sleeping writer never gets its EPIPE. Expected: NoStuckWriter VIOLATED."
  - "hypha_buggy_reader_close_no_wake_poll.cfg -- The same, seen by a poller, which must be told of the hang-up. Expected: NoStuckPoller VIOLATED."
  - "hypha_buggy_writer_close_no_wake.cfg -- The writing end closes and tells nobody, so a sleeping reader never sees the end. Expected: NoStuckReader VIOLATED."
  - "hypha_buggy_shut_no_wake.cfg -- An end is closed while a thread sleeps in a read on it, and only the other end's threads are told. Expected: NoStuckReader VIOLATED."
  - "hypha_buggy_shut_no_wake_writer.cfg -- The same for a thread asleep in a write on the end that closes. Expected: NoStuckWriter VIOLATED."
  - "hypha_buggy_no_recheck.cfg -- A woken writer writes without looking whether its message still fits. Expected: WithinQueue VIOLATED."
  - "hypha_buggy_partial_write.cfg -- A message that does not fit is sent in part, as a pipe does. Expected: WholeOrNothing VIOLATED."
  - "hypha_buggy_read_joins.cfg -- A read with room to spare goes on into the next message. Expected: OneMessagePerRead VIOLATED."
  - "hypha_buggy_read_cuts.cfg -- A short read throws the rest of the message away, as a datagram socket does. Expected: OneMessagePerRead VIOLATED."
  - "hypha_buggy_eof_early.cfg -- The writing end's close hides what was already sent. Expected: ZeroIsTheEnd VIOLATED."
gate: "any change to a hypha's queue, to who is woken when it changes, or to its close; specs/check-hypha.sh runs every cfg, pins the clean counts and judges each red one by the NAME of the property TLC reports"
created: 2026-12-22
updated: 2026-12-22
---
## Abstraction

One direction of a hypha: whole messages in a queue of fixed size, and who is
woken when it changes. Written before the code, for
`docs/BROWSER-IPC-DESIGN.md` section 4.

On a pipe, all sleeping writers wait for the same thing, one free byte. Here
each waits for room for its own message, and a poller waits for room for the
largest. So one waiter can go on while another cannot, and a wake given to the
wrong one is lost. The rule is the pipe's: every change that could let any waiter
go on wakes all of them, and each looks again. Two of the broken variants are
savings somebody might want to make: waking one writer, and waking writers only
when a message was read to its end.

`Leave` is a close and a death at once: a thread gives up its hold on the end,
from sleep too, and the last one closes it. `Shut` closes an end with its threads still
there, awake or asleep in a call: the last descriptor went while calls were running. Each
finds the end closed, so a close wakes both sides.

**Beneath the model:** the other direction, and so two processes that both block
in a write; look-then-sleep as two steps (`scheduler.tla`, `poll.tla`); a death
that fails to reach a sleeper (`death_wake.tla`); fairness, since a large message
can be passed by small ones for as long as they keep coming.

## Action-site map

`specs/SPEC-TO-CODE.md`, section "hypha.tla", names what each action binds to in
`kernel/hypha.c`.

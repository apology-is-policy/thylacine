---
id: dec-2026-12-16-terminal-rebind
type: dec
title: "After a compositor restart, halcyond asks each terminal host to bind afresh"
date: 2026-12-16
status: standing
decided-by: user-vote
affects: [sub-halcyond, sub-kaua-term]
created: 2026-12-16
---
## Fork

A terminal's interaction binding (HALCYON-INTERACTION-PTY-ABI.md) names its observer: the
compositor that had posted `/srv/tapestry` when the sealed terminal host bound its pts. The kernel
retires a binding when its observer dies (kernel/pts.c, `pts_interaction_invalidate_locked`). The
host binds once, at spawn, and halcyond accepts one announcement per terminal. So after a
compositor restart (dec-2026-12-15-compositor-restart-session) every terminal that survived would
run without modal state or native clipboard actions until restarted. The kernel allows a fresh
bind: only a live binding occupies a pts.

## Research

- Plan 9's rio has no such case: its windows die with it.
- Qt's Wayland reconnect, which KDE Plasma 6 uses after a KWin crash, has the client that
  reconnected re-create every object it had bound to the old compositor, the seat and clipboard
  objects among them.
- Only the host can bind: BIND needs the pts master, which halcyond does not hold by design.

## Options

halcyond asks: after it reconnects, halcyond sends each host a new `Rebind` down record; the host
binds afresh and announces; halcyond accepts one announcement per `Rebind`. The host notices:
it watches its own binding and binds again when the kernel retires it; the announcement becomes
once per compositor. Accept the loss and document it.

## The call

The operator (asked 2026-12-15 at 22:11Z with no lease held or queued; answered by
2026-12-16T20:38:51Z), as recommended: M101, "halcyond asks". COMPOSITOR-SUPERVISION section 10
item 4 says so.

## Rationale

halcyond is the one process that knows the compositor is back and the session re-attached, so
the rebind follows the reconnect with nothing to guess, as Qt's reconnect does. The announcement
rule stays exact: one per spawn and one per `Rebind`. A host watching its own binding would need a
poll and a retry loop, and could not tell an observer's death from the kernel's other reasons to
retire a binding.

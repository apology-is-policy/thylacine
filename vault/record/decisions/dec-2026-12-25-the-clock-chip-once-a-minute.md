---
id: dec-2026-12-25-the-clock-chip-once-a-minute
type: dec
title: "The kernel compares its wall clock with the clock chip once a minute"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

The kernel read the clock chip once, at the start, and counted from there. The counter stands still while a machine
does: when a saved machine is loaded again, where the clock was measured to be behind by the time away, and in all
likelihood when the Mac sleeps. It stayed behind until somebody set it, and TLS and file times were wrong with it.

## The call

The operator, 2026-12-25, as recommended: the kernel looks at the chip once a minute and steps the wall clock when the
chip has run on alone (vote M146).

## Rationale

The chip is the one source that a virtual machine always has: no network, no agent in the guest, no line to the host.
The chip has whole seconds, so differences up to two seconds are not steps; they are kept and add up until they are
one. The same rule follows two clocks that drift apart, in steps of about two seconds. The monotonic clock is never
touched: waits and timers know nothing of a step but the sleeps that wait for a time of day. Pouch's sleeps, which
kept their deadline on the wall clock, are measured on the monotonic clock since then. Only a chip that the device
tree names is looked at: the reference platform's fixed address is read once at the start, as before.

ARCHITECTURE.md 22.6 has the design.

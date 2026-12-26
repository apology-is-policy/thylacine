---
id: dec-2026-12-25-shutdown-in-the-driver
type: dec
title: "The power button's driver carries the shutdown itself; an imperium may give the right; a wedged pool is left at the next press"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

[[dec-2026-11-14-power-off]] had the driver start `fshalt`. [[inv-i34]] lets no process with a hardware
allowance start another, so that could not be built as written. Two more questions came up with it. The
host owner's right does not pass to a program that a shell starts ([[dec-2026-12-24-power-right]]), so
nobody at a shell could shut the machine down. And after a commit that failed on the disk the file server
refuses every later one, so a machine in that state could only be cut off from outside.

## Options

Who carries the shutdown:

1. **(A)** The driver, with fshalt's code as a library.
2. **(B)** The warden starts `fshalt` when the driver asks for it.

A person at a shell: `imperium` may confer `CAP_POWER`; or the button stays the only way.

A pool that can save nothing more: the next press switches off without the save; or every press is refused.

## The call

The operator, 2026-12-25: (A) (vote M131), an imperium may confer the right (M132), and the next press
switches off (M133), each as recommended.

## Rationale

(A) leaves I-34 as it is and has one program fewer that can fail to start. The driver holds the two rights
the work needs already.

`CAP_POWER` is fork-grantable, because the system hands it down to the driver. A plain clearance could not
take it back from a child that a fork had given it to. In a scope that propagates, every descendant carries
the scope's tag and ends with it, so only such a grant may hold the right.

Once the disk has refused a commit, waiting saves nothing. The console says so before anything is lost,
and a person decides. The rule holds for every save that fails, and not for that refusal alone: a file
server whose data the disk does not take, or which has no room, answers with an error for ever and is never
wedged, so the button would never lead to an end. The next press tries again first, so a passing fault costs
nothing.

`docs/POWER-DESIGN.md` and `docs/IMPERIUM-DESIGN.md` 6.6 are the design.

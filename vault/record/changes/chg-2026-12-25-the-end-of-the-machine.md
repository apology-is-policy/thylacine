---
id: chg-2026-12-25-the-end-of-the-machine
type: chg
title: "The kernel's half of switching off: CAP_POWER, /ctl/power and the end of every session"
date: 2026-12-25
arc: arc-mac-runner
commits: ["8c5cd7a06", "52a8d18bf"]
touched:
  - sub-kernel-boot-sequence
  - sub-kernel-caps
  - sub-kernel-cons
  - sub-kernel-death
  - sub-kernel-dev
  - sub-kernel-devctl
  - sub-kernel-jobctl
  - sub-kernel-power
  - sub-kernel-proc
  - sub-kernel-syscall-abi
  - sub-kernel-syscall-dispatch
  - sub-kernel-uart
established: []
closed: []
opened: []
mirrors-checked:
  - "abi-caps: bit 15 in libt's and libthyla-rs's copies"
depth: skeletal
created: 2026-12-25
---
**A file ends the machine** ([[sub-kernel-power]], `docs/POWER-DESIGN.md`, [[dec-2026-12-24-power-right]]). `/ctl/power` takes `hangup off`, `hangup reboot`, `off` and `reboot`. It opens for writing to a holder of `CAP_POWER` (bit 15, in [[abi-caps]]) or `CAP_HOSTOWNER`, and each write asks again.

**The end of every session is one walk.** The arming of a session and the taking of a user's identity ask under the same lock, so each is refused or found. The home's servers are spared by a mark that they have from their birth.

**Asking again forces a last close**, as a kill does ([[sub-kernel-death]]).

Nothing holds the right but init: the driver of the power button and `fshalt` are not in here. Two questions about them are open, in section 9 of the design.

Read by two review rounds (Opus 5.6 with a fresh context, the author's own family). R found that the host owner's half of the file has no possible caller, that the server of a home was known by its parent, and that a second request did not end what hangs in its last close. S, over the answers: 0 P0, 0 P1, 0 P2, 7 P3; the clock in `uart_tx_drain_sync` ([[sub-kernel-uart]]) and the flush that stops at the first wait that ran out ([[sub-kernel-cons]]) came after it and have tests, and no second reader.

The kernel suite passes on a guest under HVF, 2920 of 2920, with `ls-3b` behind it. 48 planted kernel faults, each its own kernel on a short suite: every one is red in the test meant for it, and the copy without a fault is green (12 of 12). No full gate was run, and no guest has been switched off by the file on this base.

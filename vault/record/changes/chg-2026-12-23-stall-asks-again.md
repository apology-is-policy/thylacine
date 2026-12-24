---
id: chg-2026-12-23-stall-asks-again
type: chg
title: "What a GPU stall kept from the device is EAGAIN, and clients ask again by the clock"
date: 2026-12-23
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-tapestryd
  - sub-substrate-remote-host
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/GPU-DESIGN.md 4.5.15: the rule, the client's half and the alternative"
  - "usr/ports/mesa/patches/0024 is the fork's commit, and its README names it"
  - "tools/warp-host.sh and tools/warp/warp-readback.exp list the new arm"
depth: skeletal
created: 2026-12-23
---
A program that asked for a GPU context while another client's queue had the engine stalled was told `ENOMEM`, and one that asked for a buffer `EIO`. Neither is asked again by any client, so a program started at such a moment had no GPU for as long as it ran. Submissions have answered `EAGAIN` in a stall since it became recoverable; now the mints do too ([[sub-tapestryd]]).

**Found by a gate's own prover.** `warp-prove chain` was red once on the Pi: its scenario begins a heavy queue, and the client after it met the stall. A second run did not, since it takes the right moment. The witness therefore builds the state: `readback`'s arm NEWCOMER queues six heavy submits and connects behind them.

**Both ways, on V3D.** With the compositor from before: `ctx/new` -12, `create3d` -5, no context. With this one: -11 from both, the context 1619 ms after a queue of 1660 ms began, 35 refusals later, and the whole leg green.

**The client's half is Mesa's** (patch 0024). It also ends a worse case, read in the code: a submission gave up after 64 yields, and Mesa takes a failed submission for the end of the context. The archives that programs are linked from must be built again before a shipped program has it.

**Both ways, a running program (V3D, 2026-12-24).** GLQuake's demo beside a queue that stalls the engine again and again for 20 s. Linked with the client the archives hold: `submit failed`, latched, and no frame rate in 400 s. The same program with patch 0024's client: 14 stalls, not a line from the client, 969 frames in 82.3 s, and still on the V3D.

---
id: chg-2026-12-25-a-limit-that-lets-go
type: chg
title: "Five wrong recovery phrases close a name for a minute"
date: 2026-12-25
arc: arc-mac-runner
commits: ["7d4127f10"]
touched:
  - sub-corvus
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
corvus counted wrong recovery phrases for a name and never forgot them, so five of them closed `RECOVER` for that name until corvus started again. The rule was five a minute (CORVUS-DESIGN C-16). `limit.rs` keeps the times of the last five, and each place comes back after sixty seconds ([[sub-corvus]]).

A program that keeps on trying can still keep a name closed, and `AUTH` has no limit. Neither is changed here.

corvus's host tests pass, 27 of 27. Ten planted faults in the limit and its callers are each red in the test meant for it. On a guest, five wrong phrases closed a name to its right one, and that one opened it 65 seconds after the first of them. The corvus from before, in the same scenario, still refused it then.

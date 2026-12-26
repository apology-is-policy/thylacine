---
id: chg-2026-12-26-a-refused-ring-gives-its-number-back
type: chg
title: "A program that was refused a Venus ring may ask again as often as it likes"
date: 2026-12-26
arc: arc-mac-runner
commits: ["602ee6ce6"]
touched:
  - sub-tapestryd
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
The client side of Venus numbers its rings, 64 to a context, and a number was lost with every refusal. After 64 of them a program could never have a ring again, even with memory to spare. Mesa patch 0028 gives the number back whenever nothing stands behind it, and asks the server to tear a slot down when it cannot tell ([[sub-tapestryd]]).

The rule rests on the server looking for a duplicate before it looks at the budget, so that a refusal for want of memory says that the slot is empty. The comment there says so now.

The archives of 2026-12-25 do not have the patch. Until they are built again, and the programs linked from them, a program in a guest behaves as before.

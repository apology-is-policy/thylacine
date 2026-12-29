---
id: chg-2026-12-29-caps-lock-and-the-number-pad
type: chg
title: "Caps Lock, the number pad and the ISO key"
date: 2026-12-29
arc: arc-mac-runner
commits: ["26480024a"]
touched:
  - sub-halcyond
  - sub-lictor
  - sub-tapestryd
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-29
---
The lock lives in Lictor's seat and nowhere else. The compositor folds held keys itself and cannot fold this one: the press may have been made at a trusted screen, or lost with others.

Review VVV found that the letters of Halcyon's Normal mode are commands which the tables look up by what a key types. With the lock on none of them worked, `i` among them, which leads out of the mode.

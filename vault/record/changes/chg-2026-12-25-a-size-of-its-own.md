---
id: chg-2026-12-25-a-size-of-its-own
type: chg
title: "A program on a pts takes its size from that pts, and each screen keeps its own cursor"
date: 2026-12-25
arc: arc-mac-runner
commits: ["38270a44d", "6ffe5ac7e", "104a847d7"]
touched:
  - sub-kaua
  - sub-nora-host
  - sub-lib-vt
  - sub-utopia-interactive
  - sub-ptyfs
  - sub-ptyhold
  - sub-kaua-term
  - sub-mechanism-drivers
  - sub-substrate-interactive
  - sub-halcyond
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
nora read `/dev/winsize` after a `tty:winch`, which is the console's size, and drew for the console in a Halcyon tile that had been resized. `read_winsize` reads the file of the terminal on fd 0 now, at launch too, and the terminal is asked with `ESC[6n` only when its file has no size ([[sub-kaua]]).

Two reviews (0 P0, 0 P1, 1 P2 and 6 P3 in the second) led on to the rest. vt had one saved cursor for both screens, so a program that saved it on the alternate one moved the place where the shell went on ([[sub-lib-vt]]). ut dropped a resize that came under a command and kept the old width ([[sub-utopia-interactive]]). Shift+F3 was taken for a size. ptyhost gave its pts 80x24 whatever it ran in ([[sub-mechanism-drivers]]). ptyfs has 160 fids instead of 128, for a layout change that resizes every tile at once ([[sub-ptyfs]]).

Host tests of kaua, kaua-term, nora, vt and libhalcyon pass; with one saved cursor for both screens the two new tests of vt fail and no other. On guests under HVF `nora-tile`, `nora-size`, `pts-probe` and `nora-demo` pass. `nora-tile` is red with the console's file, with the first cure on the old vt and with the old ut; `nora-size` is red with a nora that ignores a size it has. That a quitting nora asks the terminal nothing is read from the code and has no witness.

The two faults of the guest under Apple's hypervisor that the Mac app's plan still listed, a held key that wedges the console and nora at 80x24, are not there any more. `nora-size.exp` says so. The registry `abi-boot-banner` names both new scenarios, since they match the extinction prefix.

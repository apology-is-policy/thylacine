---
id: chg-2026-12-25-the-log-off-the-screen
type: chg
title: "On a graphical console the services' log goes to the serial line, not between a person's words"
date: 2026-12-25
arc: arc-mac-runner
commits: ["5220f755e", "e7c9cb7b7"]
touched:
  - sub-aurora
  - sub-corvus
  - sub-kernel-cons
  - sub-kernel-power
  - sub-kernel-proc
  - sub-kernel-syscall-dispatch
  - sub-mechanism-drivers
  - sub-net-clients
  - sub-nocturne-tools
  - sub-nora-host
  - sub-prowl
  - sub-quarry
  - sub-stratum-boot
  - sub-stratum-session
  - sub-viv
established:
  - dec-2026-12-25-the-log-off-the-screen
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
On the first start of the Mac app the compositor's lines stood behind "name: ", and one tore the name that was being typed. What a program says through `SYS_PUTS` is the log ([[sub-kernel-cons]]), and with `thylacine.display=gpu` it goes to the serial line alone ([[dec-2026-12-25-the-log-off-the-screen]]). What a person has to know, login and joey write to the console.

One program's log is on both: the power button's driver tells the person in front of the screen that saving failed and what the next press does, and it has no console descriptor. The kernel marks it when it opens `/ctl/power` to carry a shutdown through (`PROC_FLAG_POWER_KEEPER`). The change went two ways that were wrong before. First the shutdown's lines had left the silenced serial line, where the Mac app reads why a save failed; the kernel tests, written with the change and not run yet, found it at their first run. Then the whole log came back to the screen from the moment a shutdown began, and the review found that the services' lines stood between the driver's again, and that a serial line which nobody takes from held the screen up. Now who speaks decides, not when, and the screen gets each chunk whole before the serial line is waited for.

What a person starts had printed to the log as well: `sntp`, `https`, the measuring programs, and what nora, prowl, quarry and viv say when they cannot start. It would have been gone from the screen. They print to their descriptors, and joey gives the console to those that it runs at the start.

The log does not name the writer of a line, and any unconfined program can write one, so the Mac app takes from it only the driver's own five texts about the button.

Two reviews, both by the author's own model family: EE (2 P2, 9 P3, the shutdown's part among them) and GG, of the answers (3 P3 here: the screen came first only while the serial line was silenced; the table of `quarry bench` had gone to the standard error; and nora's word on a kept text went to the terminal that was gone). The kernel suite passes, 2989 of 2989, and each of 25 planted faults turns a test red. `verify-gpu-headless-1b` presses the button on a silenced serial line and wants the driver's lines there; `verify-console-mode` is the control. `quarry`, `pty-4`, `pts-probe` and `ls-nora-kept` pass with the tools' new output.

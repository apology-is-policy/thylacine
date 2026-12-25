---
id: chg-2026-12-25-the-button-shuts-the-machine-down
type: chg
title: "The power button shuts the machine down in order, and a shell with the right may ask for it"
date: 2026-12-25
arc: arc-mac-runner
commits: ["e86372bb3", "47ff8ba60", "8dec9d0eb"]
touched:
  - sub-corvus
  - sub-imperium
  - sub-kernel-caps
  - sub-kernel-devctl
  - sub-kernel-devproc
  - sub-kernel-ninep-attach
  - sub-kernel-ninep-client
  - sub-kernel-power
  - sub-kernel-proc
  - sub-libdriver-grant
  - sub-lictor
  - sub-mac-app-line
  - sub-mac-app-machine
  - sub-macrunner-app
  - sub-menagerie-leaves
  - sub-shutdown
  - sub-stratum-boot
  - sub-warden
established:
  - dec-2026-12-25-shutdown-in-the-driver
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
A press of the power button did nothing, and the Mac app's Quit ended the machine like a pulled plug. The kernel could end the sessions and switch off, and nobody asked it to.

The button's driver carries the shutdown itself ([[sub-shutdown]], [[dec-2026-12-25-shutdown-in-the-driver]]): it ends the sessions, waits for what they leave behind, has the file server save and stop, and switches off. `fshalt` and the Mac app only ask for it. The right to ask, `CAP_POWER`, may be given by an imperium, and only in a grant whose end takes every member with it ([[sub-kernel-caps]]).

Four reviews of the shutdown and two of the answers, all by the author's own model family: Q (6 P3), R (1 P2, 7 P3), S (7 P3), CC (1 P2, 9 P3), and of the answers EE (2 P2, 9 P3, the log's part among them) and GG (2 P3 here). CC's P2: on a disk that refuses the files' data the server answered with an input error for ever, never with the refusal that the rule for a wedged pool looked for, so every press said "try again" and none led to an end. Every failed save has one rule now: the next press tries again, and switches off without the save if that fails too (the operator's vote M137). GG's: a server that died while the sessions were being ended was taken for one that had never been there, and the machine went off with "nothing is left to save".

The shutdown's logic is written over a trait and runs on the host against a simulated machine. The kernel suite passes, 2989 of 2989; each of 61 planted faults of the kernel's half and 70 of the programs' turns a test red. On a guest `ls-power` presses the button over a session, asks from a shell with `imperium power`, presses while the system starts, and presses with a disk that takes no writes; `ls-imperium` passes with the new right. `ls-power-session` presses it in a graphical session, and is red with a login that asks nothing about a shutdown. The Mac app's test drives Quit against real machines: one that is up, one that starts, one that has stopped, two at once, a disk that is full or gone, a guest that hears nothing or hangs.

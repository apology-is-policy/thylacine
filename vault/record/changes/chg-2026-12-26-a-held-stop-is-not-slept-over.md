---
id: chg-2026-12-26-a-held-stop-is-not-slept-over
type: chg
title: "A ^Z that a program holds behind its mask stops it as soon as a wait lets the note in"
date: 2026-12-26
arc: arc-mac-runner
commits: ["a43c765f1", "0bdf602bd", "40c6a1d41"]
touched:
  - sub-kernel-exception
  - sub-kernel-jobctl
  - sub-kernel-notes
  - sub-kernel-syscall-abi
  - sub-substrate-interactive
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
A default stop that every thread masks is queued, arms no latch and wakes nobody. A thread that let it in and slept, slept over it: ppoll, pselect and sigsuspend with a mask of their own, and a disposition that became the default again under a sleeping peer. Whoever lets such a stop out applies it now ([[sub-kernel-notes]], [[sub-kernel-jobctl]]). [[spec-pty-stop-post]] and [[spec-pty-stop-left]] are the models, [[spec-pty-stop-pair]] the one for two stop notes at once; [[spec-tail-order]] has the tail's side of it.

A fatal note beside the stop took three attempts. Stopped first, a program dies only when somebody resumes it. Left to the death, the stop was slept over when a ready descriptor ended the wait and the death did not come. The version in between made the death certain at the moment the stop was left, and so ended programs that Linux lets live: a wait may end with neither note taken. The rule that holds is that leaving a stop decides nothing, and that whoever takes the fatal note without dying looks for the stop.

The read's stop from the background came to the tree while this was written. Joined, the two notes shared one mark for "no continue came since", so a fresh post of the one let an old one of the other pass. Review XX found it by reading the joined code; each note has its own mark now.

Reviews SS, TT, UU and XX: no P0 or P1, three P2 and 22 P3, all cured before the landing.

On a guest, `pty-susp-wait` shows it for a native program, a Pouch one and one with a handler's signal queued ahead of the stop. The control is main's kernel under the same image: the native program runs past its wait before it stops, and the scenario fails at that half, so nothing is known from it of the other two.

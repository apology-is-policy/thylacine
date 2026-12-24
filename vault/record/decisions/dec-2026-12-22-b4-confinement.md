---
id: dec-2026-12-22-b4-confinement
type: dec
title: "A child started without a root is confined for life and ends with its parent; whether a channel's calls wait is each holder's own"
date: 2026-12-22
status: standing
decided-by: user-vote
affects: []
created: 2026-12-22
---
## Fork

Audit round 1 of B-4 walked every system call for what a child without a root can still do
(`docs/BROWSER-IPC-DESIGN.md` section 10). It found three doors: such a child could run a file
as code, copy itself with `rfork`, and print on the system console with `SYS_PUTS`. It also
outlived its parent. Apart from that, `gallery` still decoded pictures with the user's whole
namespace, and a process that handed over an end of a hypha could make the receiver's calls wait
for ever, because "do not wait" belonged to the open file.

## Research

- `CNONBLOCK` is the open file's in Unix, where the holders of one descriptor trust each other.
  A claimed end is shared by two processes that need not.
- `mycelium-probe` asked a confined child for six things, and neither `rfork` nor `SYS_PUTS` was
  among them. The list has to come from the system call table and not from memory.
- `view` ends its decoder by one process number. A copy that the decoder made of itself would
  live on, with limits of its own.
- The kernel already ends a held child when its launcher dies (`docs/DEBUG-FS-DESIGN.md`).

## Options

For the three doors: close all; close some; leave them and document them. For the parent's end:
the child is killed; it is adopted, as other children are. For `gallery`: the same decoder as
`view`; keep decoding in the program. For "do not wait": each holder's own; the open file's.

## The call

The operator, 2026-12-22, round 6, each as recommended (votes 14 to 17):

14. None of the three. Threads inside such a child still work.
15. It is killed when its parent ends.
16. `gallery` uses `view`'s confined decoder.
17. "Do not wait" belongs to each holder of a channel's end. Every other file keeps the Unix rule.

## Rationale

The strict side can be loosened later without breaking a program, and the other direction could
not. The kernel sets the mark (`PROC_FLAG_CONFINED`) before anything can reach the child, because
a parent can be killed before the child has run at all. The mark is the Proc's and not the
namespace's, since it is about what the process may do, whatever it makes its root later.

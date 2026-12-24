---
id: dec-2026-11-13-spawn-job
type: dec
title: "A spawn can name its child's process group and give that group the terminal"
date: 2026-11-13
status: standing
decided-by: user-vote
affects: [sub-kernel-syscall-abi, sub-kernel-proc, sub-kernel-pts, sub-utopia-eval, sub-pouch-process]
created: 2026-12-22
---
## Fork

ut started a foreground job with three calls: spawn, `setpgid`, `tty_set_fg`. A stop key typed after the second and before the third reached the shell and was lost for the job; one
typed before the second reached a job that still ran in the shell's group. A hand cannot hit the gap,
a script or a paste can.

## Research

- Plan 9 has no job control, so heritage gives no answer. The mechanism is POSIX's.
- A fork-and-exec shell closes the gap by making both calls on both sides, the child's before `exec`
  (the glibc manual, "Launching Jobs"). A spawn has no moment at which the child could.
- `posix_spawn` has `POSIX_SPAWN_SETPGROUP`, and glibc 2.35 added
  `posix_spawn_file_actions_addtcsetpgrp_np` for shells that spawn.

## Options

- **A birth group and a birth terminal, one tail (chosen; operator vote 101).**
- A birth group alone: the lost key stays.
- No ABI change: the shell holds the stop keys itself until the handoff, which brings back the note
  forwarding that job control on a pts removed.
- Leave it, and say so in the design.

## Consequence

`SPAWN_EXT_JOB`, 16 bytes: the group, two flags, the terminal's fd, a reserved word. The group follows
`SYS_SETPGID`'s rule and the terminal `SYS_TTY_SET_FG`'s. A new session at birth is not part of the
vote. Its bit is 5, because `SPAWN_EXT_ROOT` took bit 4 before this was built.

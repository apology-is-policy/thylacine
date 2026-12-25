---
id: chg-2026-12-22-spawn-job
type: chg
title: "A child is born in its job's process group, with the terminal"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-syscall-abi
  - sub-kernel-syscall-dispatch
  - sub-kernel-proc
  - sub-kernel-pts
  - sub-kernel-jobctl
  - sub-libthyla-rs
  - sub-utopia-eval
  - sub-utopia-interactive
established: []
closed: []
opened: []
mirrors-checked:
  - "usr/lib/libt/include/thyla/syscall.h: T_SPAWN_EXT_JOB, T_SPAWN_JOB_* and struct t_sys_spawn_ext_job, held by tools/check-spawn-args-mirrors.py"
  - "usr/lib/libthyla-rs/src/lib.rs: the same, as TSpawnExtJob"
depth: skeletal
created: 2026-12-22
---
[[dec-2026-11-13-spawn-job]] built: `SPAWN_EXT_JOB` names the child's process group and may give it the terminal, and ut starts every job with it.

**Mechanism.** The terminal is judged before a child exists. The group is judged, the child linked and the terminal's foreground group written in one hold of the process table's lock, before the child's first thread is made ready.

**A defect found on the way.** `rfork_internal` copied the parent's session and group outside that lock. A peer thread in `setsid` between the two reads gave a child the old session and the new group. Both are now read in the hold that links the child.

**Two more, from reading the change again.** A spawn could ask for a session of its own and for a group to lead: the child, a leader already, was then refused its session, and its hangup was silently not armed. The pair is now `-T_E_INVAL`. And `setsid` refused only a caller that leads its group, where POSIX refuses also when any other process is in the group with the caller's number: a leader that moved to another group first got its old number back in a new session, and a signal to a group goes by the number alone. That one is as old as the call.

**What a user sees.** A Ctrl-C or Ctrl-Z typed the moment a job starts reaches the job.

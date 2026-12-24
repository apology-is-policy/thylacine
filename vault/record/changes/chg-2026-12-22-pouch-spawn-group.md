---
id: chg-2026-12-22-pouch-spawn-group
type: chg
title: "posix_spawn serves the SETPGROUP attribute"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-pouch-process
established: []
closed: []
opened: []
mirrors-checked:
  - "usr/lib/pouch 0077: struct pouch_spawn_ext_job and POUCH_SPAWN_EXT_JOB, held to the kernel by tools/check-spawn-args-mirrors.py"
depth: skeletal
created: 2026-12-22
---
Every spawn attribute was ignored without a word. The kernel takes a child's process group in the `SPAWN_EXT_JOB` tail (operator vote 101), and Pouch sends SETPGROUP there now ([[sub-pouch-process]]).

**Why.** A program that asked for a child in its own group got one in the caller's. Rust's `Command::process_group` had to refuse instead.

**What changes for a program that set SETSID.** Its spawn fails with ENOSYS. It succeeded before, with the child in the caller's session.

**What is still not done.** SETSIGMASK: a spawned child starts with no signal blocked. It is not refused, because `system()` uses it.

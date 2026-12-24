---
id: chg-2026-12-22-pouch-spawn-cwd
type: chg
title: "posix_spawn serves the CHDIR action"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-pouch-process
established: []
closed: []
opened: []
mirrors-checked:
  - "usr/lib/pouch 0076: struct pouch_spawn_ext_cwd and POUCH_SPAWN_EXT_CWD, held to the kernel by tools/check-spawn-args-mirrors.py"
depth: skeletal
created: 2026-12-22
---
`posix_spawn_file_actions_addchdir_np` was ENOSYS at the spawn. The kernel has taken a child's directory since [[dec-2026-10-06-spawn-cwd]]; Pouch sends it now ([[sub-pouch-process]]).

**Why.** Rust's `Command::current_dir` is this call, and a program that wants a child elsewhere had no way that leaves its own directory alone.

**What is still refused.** `addfchdir_np` answers ENOSYS. The attributes are ignored in silence, the process group and the session among them.

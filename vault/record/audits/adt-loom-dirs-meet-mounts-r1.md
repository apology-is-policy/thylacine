---
id: adt-loom-dirs-meet-mounts-r1
type: adt
title: "A ring's directory operations meet what is mounted, round 1"
date: 2026-12-31
scope: [sub-kernel-loom, sub-kernel-syscall-dispatch]
reviewer: opus
model-start: "claude-opus-5-6"
model-end: "claude-opus-5-6"
verdict: clean
counts: {p0: 0, p1: 0, p2: 2, p3: 2}
findings: []
created: 2026-12-31
---
holotype-reviewer on Opus 5.6, the implementer's own family, over the ring's six directory operations through mounts and over the
move of the wait set off a submission's stack. It read the code and ran nothing. The re-cut of SYS_UNLINK and SYS_RENAME, the
replaced pins on every way out, and the wait's steps, samples and hooks were found to be what they were.

- F1, P2: an op on a directory whose mounted server had gone answered EIO, where votes M107 and M112 say ENODEV for every op.
  The walk that finds the directory is a synchronous call, and its answer was handed on. `loom_mounts_error` asks the sessions
  now. Test: `9p_client.loom_dirmut_mounted_server_gone`.
- F2, P2: the directory that comes back has a fid of its own, and the op held it until the ring was reaped, which within one ENTER
  came only when no op was free. About the 1024th op of a chain was EMFILE with one op in flight, and so was any open by the
  program's other threads. The proposed cure asked again after a refusal; the finished ops are reaped before each such op instead,
  so the other threads have their share too.
- F3, P3: the test saw no reference that is not given back, no resolution ahead of the refusal of an SQPOLL ring, no lost
  server and no peer that never rests. It sees each of them now, and a red leg names its operation.
- F4, P3: ten sentences that the change had made false, among them the ring's own contract in `loom.h`, and the reason for the
  size of the wait set. The stack gate counted a path's buffer and the poll thread's refused operations; two rows tell it.

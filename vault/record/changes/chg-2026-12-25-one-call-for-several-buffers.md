---
id: chg-2026-12-25-one-call-for-several-buffers
type: chg
title: "A native program reads or writes several buffers with one system call, and the C library copies none of them"
date: 2026-12-25
arc: arc-boosty
commits: ["0efbb354a"]
touched:
  - sub-kernel-syscall-abi
  - sub-kernel-syscall-dispatch
  - sub-kernel-vivarium
  - sub-pouch-fs
  - sub-pouch-net
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
The operator voted for one native call (vote 225, 2026-12-25). The kernel moved a Linux guest's vector as one transfer already; a native program had no such call, so Pouch gathered every vector into one buffer: on the stack, in a heap block, in a mapping. With the copy came ENOMEM and a cleanup record in calls that are async-signal-safe, a cut at 128 KiB in a blocking writev, and a fault where musl answers EFAULT.

`SYS_VECTOR_IO` (146) is the guest's code with a direction and a position as flags ([[sub-kernel-syscall-dispatch]]). It takes sixteen entries more than IOV_MAX, for what a library puts around its caller's own. Pouch 0085 puts the vectored calls and the socket calls on it: a datagram's header is an entry in front, the end of a message nobody has room for goes into entries behind that share one buffer.

Two calls instead of one were considered (a read and a write, as Linux has them, and two more with a position). One call with two flags keeps the four from drifting apart, which is how the plain ones are built inside the kernel too.

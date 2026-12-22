---
id: chg-2026-12-23-loom-ring-ops
type: chg
title: "A Loom ring's operations are its own, and as many as its completion queue has entries"
date: 2026-12-23
arc: arc-boosty
commits: ["*(pending)*"]
touched:
  - sub-kernel-loom
  - sub-pouch-fs
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/LOOM.md 8.2 (SETUP) and 8.2a (its errors)"
  - "docs/BROWSER-IPC-DESIGN.md section 9, docs/ARCHITECTURE.md I-32"
  - "docs/AUDIT-TRIGGERS.md: the Loom row"
  - "specs/SPEC-TO-CODE.md: loom.tla Reap, loom_multishot.tla Consume"
depth: skeletal
created: 2026-12-23
---
Reviewer B of round 4 (B4-3) found that a ring's operations were kernel heap that no budget counts, up to 4 MiB for a ring charged 384 pages. Reading that further, there was no bound: a multishot op between two shots has no slot in the completion queue and is not finished, so nothing counted it and nothing reaped it. Any program with one file of a 9P server could take the kernel's memory. This is older than B-4.

`with_ops` makes `cq_entries` operations with the ring, in single pages of the user pool, charged in the ring's record. With none free an entry stays in the submission ring, as with a full chain. `loom_reap_terminal` gives an operation back in the hold that unlinks it, before it releases the pins. Names of a directory operation end with the submit.

**What a program may notice:** a ring cannot have more multishot streams than its completion queue has entries, and a ring costs more pages (30 where it was 12 with 128 entries).

**Not chosen:** pages charged as they are needed. The poll thread would have to charge a process it is not, and a submit could then fail for memory. A smaller number: a batch would stop earlier than the completion queue lets it.

Beside it: `loom.held_ops_need_room` takes 64 entries, whose block is more than one page, and refuses at two points; `loom_idle_for_test` counts both free lists, where a test had looked at the first entry only; and the Pouch descriptor fixture runs the real `__pouch_pipe`, so that ENFILE for a pipe without memory has a witness (B4-5).

**What ran:** the real functions in a model with one driver on the host, 715,000 operations and 112,000 streams with links, drains, failures and late replies; four planted faults are caught. The kernel tests compile and have not booted.

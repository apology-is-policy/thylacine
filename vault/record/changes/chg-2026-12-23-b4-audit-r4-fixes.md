---
id: chg-2026-12-23-b4-audit-r4-fixes
type: chg
title: "B-4 audit round 4: a hard link is a name too, and SYS_PIPE's errno leaves the kernel"
date: 2026-12-23
arc: arc-boosty
commits: ["*(pending)*"]
touched:
  - sub-kernel-loom
  - sub-kernel-syscall-dispatch
  - sub-kernel-weft
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/BROWSER-IPC-DESIGN.md sections 10 and 10.2, docs/LOOM.md 8.5.1, docs/ERRORS.md (ENOTDIR and ENOMEM were already written as the code now is)"
  - "docs/AUDIT-TRIGGERS.md: the Loom row and the row of a child whose root the spawner chose"
  - "Pouch patch 0073: the comment above __pouch_pipe"
depth: skeletal
created: 2026-12-23
---
Round 4 read the fixes of round 3 ([[dec-2026-12-22-b4-same-file-again]]). What it found, and what changed:

**A third way to the same file with more rights.** A confined Proc that has a file for reading and a directory of the same 9P session could link the file into the directory with a Loom `LINK`, and open the link for writing. The gate now asks such a Proc for the write right on the source, and does not take that of an `O_PATH` handle. Nobody else is asked, as POSIX has it. Witness: leg 9 of `9p_client.loom_dirmut_dac`.

**`SYS_PIPE` answered -1 after all.** `syscall_dispatch` flattened every refusal, so vote 22 had no effect, and Pouch turned a full table into ENFILE. Witnesses: `sys_pipe.a_program_reads_the_errno`, `pipe-probe`, `pouch-hello-fd` (`pipe-full`).

**Two uses of a held op's entry after it was marked done**, when a second thread drives the same ring: a cancel that found no room, and the unknown opcode's errno. They were a use after free while each entry was a `kmalloc`, and a mix-up inside the ring's own block since. A cancel has a state of its own now, CANCELLING.

**Smaller:** the phenotype's TCSETS on the console answers a confined Proc EPERM; SYS_WEFT_MAP asks it for both rights, since the mapping is read and written; SYS_OPEN_CREATE asks whether its base is a directory before it looks at the path.

**Two tests of round 3 could not pass:** one mounted a file on itself, and `loom.setup_rollback_identity` still wanted the ring's old charge. `tools/test-loom-receipts.py` did not compile.

**A correction.** The decision record of round 3 says that Linux's `openat` answers ENOTDIR for a descriptor that is not a directory. That is true of a relative path only: Linux does not look at the descriptor when the path is absolute. Here "/" is relative to the base, so the rule stands on its own.

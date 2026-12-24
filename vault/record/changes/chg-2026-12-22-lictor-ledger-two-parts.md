---
id: chg-2026-12-22-lictor-ledger-two-parts
type: chg
title: "Lictor's ledger has a place for everything the compositor admits, and a part that no program can fill"
date: 2026-12-22
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-lictor
  - sub-tapestryd
established: []
closed: []
opened: []
mirrors-checked:
  - "kernel/include/thylacine/handle.h: PROC_HANDLE_LIMIT_EXEMPT (16384) is above the ledger's 12928 places; a host test in usr/lictor/src/limits.rs reads the header"
  - "usr/lictor/src/backend/gpu.rs: the retired and owed lists are bounded by MAX_OBJECTS and grow with it"
depth: skeletal
created: 2026-12-22
---
The ledger had 4096 places for every program and the compositor together. The compositor admits four GPU clients with 1024 buffers each, so clients within their limits filled it ([[sub-lictor]]). A process could not hold that many handles until vote M116, and the first device run that tried stopped at 4075 buffers, with an I/O error.

**What it is now.** Two parts, sized from the bounds that the compositor has for its clients (`limits.rs`). A program's object can take no place in the compositor's part, so a new window opens whatever the programs hold. A full ledger is answered as out of memory.

**What was looked at and is sound.** A buffer that its program frees under a running job is still charged: the compositor keeps its record until the context has no fence in flight, and counts what a wedged context leaves ([[sub-tapestryd]]).

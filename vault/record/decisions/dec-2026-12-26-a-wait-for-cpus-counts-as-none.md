---
id: dec-2026-12-26-a-wait-for-cpus-counts-as-none
type: dec
title: "To the choice of who takes a caught note, a wait that only CPUs bound is no wait"
date: 2026-12-26
status: standing
decided-by: user-vote
affects:
  - sub-kernel-notes
  - sub-kernel-rendez
  - sub-kernel-addrspace
created: 2026-12-26
---
## Fork

ARCHITECTURE.md 8.8.3 chooses which thread of a program takes a caught note, and passes over one in a
wait that will not unwind for a note. [[dec-2026-12-26-standstill]] made a thread sleep on its way to
EL0 while a sibling's fork copies the space. That sleep was such a wait, so the choice fell on a
sibling in a poll, whose call ended with EINTR although the first thread was at its tail a moment later
(audit round 41, F1). And a terminate latch ended that sleep, as it ends every sleep but the five of
8.8.2, and so decided the program's death before the handler of a note that came first (F2).

## Options

Count the sleep as no wait, and let only a decided death end it, since nothing but CPUs bounds it. Or
leave both rules as they are, with a call interrupted and a handler passed over now and then.

## The call

The operator, 2026-12-26 (vote 38), as recommended. 8.8.3: such a wait counts as none, its thread
reaches a tail soon. 8.8.2: a sixth wait that no latch ends. 6.5: one *whose death is decided* does not
wait for a copy, where it said one that is to die.

## Rationale

The rule's own reason ([[dec-2026-10-12-note-target]]): a thread that is not blocked reaches a tail
soon, so a sleeper is woken only when none can. A thread that waits for a CPU alone reaches it as soon.

## Consequences

`sleep_brief` is that kind of wait and has one user, the wait for a copy. A wait for a server, a peer's
pace or a person must not use it. The other five stay on `sleep_death_only`.

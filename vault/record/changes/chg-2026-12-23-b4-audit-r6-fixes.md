---
id: chg-2026-12-23-b4-audit-r6-fixes
type: chg
title: "B-4 audit round 6: the poll thread does not follow its owner's address space, and no ENTER sleeps over what it could take"
date: 2026-12-23
arc: arc-boosty
commits: ["*(pending)*"]
touched:
  - sub-kernel-loom
  - sub-kernel-burrow
  - sub-kernel-proc
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/LOOM.md 8.2 (ENTER) and 8.6 (drive_gen, the poll thread's loop, NEED_WAKEUP)"
  - "docs/AUDIT-TRIGGERS.md: the Loom row"
  - "specs/SPEC-TO-CODE.md: loom_role.tla, EnterCqReg"
depth: skeletal
created: 2026-12-23
---
Round 6 read the fixes of round 5 ([[chg-2026-12-23-b4-audit-r5-fixes]]) alone. Beside it a host model of the ring with real threads was built: the ENTER, its wait, the completion, the reap, the free, the poll thread and the deferred wakes are cut out of `kernel/loom.c` and `kernel/poll.c`, and the 9P client and the sleep are stand-ins. Its server answers nothing while a sleeping thread could still take something, so a thread that sleeps over an entry, or over a stream's next shot, is a stall.

**R6-1, new in round 5.** An operation's buffer pin settles the owner's charge since round 5. On a polled ring the poll thread does that, and an exec of the owner does not wait for it: it could read the old address space after it was freed, or refund the new one. The drop now hands out whose pages they were, and the refund looks for that space under the lock that exec swaps it under.

**R6-2 and R6-6.** The sleep for a sibling that is still submitting did not test `drive_gen`. The model showed that this alone is not enough: slots the program freed by reaping were no event for a sleeper either. An ENTER reports them now.

**R6-3, older, wider since round 5.** A LINK whose entry had gone back did not bind the next entry, which ran though the first had failed. The ring remembers the failure. The first version of the fix forgot it again when an older operation ended later; the model with one driver, whose excuse for this very bug was taken out, found that.

**R6-4, R6-5, R6-7, R6-8.** An ENTER owes slots and not accepted entries. Giving chain entries back wakes the waiters. An ENTER that has what it waits for takes nothing more. A refused buffer registration settles what it had pinned.

**Two more, found by the model, as old as the poll thread.** An ENTER cleared NEED_WAKEUP though the poll thread went on sleeping, so a program that goes by the flag was never served again. And the poll thread parked over a chain that was only done when the queue was full, and an ENTER waited for it for good.

---
id: chg-2026-12-26-a-space-stands-still
type: chg
title: "A fork's copy goes in pieces while the space stands still, and lent memory leaves like any other"
date: 2026-12-26
arc: arc-boosty
commits: ["1b338bbe8", "10541c252", "24d98af23", "f2d48b963", "2e2c398d1", "f7c0d8614", "66495ddf1", "571eba4fd", "ac16b404e", "81aca9b9f", "bfce93ed3", "213845e5e", "1d784b6e0", "17806ca81", "9ac71af4a", "40d2a098a", "9f5e950a6", "93c3bb391", "f1661cee0", "f2396f06d", "f82e878ce", "2b8347684", "f7f5a1ab2", "96edac1e7", "066a0d360", "762fc3df1", "d8c0c913e", "6b5e1e154", "1ccdd2fac", "2e781fca8", "ad61a4889", "c0f64ee60", "46b83b465", "966940c57", "cd6504ecc", "b85993475", "e97f052e1", "7f86578b4", "d6461bca3", "457ba5739", "599a3afe7", "c1a040551", "fb9974d15", "cb8d220d2"]
touched:
  - sub-kernel-addrspace
  - sub-kernel-burrow
  - sub-kernel-vma
  - sub-kernel-mmu
  - sub-kernel-fault
  - sub-kernel-notes
  - sub-kernel-death
  - sub-kernel-waterhole
  - sub-kernel-ninep-dev9p
  - sub-kernel-thread
  - sub-kernel-loom
  - sub-kernel-poll
  - sub-kernel-rendez
  - spec-fork-copy
  - spec-fork-turns
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/ARCHITECTURE.md 6.5, 7.9.1, 8.8.2, 8.8.3"
  - "specs/fork_copy.tla (12 configurations, ten planted faults), specs/fork_turns.tla (7, six), specs/SPEC-TO-CODE.md"
depth: skeletal
created: 2026-12-26
---
[[chg-2026-12-25-long-calls-give-way]] left two calls that held an address space's lock for as long as their program liked: a fork's copy, and the unmap of memory that another program lent. The operator asked for both (vote 31) and approved the words of ARCHITECTURE.md 6.5 ([[dec-2026-12-26-standstill]]), and later those that the reviews had changed, with 7.9.1 ([[dec-2026-12-26-who-waits-for-a-copy]]).

**A space stands still during a fork.** The copy takes 256 mappings, pages or index nodes a hold. Between two holds the lock is free, but whoever would change the space waits, asleep: `AddrSpace.copying` names the thread that forks, and `addrspace_lock_change` is the lock for everybody who changes mappings or takes pages. So the child has the memory as it was at one instant, the end of the copy. A store through a leaf that is still in goes on, for no lock could stop it, and the child has it. Two other designs were written down and dropped: a copy that follows changes made meanwhile, and a lock for each part of a space.

**The parent is marked last.** `VMA_FLAG_COW` is never taken back, so it is set in a last walk, and only for a child that lives.

**Three stretches hold copies off,** because they can neither wait nor be refused: the store of an exiting thread, the unmap in the clunk of a weft file, and the frame of a note. The third was found by reading the diff again and not by a test: with a sibling's fork running the frame was refused, the note stayed queued, and the call it had ended went back with EINTR, under SA_RESTART too (93c3bb391).

**The next copy begins after everybody that the last one woke** (762fc3df1). Siblings that fork without a pause could keep a thread from its own memory for good, for each copy began before the thread had the lock. Whoever waits holds copies off now. A thread that a debugger or a shell has stopped does not, for another program's fork on the same memory would wait as long as the stop. A note holds them off until its frame is written.

**After a page fault that waited, the space rests** for a quarter of a tick before the next copy (`copy_rest_until`), so that the instruction can run. Else a fork in a band above, on the same CPU, took the page back each time before it did (audit round 38; on the Pi one store at the first fork and none during the next 200).

**Nobody waits awake for a copy** (d8c0c913e). A fork that is held off sleeps and looks again at a tick; a waiter that is stopped parks with nothing held off and looks again when it goes on. A thread that is to die and has still to change the space sleeps under `Thread.death_held`, which was `kthread_join_active` and loom_free's alone. Two threads that waited awake in a band above would have kept the CPU from the one they wait for (audit round 37).

**Forks take turns** (`struct copy_turn`, [[spec-fork-turns]]). The first in the ring copies, and calls the next when it leaves; one that is stopped, refused or to die gives its turn back. The end of a hold wakes no fork: that wake took the CPU from the thread whose wait had just ended, and with a third thread computing on it the page was gone before the store was made, every time (audit round 39; seen on the Pi). A fork that waits for a moment without a hold looks once a tick, and nothing bounds the number of its looks; the holds are its own program's and last microseconds (audit round 40).

**Beside threads that fork without a pause** a page access met one copy at most, whether 1, 3 or 8 of them fork: 8.5 ms at the longest, 9.4 for an access of two pages (one boot each). When the next copy did not wait for whom the last had woken it was 1, 5 and 19 copies and 62 ms. Each of 8 such threads waits for the 7 others and no more.

**Lent memory leaves in pieces** as the program's own does, and counts against the shared-in budget until it has gone. The fault puts back a waterhole's leaf that is touched before the hold, and needs no memory for it: a waterhole keeps one leaf in each page table that serves it until the hold (066a0d360).

**One wait for the other CPUs in a hold,** whatever number of mappings it clears (`struct user_clear`).

**The map of a waterhole** put up to 32,768 leaves in in one hold. It takes 256 a hold now, still before the call returns.

**The one hold of an unmap stays,** as long as the range has mappings: it is what makes a refused unmap change nothing (vote 36). Its three walks over the mappings became one, and past the first 256 they leave the list in one step.

**Times on the Pi** (KVM, one boot each, two where there are two numbers, 2026-12-26; longest hold of the lock, then the whole call):

| Call | Before | Now |
|---|---|---|
| fork, 32,768 mappings, a page in half of them | 67.8 ms, 141 ms | 0.49 and 0.61 ms, 66 and 99 ms |
| fork, 256 MiB in one mapping | 7.8 ms, 24 ms | 0.13 ms, 17 ms |
| unmap, 16,384 lent pages in as many GiB | 27.4 ms, 159 ms | 3.7 ms, 161 ms |
| unmap, 16,384 maps of one waterhole in as many GiB | 30.1 ms, 181 ms | 19 to 21 ms, 176 ms |
| map of a 128 MiB waterhole | 6.1 ms, 6.1 ms | 0.08 ms, 6.0 ms |

**A thread asleep for a copy counts as one that runs** (599a3afe7). Notes and stops had been written for threads that run or spin on their way to EL0, and this one sleeps there. The pick of who takes a caught note took the sleep for a wait on a server, passed the thread by and ended a sibling's poll with EINTR; a terminate latch ended the wait, and so the program, before the handler of a note that stood in front; and a stop that came as the wait ended was overtaken by the handler. `sleep_brief` is a sleep for a wait that only CPUs bound: the pick sees no wait in it, and only a death that is decided ends it. The tail looks for a stop once more after it (audit round 41, of the two merges with main; round 42 of the cure). The words are in 8.8.2 and 8.8.3 ([[dec-2026-12-26-a-wait-for-cpus-counts-as-none]]).

**What still goes in one hold.** The unmap of a device window; the decision of an unmap, for each mapping of the range; and the walk of the mapping list, once a piece.

**What was run.** Kernel suite: 3349 of 3349 in a whole boot on the Pi (KVM, main's images), `Thylacine boot OK`. On GitHub's machines with 1, 4 and 8 CPUs, and with the undefined-behaviour checks, the red tests are the 98 that are red with main's kernel too (no ramfs there), and the kernel without the suite boots as main's does. 97 planted faults, each red in the test it is named for; `w_create_path_first` on the Pi alone, for its test needs a ramfs. Models, every configuration with the verdict it claims: `fork_copy.tla` (12), `fork_turns.tla` (7), `tail_order.tla` (9), `caught_target.tla` (18). On the Mac the host checks pass whole (47 programs, 564 legs), and the kernel builds with its clang 22.1.4, with the suite and without. Reviews 36 to 42, no P0 and no P1. The kernel's deepest stack is 13,120 bytes of 13,312 with the suite and 13,056 without, with both compilers (22.1.4 and 22.1.8).

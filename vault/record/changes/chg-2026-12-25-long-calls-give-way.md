---
id: chg-2026-12-25-long-calls-give-way
type: chg
title: "A system call whose length its program chooses gives the CPU away, and the space's lock"
date: 2026-12-25
arc: arc-boosty
commits: ["d881c65e2", "8948d4fe7", "f17787d70", "f4939c78a", "5944732f4", "95cd38831", "889d98700", "46fc1cc6b", "3693f1672", "230b1fbd9", "fbcb310e1", "f21d7d12a", "53e68dbc3", "9027a837f", "e037c42aa", "bb556a1ca", "1e71c1db8", "8bf4bbf26", "3b9b4c2ad", "cd7752e53", "006c63419", "1240bd14b", "5bb0e3387", "679bdff21", "599cdba46", "af5da8208", "13cedb6cd", "ff565c1c7", "1bd662acf", "2cec84acb", "f3cd1c1af"]
touched:
  - sub-kernel-burrow
  - sub-kernel-vma
  - sub-kernel-mmu
  - sub-kernel-sched
  - sub-kernel-loom
  - sub-kernel-syscall-dispatch
  - sub-kernel-addrspace
  - spec-capacity
  - sub-kernel-death
  - sub-kernel-fault
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/ARCHITECTURE.md 6.5, 8.12"
  - "specs/capacity.tla, specs/SPEC-TO-CODE.md"
depth: skeletal
created: 2026-12-25
---
A syscall body is not preempted (ARCH 8.12). A loop as long as its program likes therefore kept its CPU for all of it, and where it held the address space's lock, every page fault of the process waited too.

**What gives way now.** The eager attach (its memory is made with the lock free), the populate, the copies out of a file, `SYS_ICACHE_SYNC`, the decommit and `MADV_DONTNEED`, the unmap, a change of permission, `MAP_FIXED` over what is there, the end of a code region, the free of a dead Burrow, the end of an address space, the leaves a fork takes from its parent, the close of a dying thread, and the walk of a Loom chain.

**How.** `sched_loop_pause` takes, every 256 steps, the switch a tick asked for, and says when the thread is to die. `sched_loop_offer` is the same for a free, which cannot stop and does not know its caller: under a counted lock, or outside a syscall, it does nothing.

**An unmap is still one step.** Its leaves go out ahead of it in pieces, which nobody sees: a touch puts one back. Then one hold of the space's lock decides every refusal, takes the whole range away from its addresses and gives back at most 256 pages. The mappings past that leave the space's list with their pages and their charge, and the call gives them back in pieces of 256 before it returns. The first form of this unmapped piece by piece, and the audit refuted it: a sibling's mapping could make the call fail after its first piece had gone, and a `MAP_FIXED` refused that way had already dropped the old pages.

**What a pending unmap asks of others.** A fork copies whole Burrows, so it finishes what is leaving first. The merge of anonymous mappings refuses a Burrow that has more mappings than the list shows. `capacity.tla` has the leaving mappings and a fault for the second rule.

**What leaves is counted by nobody, so one long unmap leaves at a time.** `vma_count` falls when a mapping goes out of the list. An unmap longer than a piece therefore finishes what others have left before it takes its own, in the same hold (audit round 29, F2). To count them instead would have refused a sibling's `mmap` for memory on its way out. A helper may still be freeing when the owner returns; the budget is right all the same, for a dead Burrow's record goes back in the hold that ended it (F3).

**A payer's hand-over is one step.** The fault that makes a space the payer of shared memory gave back what the space had paid for single leaves of it. It looked for each mapping from the head of the list, with interrupts masked: 5.3 s for 65,533 pieces in a host program (audit round 29, F1; older than this change). One walk with the leaves counted in the page tables was still 100 ms for a page in each GiB of 64 TiB, in a host program too (round 30, F1). Now all pieces a space has of one such Burrow share one record (`struct Stake`): how many pieces, how many leaves the space was charged for, and whether it pays. The hand-over reads the number and walks nothing.

**The same record answers for an eager block.** Whether a piece that goes is the space's last, and whether a clone is at the first, were answered by a ring of the block's pieces (`struct BlockVma`). The stake's count and its child's stake answer both. The ring, `VMA_FLAG_PAYER` and the count over the page tables are gone. A refund of more leaves than were charged is an extinction.

**Others' unmaps are waited for first.** A long unmap and a fork sent their leaves ahead and then waited for what others had taken, so a sibling had time to put the leaves back (round 30, F2). They wait first, and again if something else was taken meanwhile.

**The words of ARCHITECTURE.md are the operator's** ([[dec-2026-12-26-long-loops]]): 6.5, 8.1, 25.4 and I-32.

**What still goes in one hold.** A fork's copy of the space, for any length (68 ms on the Pi for 32,768 mappings); the leaves of memory another program lent (at most 32768; 27 ms for 16,384, one in each GiB); a device window; and the walk of the mapping list, once a piece.

**A fault may have the last drop of an image.** A sibling can unmap a private file image while a fault reads a page of it, and an unmap leaves the pages resident. The fault then freed all of them with interrupts masked. It runs that drop as a dying thread runs its last steps (`sched_body_begin`): marked as a syscall body and with interrupts served (audit round 31, F1; older than this change).

**The leaves go ahead by what is installed.** The pieces were cut by resident pages, so each second look at a range cost as much as the first. A sibling that keeps unmapping then multiplied a fork's work (round 31, F2). `mmu_leaves_end` counts the leaves in the page tables instead, and what was taken out already costs little.

That bound the leaves found and not the looking: 60,000 mappings with none were passed over and copied in one hold, 93 ms on a Mac where it had been 59 (round 32, F1). A piece has 65,536 steps too, and a call that finds something taken meanwhile looks four times at most (F2). The longest hold of that fork is 55.5 ms now, and all of it takes 182 ms instead of 90, for each piece walks the list of mappings from its head.

**A walk reads no empty line of a page table.** The passes ahead had their limit, and the one hold after them walked the same empty entries again: up to 90 ms on a Mac for a program that keeps one page in each of 32,766 GiB (round 33, F1; older than this change). A user page table now has a bit for each of its cache lines with a valid entry (`page->table_lines`), and one search, `table_next`, answers every walk. An unmap waits for the TLB once for all the leaves of its hold, however many tables they were in. The hold gives back at most 64 of the leaf tables it empties, the call the rest afterwards in pieces (`GONE_TABLES`, `mmu_reclaim_tables`); each table given back has a wait of its own, so a hold waits 129 times at most (round 34, F3). The longest hold of the round's own programs, on the Mac and without the time of TLB invalidates: a fork 63 to 7.5 ms, an unmap 77 to 8.9 ms, an unmap of lent pages alone 26 to 5.3 ms.

**What an unmap gives back after its hold, in this order:** the tables, for they stay paid for and nobody else finds them; the dead Burrows, whose last drop may close a file and sleep; the mappings that are leaving (round 34, F1).

**A piece may end with a live Burrow.** An image that only the cache holds, of a session nobody can open again, comes off the stack of the dead with a reference of its own, and the cache is asked to let it go ([[sub-kernel-image]]). The cache lets up to 128 images go in one call and offers the CPU between two. An unmap or an exit that ends many such images asks for each in a call of its own, so the CPU is offered after each there (round 33, F2).

**Times on the Pi, 256 MiB, all touched (one boot, 2026-12-25).** An unmap takes 37 ms and its longest piece 159 us; a decommit 48 ms and 273 us; a change of permission 17 ms and 96 us. A fork takes 24 ms, of which the copy is one hold of 7.8 ms. Before, each was one hold (31.6, 45.2, 11.7 and 18.5 ms). The times are of 058c91308, before the leaves were cut by what is installed. A hand-over with 32768 pieces is a fault of 1.3 ms: the look-up of the mapping walks their list, and the hand-over itself nothing.

**What was run.** On the Pi (KVM, one guest), 2026-12-25: 1bd662acf whole, 3089 of 3089 kernel tests; before it ff565c1c7, 3089, and a91e4ebd4, 3086. 599cdba46 was red, by a test that dropped one cached image twice (13cedb6cd; the kernel stops at such a free now, `burrow.cached`). Planted faults on a91e4ebd4 18, on ff565c1c7 17, on 1bd662acf 5 (the fifth only after its test had a limit that could fail, 2cec84acb: 3089 of 3089 too). On the host: tools/test-burrow-ranges.py (36 faults), test-burrow-files.py (8), test-user-tables.py (27). Audit rounds 28 to 34. Merged with main b6bd0bc69 on 2026-12-26 (1d55ead4e): 3137 of 3137 and the whole boot, again on the Pi; 30 planted faults in the merged parts, 28 red by their own test, one by an earlier test of the same thing, one green by design; audit round 35 on the interplay with main, 0/0/0/3. The Mac: d25e235ea on 2026-12-26, with main c1155c8d4 in it: 3137 of 3137 and the whole boot, 421 of 421 host legs, `y_reap_says_terminal` red by its test between two green controls, both kernels, 50 of 50 SMP boots (default on 1, 4 and 8 CPUs, UBSan on 4 and 8) and the three console pictures.

---
id: chg-2026-12-25-one-page-stock
type: chg
title: "Each CPU parks single pages alone; a 2 MiB block goes back to the buddy at once"
date: 2026-12-25
arc: arc-boosty
commits: ["5a991da38", "b556f59be", "f92082714", "1ea39d3e3", "9e1734d31", "eb251fbdc"]
touched:
  - sub-kernel-mm-phys
  - sub-kernel-mm-slub
  - lock-magazine-set
  - lock-kmem-cache
  - lock-buddy-zone
  - lock-larder-l-lock
  - gate-magazines-tsan
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/ARCHITECTURE.md 6.3, 6.4"
  - "docs/AUDIT-TRIGGERS.md, the Allocator row"
  - "docs/DESIGN-OVERVIEW.md, the allocators"
depth: skeletal
created: 2026-12-25
---
Each CPU kept two stocks of free memory in front of the buddy: up to 16 single pages, and up to 16 blocks of 2 MiB. The second is gone ([[dec-2026-12-25-one-page-stock]]). On eight CPUs it could hold 256 MiB, as much as the whole least reserve, for blocks that are few and are zeroed before use.

**What stays.** The single pages, the lock of each CPU's magazine, and the last try before a refusal (`mag_alloc_last`): one parked page keeps the block around it from merging.

**The tests.** The one for the last try used the parked halves of a 4 MiB block, so it lost its premise. It gives such a block back in pieces now, the last two of them single pages. A thread that takes one of the pieces meanwhile would hold the block apart, so there are three tries. A new test takes the other side, for every order the machine has a block of: the buddy gives one block for one asked, and has it back as soon as it is freed.

**The host model** built the pre-lock source with today's header, which no longer has two stacks. It takes both from the same commit now.

**What was run.** The whole boot on the Pi at eb251fbdc, 3025 of 3025 kernel tests, with the programs of an older image. Six planted faults, each red by the test named for it. The host model's ten legs under ThreadSanitizer (tools of 3418437f6): two clean, eight red as they must be. Nothing was measured of the zone lock's contention for blocks of 2 MiB.

**What the audit found** (round 27, 0 P0, 0 P1, 0 P2, 6 P3). Nothing in the mechanism. Three tries that did not cover the final count, a test for large blocks that knew one order, a claim that the guest test sees a peer's parked pages (the host model does, and has a leg for it now), a model that left out what it did not know, and some sentences. One of those is in the decision note, which stays as a record: every stock is emptied before a refusal, but not for a caller that said it can do without (`KP_NOWAIT`). And an older fault: a small allocation lost that very word on its way to the page allocator ([[sub-kernel-mm-slub]]).

**The cure of two of them opened a hole.** With three tries, a planted fault that takes eight blocks for one turned from red to green: the first try filled the stock, and the second then saw one block go for one asked. Each try starts with the stocks empty now. It was seen because all faults were run again after a change to the tests alone.

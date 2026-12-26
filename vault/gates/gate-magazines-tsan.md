---
id: gate-magazines-tsan
type: gate
title: "The per-CPU magazines under ThreadSanitizer"
proves: "That the actual mm/magazines.c bodies (extracted, not copied by hand) let no peer touch a CPU's magazine set outside that set's lock: three host threads churn their own sets through mag_alloc/mag_free while a fourth runs magazines_held_pages and magazines_drain_all, and the run draws no TSan report, hands no page to two owners and returns every page to the zone exactly once. Its discrimination is shown in the same run: dropping the drain's lock, the count's, mag_alloc's or mag_free's, or modelling the pre-lock tree (b057de8eb), must each draw a race report. A second clean leg has four owners in a zone of 84 pages, each taking a permit before he asks, as many permits as pages, so that nobody may be refused: mag_alloc_last without its drain, one that drains its own CPU alone, a refill that parks, and a free that parks must each be refused at least once."
blind-to: "ARM weak memory (TSan models the host's C11 semantics, not ldaxr/stlr); guest timing and the real spinlock, IRQ mask and preempt accounting (the guest twin is phys.drain_meets_live_owners); the clustered-SoC fold of two CPUs onto one slot; and any caller outside the extracted functions, since the zone and the CPU id are host doubles."
invocation: "python3 -I tools/test-magazines.py --mutants --logs <dir> (Homebrew LLVM clang; under a mac lease)"
created: 2026-10-21
updated: 2026-12-26
---
## Method

`tools/test-magazines.py` extracts the magazine functions from
`mm/magazines.c` and the structs and sizes from `mm/magazines.h` into
`tools/host-tests/magazines.c` (a source with a function the harness does not know is refused), whose shims stand in for the kernel: a
mutex-backed zone that counts a double free, a thread-local CPU id, and
spinlocks where `spin_lock_irqsave(NULL)` is an IRQ mask and so excludes
nothing on a peer CPU. A binary without `__tsan_` symbols is refused, since
an uninstrumented run reports nothing.

The clean leg passes only with no TSan output, exit 0 and a clean
conservation audit. Every other leg (four one-sided lock drops and the
pre-lock source, with its own header, read from git at b057de8eb) passes only when TSan reports a
race. The legs with 84 pages pass by their count of refusals: none in the clean one, some
in each of the four that leave pages parked behind a last try. Nobody drains in them: a standing drainer
empties the sets for everybody, and one of the three mutants then went unseen. The zone
pauses for a random time before its lock, for the windows are a few instructions wide. `alloc_pages` and `free_pages` are
re-stated in the fixture for them, not extracted.

Those refusals came by chance of the threads' order, and one gate run beside seven other drivers
met none for a planted fault (2026-12-25; with 24 copies at once 12 runs of 48). So three scenes
come first, played by one thread for all CPUs: pages parked on a peer, a page freed between a last
try's drain and its look at the zone, a peer's refill in the same place. Each fault is refused in
its own scene, every time, and the driver asks for that count.

The count's own leg (2026-12-26) drew no report at first: the model threw the sum away, so the
compiler dropped the reads that were to race. The drainer stores it in a volatile now.

## What it has and has not caught

Its predecessor, the operator-directed double of 2026-10-07
(work/oct5-as-r9/mag-double), measured 7575 silent double allocations on
the pre-lock bodies with the #807 count guard firing zero times
([[sub-kernel-mm-phys]]). Manifestation of the corruption is schedule
dependent; the race report is not.

Its first run (2026-10-21, at 72298812e) passed the clean leg and the three
lock drops. The pre-lock leg did not build: that body never initialises a
lock, so the harness's inline `spin_lock_init` went unused, which
`-Wunused-function` reports and `-Werror` refuses. The shim is now a macro,
and all five legs' sources pass a syntax-only build. Since then it has run
three times, twice at 01c819efc and once at 7062e8926, and passed all five
legs each time. The clean leg drew no report and returned 512 of 512 pages
every time. On the pre-lock bodies TSan reported 11 or 12 races, and the
zone audit found 23 to 94 pages handed to two owners and 9 to 26 double
frees. The counts vary from run to run; the race reports do not go away.

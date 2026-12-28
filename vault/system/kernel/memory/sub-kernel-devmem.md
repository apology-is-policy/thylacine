---
id: sub-kernel-devmem
type: sub
parent: moc-kernel-memory
title: "Memory for devices — a region they all reach, given out once"
code:
  - mm/devmem.c
  - mm/devmem.h
  - kernel/test/test_devmem.c
audit: hard
guarded-by: [inv-i5, inv-i32, inv-i34]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/BOARD-MEMORY-DESIGN.md section 20"]
created: 2026-12-28
updated: 2026-12-28
---
## Purpose

Two things that QEMU's machine never asked. On a real board a device may reach only a part of
memory (`dma-ranges`; on a Raspberry Pi 4 the older masters have the first GiB), and it may go on
after its driver has died, since the kernel can stop virtio's transports and PCI functions and
nothing else. So the buffers of such a board's drivers come from 64 MiB that all of its devices
reach, and no piece of them is given out twice.

## Contract

- `devmem_rules()`: whether this board's plain buffers come from the region, or from nowhere where it
  found no place for one. False on every machine without a limited bus, QEMU's `virt` among them, and
  then nothing here is asked for a page.
- `devmem_alloc(bytes)`: whole pages, zeroes in memory and not in a cache, or NULL when there is no
  room. There is no call that gives pages back.
- `devmem_place(&d, bytes)` is the arithmetic alone, over a region that a test can make up.
- `devmem_left_behind(who, bytes)` counts what nobody holds any more and a device may still go
  to, from the region or, on a board without one, from the page allocator. It takes this file's lock
  and no other, and does not wait. `devmem_say()` prints the sum of the last program in one line.
- `devmem_counts()`: all, given, left; in `/ctl/memory` ([[sub-kernel-devctl]]).

## Mechanism

**The place** is found with the map of memory, before the direct map's tables and the frames have
theirs ([[sub-kernel-mm-phys]], `ram_place_for_devices`). The region is held, so its frames stay `PG_RESERVED`: the buddy
never sees them and no block grows into them.

**Two cursors.** Nothing ever comes back, so there is no free list. Small buffers go up from the
start, each on a multiple of its size rounded up to a power of two. Pieces of exactly 4 MiB
(`DEVMEM_FRAME`, a panel's frame) come down from the end, and the upper 16 MiB are for those alone:
small ones cannot take a panel's place. The two cursors never pass one another.

**One attribute everywhere.** These buses do not see the CPU's caches (nobody says `dma-coherent`), so the region is
Normal and not cacheable in the kernel's direct map ([[sub-kernel-mmu]]) and in every program's
([[sub-kernel-fault]]). There is no second, cacheable view that the CPU could read ahead into. The
loader may have left lines of it, so each piece is cleaned and thrown out of the caches when it is given out, before it is
zeroed.

**Who is not trusted to say that it is done.** A driver that closes a buffer may have a device that still has the
address; so may one that died, and the next driver of the same device could get an answer that was meant for the last. That is why
even a living driver's close gives nothing back. On a board without a region the same rule holds for the
buffers of a driver whose device the kernel cannot stop (`allowance_outlived`,
[[sub-kernel-allowance]]): they are set aside, up to 64 MiB in sum, and then such drivers are
refused.

**The line on the console** has the program's name and the sum of what it left. It is said when the
program is reaped (`proc_free`), and before the sum of another one takes its place. When the diagnostic ring is full it stays
owed and is said the next time.

## Data structures

`struct devmem`: the region, `low` and `high`; what lies between them is free. `g_unsaid`: a name and the
bytes not yet said. `g_left`: the sum since the start.

## Concurrency

One leaf spin lock over all of it. `devmem_say` looks at the bytes without the lock first, so a
program that left nothing costs one load. The cleaning and zeroing happen after the lock is dropped:
the piece is the caller's by then.

## Invariants enforced

- [[inv-i32]]: the region is its own bound. No account is charged for it, since nobody who pays could
  ever be paid back.
- [[inv-i34]]: a device that has outlived its driver finds its own old buffers and nothing else.
- [[inv-i5]]: two drivers never have one page, by the cursors.

## Error paths

No room, or a board that has none at all: `-T_E_NOMEM` from `SYS_DMA_CREATE`.

## Performance

A piece costs its cleaning and its zeroing through uncacheable memory, once in the life of a machine.

## Prosecution

- A free path that hands any of this back, even the last piece given, breaks the rule that the whole
  file is there for.
- A second mapping of the region with another attribute, in any map.
- A reader of `KObj_DMA.blk[].order` that takes a piece of the region for a block of the buddy.
- What counts as left behind has to be counted where the last reference goes, not where a program ends:
  a mapping can outlive the handle.

## Seams

A bound on what one driver may take of the region: an allowance bounds each buffer, not their sum.
A device that the kernel could stop, with a stop that its hardware confirms, could have its pages
given out again; there is no such device in the table yet, which is why there is no table.

## Caveats

No emulator shows caches, so that the attribute and the cleaning matter is not to be seen before a real
board has a driver.

## Tests

`devmem.small_from_below_frames_from_above` works on a region that is made up, so it runs everywhere, as do
`devmem.a_device_may_outlive_its_driver` and `devmem.its_pages_go_to_nobody_again`.
`devmem.a_buffer_is_given_once` and `devmem.is_not_cached_in_a_program` need a board with a region and
are skipped by name elsewhere; `tools/board-boots.py` has four such boards.

## Provenance

2026-12-28, the bare metal arc (the uConsole), after Astra's list of what the board's first drivers hold.
The design is `docs/BOARD-MEMORY-DESIGN.md` section 20 in its third form; the first two had the pages come
back to the allocator, and a count of free pages instead of a region.

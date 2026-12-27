---
id: sub-kernel-waterhole
type: sub
parent: moc-kernel-ipc-wake
title: "waterhole — a block of memory that is an open file"
code: ["kernel/waterhole.c", "kernel/include/thylacine/waterhole.h", "kernel/test/test_waterhole.c"]
audit: hard
guarded-by: [inv-i7, inv-i32, inv-i12]
validated-by: [spec-burrow, spec-torpor-key, gate-smp]
locks: []
created: 2026-12-22
updated: 2026-12-24
---
## Purpose

Memory that processes share by holding one open file: each maps it and sees the others'
writes. The second piece of Mycelium (ARCH 18.6; `docs/BROWSER-IPC-DESIGN.md` section 5),
beside [[sub-kernel-hypha]]. It backs `SYS_WATERHOLE` (143). The memory, its mapping and
its page tables are [[sub-kernel-burrow]]'s (`BURROW_TYPE_WATERHOLE`); this is the file.

## Contract

- **Size, once.** At creation, up to 128 MiB, or by one `SYS_WSTAT` of the size when it was
  made with 0. The same size again answers 0, another `-T_E_INVAL`. `-T_E_BUSY`: a
  descriptor that is no slot of the caller's table names the file (another process, a waiting
  offer), whose process would then hold memory it was not counted for.
- **All of it exists**, zeroed, from then on. No page leaves before the Burrow does.
- **Mapping**: `SYS_BURROW_MAP_FILE` with `BURROW_MAP_SHARED`, at an address the kernel
  picks, any page range, R or RW. RW needs the handle's write right, any map its read right
  (`-T_E_ACCES`); X is refused before any lookup. The flag and the file go together: either
  without the other is `-T_E_NODEV`.
- **A mapping stays as made.** Protect refuses it, detach takes it whole, a fork is refused
  while it is there. It outlives the handle.
- **Touching cannot fail.** Creating and mapping can: `-T_E_NOMEM`, nothing changed.
- **read and write** at an offset, and seek. The bytes are there (`stored`), so one call
  moves all it was asked for, in steps of 128 KiB (`waterhole.a_long_read_is_whole`). A
  read ends at the size. A write that reaches it is short, then `-T_E_NOSPC`.
- It has no name: no walk, no open, so nothing brings back a right that a handle lost.

## Mechanism

**Counted, allocated, installed.** `sys_waterhole_for_proc` takes room in the held count
first (`handle_held_reserve`, [[sub-kernel-handle]]). Otherwise many threads could each
allocate the limit and only then be refused. The later size takes the same road and ends in
`handle_held_give`, which publishes it under the table lock. The allocation itself holds no lock:
every 256 pages it gives its CPU away if it was asked to, and stops with nothing left when its thread is to die
(`waterhole.making_one_gives_way`).

**The memory goes with the last descriptor** (`fd_close`), as a hypha's queue does: any
other reference to the Spoor is counted nowhere. The file drops its one handle reference
there; a mapping keeps its own, counted by the shared-in limit, and a read or write in
flight has one for its length.

**Every leaf before the call returns** (`burrow_fill`, [[sub-kernel-burrow]]), 256 in a hold of `as->lock`:
`mmu_install_user_run` writes 128 and waits for the other CPUs once ([[sub-kernel-mmu]]). The
mapping is in the space from the first hold on, and the program learns the address when the
last leaf is in. The unmap goes in pieces too ([[sub-kernel-burrow]]), and one that is refused after its first pieces, or whose thread is to
die, leaves the mapping with leaves missing. Then a touch faults, and the fault finds the page
where it is and puts the leaf back. That takes no memory, for the mapping keeps a leaf in each
page table that serves it until the hold that unmaps it (`leaves_go_in`; `long_loops.lent_comes_back`,
`.lent_beside_own`). A failure halfway through the map
unmaps what was built, so its leaves, tables, count and VMA go together. Nothing else clears a
leaf under a live mapping: protect and decommit refuse it, and a fork refuses the space.

## Data structures

`struct waterhole`, the Spoor's `aux`: `size` in bytes, `memory`, `shut`. What a holder pays is the
memory's own to say (`burrow_retainee`), and its claims are recorded there, so a Proc with a
descriptor and a mapping has one claim on its account for both ([[sub-kernel-retention]]). Test builds count those made and freed.

## Concurrency

`w->lock` covers `memory`, `shut` and the one change of `size`; a leaf but for the Burrow's lock
(`burrow_ref`). `Dev.held` reads `memory` without it, for a caller whose slot or offer keeps the
file open: the one change before the last close happens under the only table that names it. The table lock orders before it.

Bytes are copied with no lock. Whoever has the memory mapped may be writing it, and a reader
that must check what it reads copies first (document 8).

## Invariants enforced

[[inv-i7]]: the dual count of the Burrow. [[inv-i32]]: a holder pays for the whole, once
(the held count); a mapper for the whole, for each mapping (`vma_shared_in_pages`), up to 128 MiB
or the space's own page budget (`addrspace_charge_waterhole_map`): a process can make the memory,
map it and close it, so the count of what it holds does not bound what it has mapped. Page
tables are the space's own pages. The pagemap's nodes, one page in 512, are the pool's alone.
[[inv-i12]]: no path maps it X; `.may_back_mapping` and `.may_back_exec` stay unset.

## Tests

`waterhole.*` (19) drive the system calls' cores and read the mappings in the space's own page
tables; `torpor.key_is_the_shared_memory` and `torpor.sleeper_keeps_no_memory` are the futex's.

## Error paths

See the contract. A corrupt magic, or a page missing from the map, extincts.

## Performance

On the Pi (KVM, one boot, 2026-12-26) a map of 32,768 pages (128 MiB) takes 6.0 ms and holds
`as->lock` for 0.08 ms at a time; in one hold it was 6.1 ms. Creation is not measured; it zeroes
every page. Mapping and unmapping cost one leaf write and one broadcast TLB invalidate for each
page. A map waits for the other CPUs once for each 128 pages, an unmap once in each hold, and
once for each table it gives back (`waterhole.map_waits_by_the_run`).

Many small mappings of a waterhole, far from each other, are its dear case: the leaves that stay
until the unmap's hold make that one 18.6 ms for 16,384 of them ([[sub-kernel-vma]]).

## Prosecution

- No path may install, clear or change a leaf of a waterhole mapping but its map, its unmap, and
  the fault that puts back what an unfinished unmap took.
- The shared-in charge is the whole object's, also for a part: charge and all three
  give-backs ask `vma_shared_in_pages`.
- `handle_held_give` must refuse while any descriptor is not a slot of that table.
- A new route from a Spoor to a handle must not widen rights; there is no reopen.
- `devwaterhole_offer_kind` answers 0 for one without a size, so it cannot be offered: its
  maker would pay for nothing. A waiting offer counts as a descriptor ([[sub-kernel-mycelium]]).

## Seams

- `BURROW_MAP_FIXED` does not go with `BURROW_MAP_SHARED`.
- A one-way freeze, and growing (Wayland pools), are left open by the document.
- Both counts are also claims on the account, which refuse nothing yet; the last step of MM-2 retires
  the counts. `burrow_create_waterhole` charges the pool only.

## Caveats

Read-only does not mean unchanging: a holder with the write right can still write.

## Provenance

`docs/BROWSER-IPC-DESIGN.md`, votes of 2026-12-22 (handoff 067, B-4 stage 4):
[[dec-2026-12-22-b4-hypha-waterhole]].

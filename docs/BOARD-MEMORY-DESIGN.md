# What a board has: the device tree read right, and one map of its memory

2026-12-28, Leda; reviewer Astra. Begun as a draft on main 71324a138; built since, and the sections from 12 on
say how. This is part B1/B2 of the uConsole review (Astra, `docs/uconsole-cm4-review/`), and what
B3 to B5 stand on. The operator approved the text of ARCHITECTURE.md that it changes on 2026-12-28 (vote 39).

## 1. What is wrong today

Everything below was read in the code at 71324a138; the first two were also run on the host by Astra.

| Where | What it assumes | On a BCM2711 |
|---|---|---|
| `lib/dtb.c` `dtb_get_memory` | one tuple of 2+2 cells | two banks of 2+1 cells: finds one absurd size or nothing |
| `dtb_get_compat_reg_n`, `dtb_for_each_compat_reg` | 2+2 cells, no bus translation, disabled nodes count | wrong GIC address, no UART, no RNG |
| `mm/phys.c` `phys_init` | one bank; the frame array lies right behind the kernel; reservations never overlap; only kernel, tree and initrd are reserved | hole and firmware's own memory go to the allocator |
| `mm/phys.c` RAM cap | relative to the bank's start | the direct map is absolute |
| `arch/arm64/mmu.c` direct map | GiB 1 to 8 as whole blocks, GiB 0 left out | bank 0 unreachable; peripherals at `0xfc000000` mapped as Normal memory |
| `arch/arm64/mmu.c` identity map | all of the low 4 GiB Normal cacheable, a Device block at `0x09000000` | the CPU may read ahead into peripherals; a Device block over real RAM |
| `uart.c`, `rtc.c` | PL011 at `0x09000000`, PL031 at `0x09010000` when the tree does not say | both addresses are RAM of bank 0 |
| `kernel/mmio_handle.c` | the first node of a kind, its first one or two registers | GIC-400 has four frames; GICH and GICV could be claimed by a driver (I-5) |
| `start.S`, `kernel.ld` | loaded at `0x40080000` | loaded where `config.txt` says |

The first fixture is the operator's own unit and, with the same tuples, a Raspberry Pi 400:

```
/ #address-cells 2, #size-cells 1      soc 1/1, ranges 7e000000 -> 0_fe000000 + 01800000
memory@0 reg  0_00000000 3b400000      7c000000 -> 0_fc000000 + 02000000
              0_40000000 bc000000      40000000 -> 0_ff800000 + 00800000
cpu-release-addr d8 e0 e8 f0           memreserve: the first 4 KiB
reserved-memory: two no-map children on two adjacent pages in the hole; a dynamic reusable 512 MiB request
```

## 2. What must hold

- **R1.** A page that the allocator gives out lies in one bank, in no reservation, is not page 0, and
  the direct map reaches it.
- **R2.** The direct map covers the banks less the `no-map` regions, page for page, and nothing else.
  No address that is not RAM is ever mapped as Normal memory, for the CPU may read ahead in it.
- **R3.** No hardware claim (`SYS_MMIO_CREATE`, a PCI window) overlaps a bank or a reservation.
- **R4.** Before the direct map stands, the CPU can reach the kernel's window, the tree and the
  console, and nothing else.
- **R5.** No address of a board is written in the kernel. What the tree does not name is not there.
  (I-15 without its two exceptions.)
- **R6.** A tree that contradicts itself stops the boot with a line, before a page is given out. One
  that only has things we do not know goes on.

R1 to R3 are properties of one data structure, and that is the design: **one map of memory, built
once from the tree, that the allocator, both page maps and the hardware claims all ask.** Today each
of the four has its own idea of where RAM is.

## 3. The reader (`lib/dtb.c`)

One function translates, for everybody:

```c
enum dtb_reg { DTB_REG_OK, DTB_REG_NONE, DTB_REG_BAD };
enum dtb_reg dtb_node_reg(u32 node, u32 idx, u64 *pa, u64 *size);
```

It takes the widths from the parent (2 and 1 when they are not given, as the specification says),
picks tuple `idx`, and carries the address up through every parent's `ranges`. It is
`node_reg_translated`, which the MSI code has, with an index and three answers.

- An empty `ranges` is identity. A missing one means that the CPU cannot reach the bus: `BAD`.
- A length that is no multiple of the tuple, an overflow, two ranges that both contain the address, a
  tuple that leaves its range: `BAD`. A width other than 1 or 2 is `NONE` for this call (PCI's 3 cells
  and the 0 of a CPU or I2C bus are no CPU addresses).
- `dtb_get_compat_reg_n` and `dtb_for_each_compat_reg` become callers of it. **They skip a node that
  is disabled, or whose parent is:** `serial@7e201400` and its three siblings are PL011s that nobody
  may touch. One caller wants the disabled ones as well, section 7.
- The header is checked once: `totalsize` at most 2 MiB (the boot protocol's bound), both blocks
  inside it, every string ended inside its block. A property whose name or data leaves the block ends
  the walk.
- It has to run with the MMU off, on Device memory: word loads aligned to four, bytes for strings, as
  now.

`/hw` shows a program the raw cells, and `libdriver` decodes them with fixed widths in turn. Two
translators are two truths. **Question to Astra (section 8).**

## 4. The map (`mm/rammap.c`, new, no hardware in it)

```c
struct ram_range { paddr_t start, end; };              // whole pages, half open
struct ram_map {
    struct ram_range bank[RAM_BANKS_MAX];     u32 nbanks;    // sorted, disjoint, not touching
    struct ram_range held[RAM_HELD_MAX];      u32 nheld;     // sorted, disjoint: never given out
    struct ram_range nomap[RAM_NOMAP_MAX];    u32 nnomap;    // the part of `held` nobody may map
};
```

- **Banks**: every enabled node with `device_type = "memory"`, every tuple. Rounded inwards. Empty
  tuples are left out (the vendor's source has one for firmware to fill). Banks that touch or overlap
  become one: a union cannot give a page out twice.
- **Held**: rounded outwards, a union again, for firmware names the same page more than once (the
  header's reserve table has page 0, and the four release words lie in it):
  the header's table; each child of `/reserved-memory` with a `reg`; page 0, which is also the
  kernel's NULL; the page of each `cpu-release-addr`; the kernel's image and the firmware's rest of
  its 2 MiB; the tree; the initrd; the early pages of section 5.
- **A child of `/reserved-memory` without a `reg` is a request, not a place.** It asks an operating
  system to find room for a Linux driver. Nothing lies there when we start, so it holds nothing. It is
  named in the log.
- **`reusable` counts as held.** We have no driver that would hand it back.
- **What may not overlap**: the kernel's image with the tree, the initrd or any firmware reservation;
  the tree with the initrd. Each means that somebody was loaded over somebody: the boot stops. A
  reservation outside every bank is fine (the two NVRAM children lie in the hole).
- Too many banks or reservations: the boot stops and says which. Never a truncated map.

Questions it answers: is this page RAM, does this range touch a bank or a hold (R3), the next free run
of at least n pages below a bound, and an iterator over free runs and over mapped runs.

The file takes a list of ranges and knows nothing of trees, so a host program can drive it against a
bitmap of pages with random banks and holds, millions of them, and planted faults.

## 5. The allocator (`mm/phys.c`, `mm/buddy.c`)

- One zone from the lowest to the highest page of all banks, with one frame array, as now. The pages of
  a hole have frames that stay `PG_RESERVED`: no block grows over them, because a buddy that is
  reserved is not free. On the CM4 that is 47.3 MiB of frames, 0.9 of them for the 76 MiB hole.
- **The array is placed by asking the map**, not put behind the kernel: the lowest free run that holds
  it. Firmware may have put the initrd right behind the kernel (`followkernel`).
- The bound becomes absolute: what the direct map can reach, and at most 8 GiB of RAM in all (the
  kernel stack range is sized by it, `thread.c:216`). RAM past it is left out and named, as now.
- **The array has a bound of its own**, whatever the sum of the RAM: the span from the first bank to the
  last is at most 16 GiB (192 MiB of frames). A bank that would make it longer is left out and named.
  Two small banks far apart must not cost more frames than they have pages.
  Sizes for the boot package: 48 bytes a frame; on the CM4 1,032,192 frames, 49,545,216 bytes. Keep
  64 MiB in one free run for frames and tables together.
- `phys_total_pages` counts pages of banks and not the span, or the reserve in `capacity_init` would
  count the hole. `phys_pa_is_ram` and `phys_range_touches_ram` ask the map; the second also sees the
  holds, for the two NVRAM pages are no device either.
- `mem:` in the banner keeps its form with the sum and the first base, so QEMU's line does not change
  by a letter. A board with more than one bank gets one line more for each.

## 6. The two page maps (`arch/arm64/mmu.c`)

**First, with the MMU off: only what is needed to go on** (R4), **page by page**. Identity for the
kernel's image, exactly the pages of the tree (read only), and exactly the pages of the
console's registers as Device memory, when the tree names a console. Every other entry stays empty. No
2 MiB block, for a block can reach past a bank's end, into a `no-map` page or over another
attribute's page (Astra's review): the tree at a bank's edge, the tree in a block of the image, a UART
whose neighbours are other devices. For the same reason the identity of the kernel covers the image's own
extent, BSS included, and not its whole 8 MiB window (Astra, 887). Three page tables are enough (the tree is at most 2 MiB long, so it
lies in two blocks at most).
This needs no map of memory, but it does need a **contract**, checked in two steps. Before the MMU is
on: the tree's header is sound, its pages and the console's do not meet the image's or each other. When
the map of memory stands: the tree's pages lie in a bank and in no `no-map` region, the console's in no
bank and no hold. A failure of either stops the boot (R6).

**Then, with the MMU on, the direct map from the map of memory** (R2), before `phys_init` needs it:
1 GiB blocks where the whole GiB is RAM, 2 MiB blocks below that, pages at an edge that falls inside
a block. Both banks of the CM4 end on 2 MiB. The kernel's window keeps its page tables, so W^X and the
guard pages hold under this alias too.

- **The tables come from the map** (the lowest free run, held from then on), not from the image: the
  kernel with the suite has 184 KiB left in its window. They are written through one spare page of the
  `vmalloc` range, mapped, filled, unmapped, before they are linked. No table is reachable before it is
  whole, so no break-before-make is owed.
- QEMU's guests get what they have now, less the addresses past their RAM.

**Three things that a virtual machine forgives and a board does not:**

1. **The caches.** The first tables, the BSS and the relocated pointers are written with the MMU off,
   so past the cache. The boot protocol lets clean lines of the image's range be in it. They would be
   read as soon as the caches are on. So: `dc ivac` over the image and its BSS before `SCTLR.M`. That
   may also be what the note in `dtb_init` describes ("direct-map reads at this point empirically
   fail"); to be looked at, not assumed.
2. **The load address.** The high map works only when the load address and the link address agree below
   2 MiB: `load & 0x1fffff == 0x80000`. Checked at run time, with a halt that a debugger can name.
   The window may lie in any GiB below 4, and may not cross into the next; today the linker asserts that
   for `0x40080000` alone. **For the boot package: `kernel_address=0x80000`** (or `0x280000`), for the
   firmware's default for 64-bit kernels is not that on every version.
3. **EL2's leftovers.** Firmware enters at EL2 and our guests start at EL1, so `.Lat_el2` is code that
   has not run (its own comment says so).
   It leaves `CPTR_EL2` (would trap the kernel's FP state), `MDCR_EL2`, `HSTR_EL2`, and
   `VPIDR_EL2`/`VMPIDR_EL2` (what `MIDR_EL1` and `MPIDR_EL1` answer from then on) at values that the
   architecture does not define. All of them are set. **QEMU can run this path today**:
   `-M virt,virtualization=on` starts the guest at EL2.

## 7. The addresses that are written down

- **Console**: `/chosen/stdout-path`, by path or alias, up to the colon; else the first enabled PL011.
  Its base is empty until then and output goes to a small ring in the BSS, which is printed when a
  console comes up and can be read from memory when none does. `kaslr_init` asks right after it has
  read the header, so every fault test after that point keeps its line. A fault inside the header's
  own check has none, on QEMU neither.
  The alias on the uConsole names the auxiliary UART. Its driver is the next piece (B3), with this
  lookup as its ground. Until then such a board has the ring and no console, and must boot with that.
- **Clock**: no `arm,pl031`, no clock. `rtc.c` keeps no address.
- **What the kernel keeps for itself (R3, I-5)**: all registers of all nodes of the kinds it drives,
  disabled ones too. That closes GICH and GICV on a GIC-400. Our guests have only the first two frames
  (QEMU 11.1's tree, `gic-version=2`); with `virtualization=on` it has all four, so the test for this
  runs there. QEMU's tree also names its console (`stdout-path`) and its clock (`arm,pl031`), so
  nothing changes for it when the written addresses go.

## 8. Questions to Astra

**Answered 2026-12-27 (#bare-metal 881).** (1) Yes to one translator in the kernel; raw `reg` stays, and
Warden walks the parents for clocks, power, interrupts and DMA. The new file is a step of its own, for
review as an interface: its name may not collide with a property or a child; a Qid domain of its own;
offsets and lengths of read, stat and readdir defined; no partial answer and no fall back to raw cells
when a bus cannot be translated; a node under a disabled parent has none; tuple order kept. Showing a
range grants nothing. (2) Yes: `kernel_address=0x80000`, tree and cpio at 16 MiB or above. (3) No. And
the seeds under `/chosen` may not be readable through `/hw`: that is open on main, and cured there first.

The questions as they were asked:

1. **`/hw` and the second translator.** I would add one file to each node that has registers, `regs`:
   a line for each tuple, `ADDRESS SIZE` in hex, as the kernel translated them. `libdriver` reads that
   and drops its own arithmetic. Raw `reg` stays. Is that what your board profile wants, or do you need
   the walk over parents in user space anyway (for `dma-ranges`, clocks, pins)?
2. Is `kernel_address=0x80000` acceptable for the package, with the tree and the cpio placed above
   16 MiB?
3. Does anything of yours need a page from inside a firmware reservation?

## 9. What the operator decided, before main (votes 39 and 40, 2026-12-28)

- ARCHITECTURE.md 5.2 (what the kernel needs of a loader), 6.2 and 6.3 (direct map and frames from the
  tree's banks), 22.2, and I-15 without its two exceptions. CLAUDE.md's row of I-15 with it.
- The first board: VISION 4.3, ARCHITECTURE 4.4 and 22.4, ROADMAP 12.1 and PORTABILITY 7 say Pi 400 or
  Pi 5; the operator has chosen the uConsole CM4. One text for all of them, a commit of its own.
- The memory for devices (section 20), and that a line is what the tree says.
- The words of the stop when no source gave entropy, which `tools/test-fault.sh` matches.

## 10. Order of work, each a commit that stands by itself

| | What | Shown by |
|---|---|---|
| M0 | Fixtures and the host program over the real `lib/dtb.c` | the CM4 cases are red on main, QEMU's are green |
| M1 | The reader | CM4, Pi 400, QEMU `virt` with GICv2 and v3; malformed trees; planted faults |
| M2 | `mm/rammap.c` | random banks and holds against a bitmap; planted faults |
| M3 | Allocator on the map | kernel suite, odd sizes of guest memory, a fake hole on `virt` |
| M4 | Both page maps, caches, load address, EL2 | suite with GICv2 and v3; `virtualization=on`; a walk of the finished tables against the map (R2) |
| M5 | No written addresses, holds of the GIC | fault tests, a tree without a console |
| M6 | Rehearsal on QEMU's `raspi4b` with a CM4-like tree | a boot as far as that machine goes; what is missing is named |

An adversarial audit follows M5 (`lib/dtb.c`, `mm/phys.c`, `mmu.c` and `start.S` are all trigger
surfaces) and another whatever its cures touch. Main gets nothing before the suite is whole on `virt`.

**Fixtures**: `tools/host-tests/dtb/*.dts`, written by hand from the scans, no identifiers and no seeds,
compiled by `dtc` at test time. Host program `tools/test-board-tree.py`. Astra's `probe.c` is its model.

**What this cannot show**: how the real firmware places things, caches that are really stale, and
whether the ring can be read on the unit. That is the station after this one.

## 11. Conditions from the review (Astra, #bare-metal 883), before M4 is trusted

To be worked into sections 3, 4 and 6 with M1 and M4; each needs a test or a stated precondition.

1. **The tree against the image, before the BSS is cleared.** `start.S` clears the BSS before any C has
   looked at `x0`. A tree that lies in the BSS is gone by the time section 6's contract would notice. So the
   entry code compares the tree's header and declared length with the image's whole extent first, and
   stops there. The cpio is checked against the same extent, BSS included, before a page is given out.
2. **A stop has to say why.** An unsound header has no console to say it on. That stop leaves a code
   where a debugger or the next boot can find it, and differs from the stops of R6, which have a line.
3. The initrd or the tree touching a `no-map` page is a contradiction (R6). The header's reserve table
   naming the tree itself is not. That table is checked for its end entry, its bounds and intervals that
   wrap when rounded.
4. **Cache maintenance**: `dc ivac` only, never clean-and-invalidate, for a stale line written back would
   overwrite what was just written past the cache. Only whole lines that the image owns; the stride from
   `CTR_EL0`; after the last uncached store and complete before translation is on; no store by C, the
   stack's included, in between. The loader owes us an image cleaned to the point of coherency and no
   stale instruction lines. The entry of the other CPUs is looked at by itself: they never discard lines
   that the running CPU may hold.
5. **The spare page through which tables are written** is remapped for each table, so each remap owes
   break-before-make and a TLB invalidate, although each table is new.
6. **The EL2 test** reads out the level, `MIDR`, `MPIDR`, the timer and the FP state, with GICv2 and with
   GICv3 (`ICC_SRE_EL2` there), and touches no EL2 register whose feature is absent.
7. The firmware's default load address for 64-bit kernels is `0x200000` (Raspberry Pi's documentation of
   `kernel_address`), which our high map cannot take: the package says `0x80000`, and the kernel checks
   its own PC.
8. The fixture has the newer name `emmc2-bus@fe000000`, the identity DMA window of the SD controller and
   both `no-map` records.
9. **The console is checked against the banks and the holds before its first register access** (Astra,
   885), not only when the map stands: an address that the tree names wrongly is RAM that we would write
   into. Until that check can be made the ring takes the output.
10. **A bank that is left out (span, sum or count) is still RAM**: R3 refuses it to a hardware claim as it
    does the others. So the map keeps it, marked, and section 4's rule "too many banks stops the boot"
    stays.
11. **The console's first mapping is one register tuple of the tree**, checked, rounded to its pages, inside
    the one page table that is there for it. A tuple that crosses into the next table, is empty or is longer
    than that is refused, and such a board starts with the ring (Astra, 887).
12. The low bank's end follows the firmware's `gpu_mem` (76 MiB when nothing is said), so it is a fact of
    the card's `config.txt` and not of the board. The kernel reads it from the tree at every boot; the check
    of the boot package has to state it.
13. A firmware may have cut something out of its tree and left `FDT_NOP`s. The reader's offsets are taken
    from the token, not from where the search began (cured on main with the seeds, 2026-12-28).
14. **Of windows that lie over one another the first that touches a tuple decides**, and `BAD` when it holds only a
    part. (Until 2026-12-28 two of them were `BAD` as such, Astra, 894. The tree that firmware hands to a Raspberry
    Pi 400 has them, and nothing on that bus had an address.) The root lies at
    offset 0; the header's table ends before another block begins (Astra, 894). Every `/reserved-memory`
    counts, not the first alone. Done in M1.
15. `lib/dtb.c` is built with `-mstrict-align`: it runs with the MMU off, and clang joined the loads of two
    cells. M4 asks the same of the other C that runs there (`kaslr.c`, `mmu.c`).

16. **What keeps us away from memory is void only when the tree says so plainly** (Astra, 900). A child of
    `/reserved-memory` counts unless a `status` on its way says "disabled", once; "reserved", "fail", an unknown
    word or two of them hold it. RAM whose node is not on is somebody else's (the secure world's): held, never
    mapped. A page that a bank fills only in part is not given out, and is refused to a hardware claim all the same.
17. **The word that starts a CPU lies on nothing that was loaded**, to the byte, although firmware may name the tree
    and the cpio in its own table (Astra, 900). Whether it lies on a `no-map` page is asked where the word is
    written (the start of the other CPUs, after M4): the direct map does not reach it there, so it needs a mapping
    of its own.
18. The pair that names the initial file system is one or two cells each, both in one `/chosen` and once. Anything
    else stops the boot: half a pair read as "no file system" starts a machine without its programs.

## 12. M2 as decided before it was written (2026-12-28; written the same day, `mm/rammap.c`)

- `mm/rammap.{h,c}`: one type of list, `struct ram_list { u32 n; struct ram_range r[RAM_RANGES_MAX]; }` with 32
  places, sorted, disjoint, not touching; `struct ram_map { struct ram_list banks, held, nomap; paddr_t top; }`.
  One insertion makes the union; it answers false when the list is full or the range wraps, and changes nothing
  then. Banks are rounded inwards tuple by tuple, holds outwards.
- **One number says how much of the RAM we use**: everything below `top`. The reach of the direct map (absolute),
  the span of 16 GiB from the first bank and the sum of 8 GiB each lower it (`ram_limit`). RAM above stays in
  `banks`, so that R3 refuses it to a hardware claim (condition 10).
- One function finds the next run of banks below `top` less a list: with `held` it gives what is free, with
  `nomap` what the direct map covers. The record that is handed back is the cursor, as in `dtb_next_reserved`.
  On it stand the lowest free run of a size and an alignment below a bound, the counts, and "is this page mapped".
- "Does this range touch a bank or a hold" and "does this range lie in one bank below `top`" are the two other
  questions.
- The file knows no tree. The step that fills it (in `mm/phys.c` or beside it, M3) adds firmware's reservations
  first, then asks whether the image meets one, the tree or the initrd, then adds our own. The page of every
  `cpu-release-addr` is held, of disabled CPUs too: they wait there. That needs one more question of the reader.
- Host test `tools/test-ram-map.py` with `tools/host-tests/ram-map.c`: random tuples in quarters of a page over
  some 96 pages, at a base of 0, 1 GiB and near the top, against one flag per page that is worked out from the
  tuples alone; helpers in `tools/hostc.py`.

**M3, as built (2026-12-28).** `mm/ramtree.c` fills the map (`ram_from_tree`), `phys_discover` calls it before the
banner's `mem:` line, `phys_init` places the frames and feeds the buddy from the free runs. The claims of hardware
ask `phys_range_touches_ram`, which knows holds and unused RAM now. The direct map is still the old one: a first
bank below 1 GiB stops the boot (`DIRECTMAP_START` in `mm/phys.c`, to go with M4), and `test_directmap` sweeps from
the first to the last page without asking for holes. (All three went with M4: the stop, the sweep, and
`ram_place_frames` against the flags.)

**M4, first half, as built (2026-12-28).** `arch/arm64/directmap.c` works out the direct map's tables from the map of
memory and `mmu_map_ram` (`mmu.c`) writes them, called by `phys_init` before the frames are laid out.
`DIRECTMAP_START` is gone. The image's own mapping ends at `_kernel_end`. Host test `tools/test-direct-map.py`.

## 13. M4, second half: the first map and the entry, as planned (2026-12-28, after Astra's 904 to 906)

1. **The inventory comes before the MMU.** `kaslr_init` reads the tree's header there already; `ram_from_tree` needs
   no allocation and no register, so it can run right behind it. Then everything that has to be checked is checked
   before the first table is written: the tree against the image, the console against banks and holds (condition 9),
   and a stop has a console to say why. `rammap.c`, `ramtree.c`, `kaslr.c` and `mmu.c`'s part of it are then built
   with `-mstrict-align` too (condition 15), and each object is looked at for library calls. `phys_discover` prints and
   places nothing before that; the banner's lines stay where they are.
2. **The first map has the image and the tree, and no console.** The console's checked pages go into the vmalloc
   range, written with the other tables before the MMU is on; `uart.c`'s base changes from the physical to the high
   address in `mmu_enable`, before the sweep of point 8, for that store goes past the cache like the others
   (Astra, 909); nothing prints from there to the MMU. So there is never a low Device mapping, and section 6's
   line about the console in the identity map is void.
3. **The image's L3 tables are shared with the high mapping.** A tree that lies in one of the image's 2 MiB blocks
   gets a copy of that table for the identity alone; its pages must not appear in the high alias.
4. The tree is at most 2 MiB long and starts anywhere: it can lie in two 2 MiB blocks and in two GiB. Upper tables are
   taken from a small pool by need, not one for each of the low 4 GiB.
5. Every output starts in the ring, `extinction` included; there is no address to begin with. The console is the one
   that `stdout-path` names, an alias resolved. When that node is off, or is of a kind we have no driver for, the
   output stays in the ring: never another UART. Without a `stdout-path`, the first enabled PL011.
6. **A driver touches no register past the tuple** (`PL011_ICR` at 0x44 needs 0x48 bytes), and the pages around the tuple
   have no RAM and no hold in them. The offset in the page is kept (0x40 for the uConsole's AUX UART).
7. The seeds' wipe writes the firmware's blob through the direct map, never through the identity, which is read only.
8. **From the last store past the cache to the MMU there is one piece of assembly without a stack**: `dsb sy`, `dc ivac`
   over the whole lines of [`_kernel_start`, `_kernel_end`) with `CTR_EL0`'s stride, `dsb sy`, then what
   `mmu_program_this_cpu` does today. The boot CPU alone; the others never sweep (#214). Looked at in the disassembly
   of both kernels. A dirty line of somebody else in that range is the loader's fault, by the boot protocol.
9. The scratch pages are Normal, writable, never executable, invalid when not in use, and belong to nobody else:
   `mmu_map_ram` leaves both empty. `directmap.scratch_page_changes_hands`: three frames written through one of them
   one after the other each have their own contents, and it leads nowhere afterwards.
10. Tests by name: a tiny tuple on a good page; a tuple that ends at its page's end, and one byte more; an alias that
    leads to a disabled node; a tuple on a page that a bank fills in part; a tree just below 1 GiB that is 2 MiB long.
11. **What it costs is measured, not guessed** (Astra, 909): `CNTVCT_EL0` with an `isb` at each boundary, for the check
    of the tree, the inventory, the console and the tables, kept as raw numbers and printed later. Accesses are
    Device-nGnRnE there, and no emulator says what that takes on an A72.
12. The loader's side: the tree is published to memory whole, 8-byte aligned, at a CPU physical address; base and length
    are bounded before a field is followed. On an A72 each core comes with `CPUECTLR_EL1.SMPEN` set, which its manual
    wants before any maintenance of caches or TLB; the Raspberry Pi's stub sets it at EL3 (Astra, 914). We do not write
    it: the register is the implementation's own, and means something else, or nothing, on another CPU.

**As built (2026-12-28).** `arch/arm64/early.c` does the C part, `firstmap.c` the low map, `console_tree.c` the lookup of
the console, `start.S` the checks before the first line of C, the drop from EL2 and the sweep. What came out otherwise
than planned, or was found on the way:

- The load address is asked for before the exception level, and the tree against the image before the BSS is cleared.
  Both leave a number in `_boot_stop`, for no console can be known then.
- A refused board says why on its console only when all banks and all that firmware keeps were on the map by then
  (`ram_fault.known`). What was loaded is held first, so a console that a tree puts over the image is refused too.
- Output without a console is `struct uart_kept` (`uart.h`): a mark, the size, the count of bytes, 16 KiB. It was used only
  while there was no console, and printed when one is found; section 17 has why it is written always. Astra's reader is `tools/read-thylog.py`; a change of the
  layout or of the `early:` line's form changes the mark.
- The drop from EL2 gives a value to every EL2 register that has a say at EL1, and asks the ID registers first for those
  of an optional feature. QEMU's own EL2 (`THYLACINE_EL2=1`) enters there with four CPUs, on `max` and on `cortex-a72`.
- `tools/board-boots.py` boots 19 boards that QEMU's own is not, each with a changed tree and its own `x0` and `pc`.
- Times on an emulator, which say nothing of a board: 5 to 13 ms before the MMU, most of it the map of memory.

## 14. M5, the addresses that were written down, as built (2026-12-28)

- **The console's interrupt** and the clock's are asked of the node that their registers are from (`dtb_node_spi`), and
  the line must go to the controller that `gic_init` took. Astra's 922 and 923 made it strict: `interrupts-extended`
  refuses, so does a length that is no whole number of entries, flags that are not 1 or 4 as a whole word, a fourth cell
  on anything but a GICv3, and one there that is not 0. A console without a line prints and does not receive.
- **The clock** has no address of its own any more, and its alarm is set only while its line is handled by the kernel.
- **All frames of all nodes** of the kinds that the kernel drives are held, those that are off as well. On a GICv2 with
  virtualization that adds GICH and GICV.
- `tools/board-boots.py` has 26 boards: two consoles without a line, one line for two devices, a clock missing, over
  memory, or with a second one that has the line, and the uConsole's shape: `serial0` leads to an AUX UART and a PL011
  is on beside it, which stays silent.
- **The virtual timer's interrupt** is the third entry of the tree's timer node (`dtb_timer_ppi`), no longer 27.
- **The interrupt controller's frames** (Astra, 930): one that the tree does not place stops the boot, whoever would use
  it; the two in use have to be as long as they are used and to begin where the architecture says. Six more boards.
- The kernel's tests of claims ask the tree. Those of PCI and of the slots of virtio still expect QEMU's machine.

## 15. M6, the rehearsal on QEMU's Raspberry Pi 4 (begun 2026-12-28)

- `tools/board-boots.py --only pi4 pi4_as_the_uconsole` (QEMU 9 or later): the uConsole's own tree, its second bank cut
  to QEMU's 2 GiB, no file system, random seeds. First run (GitHub 52210161137): from EL2 to EL1, both banks, GIC-400,
  PL011, timer; the case whose `serial0` is the AUX UART says all of it in memory and nothing on a wire.
- **It ends where the board will end as well**: no strong random bytes. An A72 has no RNDR, and the firmware's seed
  does not count. The CM4's generator (`brcm,bcm2711-rng200`, 0x28 bytes) has a driver since: `arch/arm64/rng200.c`.
  Registers, from Linux, OpenBSD, U-Boot and the vendor's kernel: control at 0 (13 enable bits, a divider at 13), resets at 4 and 8,
  bits counted at 0xc and their threshold at 0x10, status at 0x18 (31 and 5 are failures), a word at 0x20, the count of
  words at 0x24 (low 8 bits). The vendor's start, only when the 13 bits are 0: threshold 0x40000, then `0x3 << 13 |
  0x1fff`; read once more than 16 bits are counted. NetBSD enables with bit 1, so set all 13 as the vendor does.
- QEMU has a model of it from 11.2.0 on; it gives bytes only once the threshold is set, and has the failure bit at 30
  where the drivers have 31. So the failures are tested against a made-up device (`tools/test-rng200.py`). With 11.2.0
  both consoles take their seed from it and go on to the missing first program; with an older QEMU the boards are booted
  without the node (`--no-generator`) and have to stop.
- **What the driver does not trust** (Astra, 940 to 948): that the generator is off at the handoff, or that it runs; that
  its count of bits says anything about readiness; that 262 ms are enough; that a pull which began well ends well. And a
  generator that warms up is not started again by whoever is in a hurry: with reseeds less than 262 ms apart it would
  never give a word. Since the review (section 19) also that a word is new: one that was there before, in the pull or as
  one of eight kept of earlier ones, refuses the pull.

## 16. The CPUs that wait in a spin table, as built (2026-12-28)

- armstub8 and QEMU's stub keep CPUs 1 to 3 in a loop that reads a word each, at 0xe0, 0xe8 and 0xf0, with the MMU and the
  caches off, at EL2, `CPUECTLR_EL1.SMPEN` set by the stub. `smp_init` writes the entry's address into the word, cleans the
  line to memory and sends the event. The words share one line, and behind 0xf8 lies what the stub keeps for itself: the
  line is written back as it was read.
- **All or nobody** (Astra, 935 and 954). The whole plan is asked first: numbers 0 to N-1, this CPU is 0, a known way for
  each, each word in our RAM, zero, and waited for by one CPU alone in the whole tree. What does not hold stops the boot
  with the CPU and the reason. The fallback to one CPU is gone: nothing ever tested it.
- First run (GitHub 52213708188, QEMU 11.2.0): 4/4 CPUs on both Raspberry Pi cases, and the kernel's suite to its end.
- **Not shown by any emulator**: the clean to memory, for none has caches. Astra compared the four instructions with
  Linux's and found nothing missing (953).
- Boards: `cpus_turned_round`, `a_cpu_is_off`, `a_cpu_out_of_line`, `a_cpu_of_another_kind`, `a_cpu_waits_nowhere`,
  `a_cpu_let_go_before`, `two_for_one_word`, `no_cpu_is_on`, `a_cpu_does_not_come`.

## 17. The AUX UART (2026-12-28, after Astra's 966 and 967)

The uConsole's firmware names `serial0`, and in a stock tree that is the BCM2711's mini UART, "AUX UART". The first card
of ours will name the PL011 instead (`dtoverlay=disable-bt`; Astra), because of the third point below. This driver is there
so that a card with a stock tree is not silent.

What it is, from FreeBSD's and Linux's drivers (facts, no code) and the BCM2711 manual:

- Registers of one word each from the node's first: data +0, IER +4, LCR +0xc, LSR +0x14, CNTL +0x20. IER: receive is
  bit 0, transmit bit 1, and bits 2 and 3 have to be set for either to interrupt (the manual has the first two the wrong way
  round and calls the others "don't care"). LSR: bit 0 a byte waits, bit 5 there is room for one, bit 6 all is sent. Both
  FIFOs hold 8. Both interrupts are levels, so nothing has to be cleared. LCR bit 7 turns data and IER into the speed.
- **It can be off, and then its registers are not there.** The switch is bit 0 of the word at +4 of another node,
  `brcm,bcm2835-aux`, to which the UART's `clocks = <&aux 0>` leads. It is read before any register of the UART; off means
  that firmware set no speed either, so we do not turn it on but keep what is printed in memory, with that as the reason.
  CNTL bit 1 off (no transmitter) is the same.
- **It knows no break**, no framing error, and no parity. Our secure attention key on a serial line is a break. So nobody
  can ask for the trusted prompt from this wire, and the kernel says so in the banner. A break is not made up from a NUL
  or an overrun: a NUL is a character that people send.
- Its speed follows the core's clock, which firmware holds still when it is told `enable_uart=1`. Speed and format stay as
  firmware left them, as for the PL011.

What the kernel does:

- `console_from_tree` takes a second kind. The same questions as for the PL011, and the switch's node: named by a
  phandle, on, of that kind, asked for its clock 0, its registers in the UART's own page. Anything else: no console.
- `uart.c` keeps one path for both. What differs is small and stands in one place each: is there room, is all sent, take a
  byte, which interrupts are on, which are pending.
- The page is the kernel's (`kobj_mmio_reserve_kernel_ranges`), with the switch and the two SPI ports in it.

How it is tested: QEMU's `raspi4b` has a model of it (the case `pi4_as_the_uconsole`, which speaks on that wire from now
on); it is always ready to send and always on, so what a slow wire and a dead port do is asked of the driver on the host,
with a port of our own that has 8 places and all the bits above.

**As built (2026-12-28).** As planned, and three things that came out of reading what a first card would do:

- **The record in memory is written always**, not only without a console. A PL011 that works and whose pins are not on
  the header takes every character: the board would be silent and its record empty. It has what programs print too, so
  it is as private as the screen. The boards of `tools/board-boots.py` compare it with the wire.
- **A PL011 that firmware left off is switched on when it is taken.** That came with the receiver before, long after the
  first lines.
- **The waits for a wire that does not move share one bound while there is no clock.** Each character had 2^24 looks of its
  own before `timer_init`; at some 100 ns for each look that is seconds.

What is not known: whether the firmware leaves the PL011's speed set when `disable-bt` gives it to the header. If it does
not, the speed is ours to set, and its clock is the mailbox's to say. The boot prints what it found before its first
write: `uart: as firmware left it: PL011 control ..., line ..., divisor 26 and 3/64`, or `AUX UART control ...`.

**What carries the wire is held by nobody (47-F9).** The kernel holds the registers of both UARTs. It does not hold the
GPIO block (0xfe200000), which decides whether the wire reaches the header, nor the clock manager (0xfe101000) and the
mailbox, which decide how fast it runs. A driver with a grant for one of them can take the console away. With the GPIO
block it can do more: pull GPIO15 low while nothing drives it, and RXD stays low for longer than a character. The PL011
reports that as a break, which is the secure attention key of a serial console (I-27), so a program could press it. No
such driver exists, and it would need `CAP_HW_CREATE` and an allowance. The first one that comes must not get the whole
block: the kernel keeps the registers of the console's pins, their pull and their clock, and hands out the others by a
call. Astra asks here before any of the three is granted (Yap 1007).

## 18. The end of the machine without PSCI (2026-12-28)

`/ctl/power` had PSCI's two calls. The uConsole's board has no PSCI, so `off` and `reboot` answered that the firmware
refused. The way is the watchdog of the power block (`watchdog@7e100000`, `brcm,bcm2835-pm-wdt`), by the vendor's
Linux, U-Boot and QEMU 11.2, which agree (facts, no code):

- `RSTC` +0x1c, `RSTS` +0x20, `WDOG` +0x24. A write needs 0x5a in its top byte. `RSTC` bits 5:4 say what happens as the counter
  runs out; 2 is a reset of everything. The counter runs at 65536 a second.
- `RSTS` bits 0, 2, 4, 6, 8, 10 are the partition that firmware starts from. All six, 63, is "halt": it stays there.
- The bits beside them say why the last start came, and stay.

`arch/arm64/bcm2835_pm.c` does that and nothing else: no watchdog of ours, and none of firmware's is stopped
(`kernel_watchdog_timeout` in `config.txt` would start one; the first card's config has no such line, and Astra's checker
refuses it). A halted board is not off: the uConsole's power controller has to cut the rails (Astra).

How it is tested: a block of our own on the host, and QEMU's `raspi4b`, which tells a halt from a reset.

## 19. The first review and its cures (2026-12-28)

Four reviewers read the kernel's half side by side at edb0b2116 (rounds 44 to 47: the reader of the tree; the entry, the first
map and the slide; the map of memory, the allocator and the direct map; the console, the generator, the power block and the
CPUs). Opus read Opus's work: what they brought is that they had not seen it being written. No P0, one P1, twelve P2 and
twenty-three P3. All are cured but two halves, named at the end. What the kernel does since:

- **Nothing of what a loader left is taken over.** `SCTLR_EL1`, `CNTKCTL_EL1`, `PMUSERENR_EL0` and the debug channel are written
  whole on every CPU; before, a bit that firmware had set could let a program stop the tick. The BSS's lines are thrown away
  before it is written past the cache, and not only after. A Cortex-A72 up to r0p3 gets its erratum's bit. An entry at EL3, or one
  that cannot leave EL2, and an SError of the boot have a name or a number now.
- **The console.** A key that is pressed before the kernel listens no longer leaves it deaf (the P1, `main` has it as well). A
  console without an interrupt is polled by a thread. A wire that stands costs one wait and not one for each character. The record
  in memory is cleaned to memory as it is written, and has in it what the wire never took.
- **A line belongs to one, and is what the tree says.** A driver's line is a level or an edge as all nodes that name it say
  (`dtb_line_of`); where two of them differ the claim is refused. All 76 shared lines of the CM4 are levels, and before, each was set
  as an edge. The console's line and the clock chip's are reserved before the frames of messages take theirs.
- **A level line opens over nothing.** Astra saw that a WAIT opened the line over a fire that was there already, and it fired
  again for the same cause. Their cure would have stranded a driver that polls, and so did the code: it is opened by whoever looks
  for the next fire and finds nothing counted, WAIT or poll. A model of all interleavings decided between the four rules.
- **The kernel's own registers are nobody else's.** Each MSI controller is held by its kind, and the block beside the CPUs
  (`brcm,bcm2836-l1-intc`), where the counter is divided. Every device but the console goes through `kobj_mmio_map_kernel`, which refuses
  what shares a page with memory. The window that they are mapped in has a lock.
- **A CPU asks its redistributor whose it is.** One of another CPU stops the boot with a line; before, no interrupt ever came.
- **`KP_DMA` is gone.** It promised memory that every device reaches, and nobody read it. The BCM2711's older masters reach the
  first GiB alone, so an allocation with a bound comes before the first of them does.
- **The generator** refuses a word that comes again, and a reseed that gets nothing strong is said once on the console.

**What the tests held fixed.** Most of the thirty-six stood where every test of ours gave the same value. So there are boards
whose frame of messages claims the console's line, whose devices' registers lie over memory, whose redistributors stand in
another order; 600 random boards whose map, direct map and buddy are worked out from the tree's text by a program that shares
nothing with the kernel (`tools/test-ram-trees.py`, taken over from the review). And two of
my own new tests did not see the fault they were for: one waited for two CPUs to meet, the other was refused for another
reason. The planted faults of the run on GitHub said so.

**Left:**

- The page frames lie where there is room, not at the top of RAM. Only an allocation with a bound keeps low memory for a device,
  and it decides that too.
- The pins, their clock and the mailbox (section 17).

A second review reads the cures alone, since thirteen of the findings were P1 or P2.

## 20. Memory for a device: how far it reaches, and what it still writes (2026-12-28; boots on GitHub's machines, reviewed twice)

Third form, after Astra's 1018 to 1020. Two things that QEMU's machine never asked, and both have to stand before the first driver
whose device goes to memory by itself.

What the first drivers hold at most (Astra, 1019; caps for the first profile, not what the hardware could):

| Device | Buffers | It |
|---|---|---|
| panel (HVS) | 3 frames, each one piece of 4 MiB (720 x 1280 x 4 bytes, rounded for the buddy) | reads |
| USB (DWC2) | 16 pages | reads and writes |
| SD (EMMC2) | none at first; then 2 x 128 KiB and a page | reads and writes |
| mailbox | 1 page | reads and writes, in place |
| sound (PWM through the system's DMA) | 64 KiB and a page | reads |

Together 12.4 MiB.

**Half one: the reach.** `SYS_DMA_CREATE` takes any frame. On the CM4 the devices below `soc` reach the first GiB
(`dma-ranges = <c0000000 0_00000000 40000000>`), those on `emmc2bus` up to 0xfc000000, and RAM goes on beyond both.

- **A region for devices, 64 MiB in one piece**, taken at boot from the RAM that every enabled bus with a `dma-ranges` reaches, before
  anything else is given out. On a board without such a bus, QEMU's `virt` among them, there is none and nothing changes. What a bus
  reaches is what gets through every bus above it: a window that says more is cut to that, and one below a PCI function goes through
  PCI's addresses of three cells, as on a Raspberry Pi 5.
- **Plain buffers come from there and nothing else does.** No new argument, no new field, no driver that forgets it. The users' pool
  does not count these pages. A count of pages that stay free, which my first drafts had, promises no piece of 4 MiB (Astra).
- Surfaces that programs share (`SYS_DMA_CREATE_WEAVE`) and a GPU's buffers stay in ordinary memory. No device of this board reads
  them: the compositor copies into the panel's frames, and those are not to be shared.
- **A plain buffer may be 4 MiB where the region is**, 1 MiB elsewhere as today: the panel's frame has to be one piece.
- The region is asked of the tree's banks, less what is held, tuple by tuple; a window over registers does not count as reach. Where no
  64 MiB are to be had the boot says so and goes on, and plain buffers are refused.
- The address that the *device* uses is another one still (0xc0000000 more, for `soc`; the same for `emmc2bus`). It is the driver's to add,
  from the same `dma-ranges`. The kernel's answer stays the CPU's address.

**Half two: a device whose driver has died.** Before a dead driver's pages are used again, the kernel stops its device: a virtio
slot by its status register, a PCI function by its right to go to memory (`kernel/proc.c`, `quiesce_fd_devices`). **It knows no
other kind.** An armed USB or SD controller of the board goes on, and writes into pages that are somebody else's by then; one that
only reads shows or plays what somebody else has put there. Nothing reaches this today, for no such driver exists; the first one does.

**The rule: what a device may still go to is never given out again.**

- A buffer is marked when a program is told where it lies, by `SYS_DMA_MAP` or `SYS_DMA_SEGMENTS`: *the kernel can stop every device
  that this program may drive*, or not. It can when the program's
  allowance names something and all of it is virtio slots and PCI functions. It cannot when there is one other window among
  them, and also when the allowance has buffers and no registers at all: then somebody else's device goes there, as for a
  request that is handed to the firmware through another program. Every buffer of the region is marked so, whoever asks. (My first
  form marked a plain buffer when it was made. The review found the two ways around it: a surface or a GPU's buffer of such a driver,
  and a buffer that somebody else had made.)
- **A surface or a GPU's buffer has no address for a program without registers**, on any board: `SYS_DMA_MAP` maps it and does not say where it lies,
  `SYS_DMA_SEGMENTS` refuses. The compositor is such a program. Another program's device goes to its surfaces, by the import of the
  seat (`SYS_SEAT_IMPORT`), and that program is told for itself. The compositor used to be told, and never used it: every window it closed
  was lost then, and after 64 MiB no desktop of QEMU's machine opened another (round 51).
- The mark, the bytes it takes from the bound and the look whether it is there are one step under one lock. `SYS_DMA_MAP` maps first and tells last, so
  one that fails has marked nothing. `SYS_DMA_SEGMENTS` marks before it copies, for a copy that breaks off may have told a part.
- A buffer whose address nobody was told goes back, since no device can know of it. In the region that is so for the last piece of
  either side; any other is lost as well, for there is no list of holes.
- **Buffers of the second sort are set aside** once their last user is gone, as they are and not zeroed, whether the maker has died, has
  ended or lives on and has closed them. A living driver's word that it is done would do, but then the kernel would have to know
  which of the ways out it is on, and a driver makes its buffers once. They go neither to the allocator nor to the next driver of that device: an answer that comes late, or an engine that
  follows an old descriptor, would hit new contents at an old address.
- **It is said and bounded.** A line on the console names the program and the size, and the sum can be read. The region is the bound: when
  it is used up, plain buffers are refused, and the board wants a restart. Where there is no region the bound is 64 MiB as well, over all
  that is marked, in use and lost: past it such a program is told no address (`ENOMEM`); a buffer in several pieces, which has no one address, is mapped and its list refused. A bound over the lost ones
  alone, as at first, is none, since what is in use can only be lost later. The
  line comes when a program is gone and has the sum of what it leaves; `/ctl/memory` has what was given out and what is lost.
- **Pages come back** only when the kernel itself can stop that device: a table of kinds, each with a bounded stop that the
  hardware confirms. It starts empty. For none of the five above is there one write that does it (Astra, 1020): the USB core's reset
  and the SD controller's are asked for and then waited for, and can fail; the mailbox knows no taking back.

A driver's name for its device is needed nowhere: not the first page of the registers (the panel has three windows, the mailbox's page
is shared by two users), and not a new field.

**How it is mapped.** The kernel maps every plain buffer as cacheable memory (`fault.c`, `BURROW_TYPE_DMA`), which is right on QEMU, whose
devices see what the CPU's caches hold. A bus of a board does so only when the tree says `dma-coherent`. Without that a driver
would read its own old cache lines instead of the device's answer, and a line written back late would lie over it.

- The region is **Normal, not cacheable, in every map that has it**: in the program's and in the kernel's direct map as well, whose tables
  are written after the region has its place (blocks of 2 MiB; the region begins and ends at 4 MiB). One attribute everywhere, so
  there is no second view of a page that the CPU could read ahead into its cache.
- The lines of a buffer are cleaned and thrown away when it is given out, before it is zeroed: the loader may have left some, and
  nobody has had these pages since.
- A driver still orders its writes with a barrier before it starts the device; it has no cache to clean. The barrier is one of the outer
  shareable domain (`dma_wmb` and `dma_rmb` of `libthyla-rs`, `dmb oshst` and `dmb oshld`): these devices stand outside the CPUs' inner one, and
  memory that is not cacheable is outer shareable. `virtio_rmb` is `dmb ishld` and right for a device that a hypervisor plays, which is another CPU.
- Were every limited bus of a board coherent, cacheable would do. Not built until there is such a board.

**How it is built**: `dma-ranges` read by `lib/dtb.c` (the way up through the buses is the one that `ranges` takes, but a
bus without the property passes addresses on); the place found by `mm/ramtree.c`, the lowest that is free, aligned to 4 MiB and
within one window of each bus: whoever cannot have a place sends the search on, and then all are asked again. It is held before the direct map's tables
and the frames are placed; `mm/devmem.c` gives it out with two cursors, small blocks from below and pieces of 4 MiB from above, for nothing that was told ever comes
back and so no free list is needed. The upper 16 MiB are for the large pieces alone, so that small ones never take a panel's place. Its frames stay `PG_RESERVED`, so that no block of the buddy grows into it. The last reference
to such a buffer (`kobj_dma_free_internal`) counts it as set aside and says so; every way out of a program ends there. A piece of 4 MiB is given only
for exactly that size and only to a program with an allowance of its own that is as large. On such a board nobody is told the address of a surface or
of a GPU's buffer, since no device may be sent there. These pages are in no memory account: the region is their bound.

**Open:** a bound on what one driver can take of the region, or of the 64 MiB where there is none: a living driver takes room from the others.
Today an allowance bounds each buffer and not their sum.

## 21. A line that two devices share (planned, 2026-12-28; no code)

In the published tree of the CM4 the SD host (`mmc@7e340000`) and the WiFi's SDIO host (`mmcnr@7e300000`) are both on and both name
`<0 0x7e 4>`, INTID 158, a level. The kernel gives a line to one driver (`intid_try_claim`), so the second one gets EBUSY for as long
as the first lives. PCI's lines are shared already, but there the kernel reads each function's own status; of a board's device it
knows no register that says "it was me".

- **Until there are two drivers** the one of the SD host turns the other host's interrupts off at that device (its signal enable
  register at 0) before it claims the line. Whoever has no driver must not ask.
- **Before the second driver**: several objects on one level line. A fire masks the line and counts for each of them. It is let
  through again when each has looked and found nothing counted, so that nobody's look opens it over a device whose driver has not
  come yet. An object that is closed counts as one that has looked. Edges are not shared.
- A driver that is slow holds the other's line. That is what sharing a wire means; the two are to be bound by one Warden, which
  ends a driver that does not look for a time that its profile names.
- **A line that nobody quiets**: when it fires again at once N times in a row, each time for a look and with no time between, the
  kernel leaves it masked for a while and says so once, as it does for PCI's (`IRQ_STRAY_LIMIT`). Today a driver whose neighbour asks
  goes round at the rate of its system calls, in its own time.
- It changes I-5's text (one object for each line), so it wants the operator's vote and `handles.tla` before code.

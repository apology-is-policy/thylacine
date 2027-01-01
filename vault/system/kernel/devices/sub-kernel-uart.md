---
id: sub-kernel-uart
type: sub
parent: moc-kernel-devices
title: "The console's UART, a PL011 or the BCM2835's AUX UART — its serial transport, and where the SAK break is seen"
code:
  - arch/arm64/uart.c
  - arch/arm64/uart.h
  - arch/arm64/cache.h
  - arch/arm64/console_tree.c
  - arch/arm64/console_tree.h
  - tools/test-uart.py
audit: hard
guarded-by: [inv-i15, inv-i27]
validated-by: [prose, gate-smp, gate-interactive]
locks: []
abis: []
design:
  - "docs/ARCHITECTURE.md section 23.5"
  - "docs/TRUSTED-PATH.md"
created: 2026-09-06
updated: 2026-12-31
---
## Purpose

The driver of the serial console's UART — a PL011, or the AUX UART ("mini UART") of the
Raspberry Pi's chips. It is three paths sharing one hardware line: a **polled TX** that works
from the earliest boot (before interrupts, before the scheduler), an
**IRQ-driven RX** that is the receive half of the I-27 trusted path (it is where
the SAK's break condition is seen), and an **IRQ-driven TX** that the console
ring drains through. The registers are the ones that the device tree names (I-15), and there is
no other address: until the tree has been read, and on a board without a console that we
have a driver for, what is printed goes to memory alone.

It sits under [[moc-kernel-devices]] — hardware the kernel drives itself rather
than lending to a userspace driver — but its closest neighbours are in the
console area: it feeds bytes into [[sub-kernel-cons]] and its RX gate is one half
of the trusted path [[sub-kernel-devdev]] gates the other half of.

## Contract

The direct print path is `uart_putc` / `uart_puts` / `uart_puthex64` /
`uart_putdec` — bounded, always safe to call, used by the extinction/Halls dump
and every early-boot print. `uart_puts` translates `\n` to `\r\n` for a real
terminal. Each character is kept in memory before the wire is asked for room.

The ring-drained TX path is `uart_tx_try_putc` (a **non-blocking** single-byte
FIFO push, safe under a lock and from IRQ context; it keeps nothing, for the ring calls
`uart_keep` with what goes into it), armed and cleared by
`uart_tx_irq_set_enabled` / `uart_tx_irq_clear`, drained synchronously before a
crash dump and before the end of the machine by `uart_tx_drain_sync`, and probed empty by
`uart_tx_fifo_empty`. `uart_tx_drain_sync` waits for the shift register too, so that the
last character is not cut, and answers false when its bound of 50 ms ended the wait. That
alone does not say that nobody reads: while the ring has bytes, the interrupt fills the FIFO
again. A caller that drains in a loop ([[sub-kernel-cons]]) goes on for two seconds.

The RX path is `uart_rx_init` (bring-up), `uart_irq_handler` (the GIC dispatch
target for the UART's one line), and `uart_rx_path_enabled` (tests build only; the #943 regression predicate — a PL011's RX is live
iff `UARTEN` and `RXE` are both set). `uart_hears_breaks` says whether a break can reach the
console at all.

`uart_use(kind, pa, power)` takes the registers that `console_from_tree` found, before the MMU is on, and
prints what was kept until then. It says no, and touches nothing but the switch, when firmware left an AUX UART off. `uart_map` gives them their high address with the other first
tables. `uart_present` says whether there is a console; every call is safe without one.
`uart_kept` is the record in memory, below.

## Mechanism

### Two kinds, one path

What differs between a PL011 and an AUX UART stands in one small function each: is there room
(`tx_room`), is all of it out (`tx_all_sent`), take a byte (`rx_take`), which interrupts are
pending (`irq_pending`), clear them (`irq_clear`), switch a half on (`switch_on`), and which are
let through (`uart_imsc_update`). A character is written to the first register of both.

| | PL011 | AUX UART (BCM2711) |
|---|---|---|
| places each way | 16 or 32 | 8 |
| interrupts | latched, cleared by `ICR` | levels, nothing to clear; bits 2 and 3 of `IER` must be set for either |
| a break | `DR.BE`, the secure attention | **not known**, nor a framing error |
| may be off | sends once `CR` says so | **its registers are not there** while its switch is off |

- **The switch of an AUX UART is another node's.** Bit 0 of the word at +4 of the
  `brcm,bcm2835-aux` node, to which the UART's `clocks = <&aux 0>` leads
  (`dtb_node_clock`, [[sub-kernel-dtb]]). It is read before any register of the UART. The node has to be on, of
  that kind, and in the UART's own page, which is the one the kernel holds.
- **Off stays off.** Firmware that left the switch or the transmitter off set no speed either, so
  the kernel does not turn it on: the banner names the reason and the record in memory has
  the text. A PL011 that is off is switched on (`UARTEN`, `TXE`) when it is taken, for QEMU's
  comes that way.
- **`LCR` bit 7 is closed first.** With it set, the data register and `IER` are the speed's, and
  the first character would change it.
- **Speed and format stay as firmware left them.** An AUX UART's speed follows the core's clock.

`tools/test-uart.py` drives this file against both kinds, made up in
`tools/host-tests/uart.c`: off, held, dead, endless, the speed's registers open, the clock
standing still. QEMU's models forgive what a board does not, sending to a full FIFO among
it, and has no cache and no second CPU between two steps of the driver: both are in the model.
`--mutants` plants 108 faults.

### The base is DTB-driven, with one argued fallback

`console_from_tree` (`console_tree.c`, 2026-12-28) goes by `/chosen/stdout-path`: a path or an alias,
the speed behind a colon left out. Where the tree names none, it is the first PL011 that is on.
It is **never another one than was named**: that would be somebody else's device. So there is no
console when the named node is missing, is off, or is of a kind that we have no driver for, and
when its registers cannot be read or are fewer than the driver touches (0x48 bytes,
`UART_PL011_SPAN`, asserted against the last offset). Nor when they share a page with RAM or with
what firmware keeps: a store to a "UART" there is a store to memory. That needs the whole map of
memory, which is why it is asked after it and before the first access to any register. The banner's
`uart:` line says which it was. `tools/test-board-ram.py` has a board for each answer.

The driver has two addresses of the one console, the physical and the high one, and takes the one
that fits the MMU's state (`wire`). Both are written before the MMU goes on, for such a store goes
past the cache and one on its way when the caches come on would be lost. No low Device mapping
exists at any time.

### The line, and a console without one

`boot_main` asks the console's node for its interrupt (`early_console_spi`), reserves the line and
attaches `uart_irq_handler` to it with the trigger that the tree gives. The number was written down
as 33 until 2026-12-28. A console whose line cannot be read, or that another device has, prints and
never receives. Its ring is drained by a thread, `cons_tx_poll_main` ([[sub-kernel-cons]]), and its
transmit interrupt is never set (`g_uart_has_line`): the line may be another device's, and nobody would
answer for ours. The banner's `cons:` line says so.

### What is printed is kept in memory, wire or none

`struct uart_kept` has the last 16 KiB of what the console was given, the kernel's own lines and
what programs print. Until a console is found, and for good on a board without one, it is the only
place. **Beside a wire it is kept as well** (2026-12-28): a UART whose pins lead nowhere takes every
character, and a board that is silent for that reason must not have an empty record too. A
character that the wire did not take in time is in the record. So is all that goes into the console's
ring, from the moment it does (`uart_keep`), and a line for which the ring had no room: a wire that stands
would otherwise take the last lines of a dying board with it. Each is there once, in the order in which it was printed.

**It is cleaned to memory** (`dc cvac`, `dsb sy`; `cache.h`), for a board that stops and is reset leaves
what lies in its caches there: a unit of the ring at once, a single character of the direct path at the end of its
line, or of the cache's, or of the text. The record begins a cache line, so nothing else is in its own. A character that ends
none of these stays in the cache until the next that does.

It begins with a mark (`THYLOG 1`), its size and the count of all bytes ever written, so
that it can be found and read in a dump of a board. The mark is written with the
first byte. It is as private as the console's screen. `tools/board-boots.py` holds the end of the
record against the wire on each of its boards. A change of this
layout is a change of the mark. Before the MMU is on the count is advanced without an exclusive,
since one CPU runs then; afterwards by an atomic add, so bytes of two CPUs never take one place,
and a byte whose place is taken may not be there yet: read it when the machine has stopped.

**The mirror** (2026-12-30). `written` moves before the text is there, so a reader that goes along cannot take the record as it stands. `uart_mirror` gives it a ring of 8192 places, each
one store with the byte and its lap (`logring_put`), which `keep` fills from the first call on. What was printed before is copied then, on the only CPU. The layout of the record stays
as it was. [[sub-kernel-fwscreen]] is the only reader; without it there is one flag to look at.

### TX is bounded, because the live path was never replaced

`uart_putc` spins on `TXFF` (the TX FIFO full flag), and that spin is
**bounded** — a wall-clock deadline (20 ms, once the timer is up) plus an
iteration backstop (~16.7M reads) for a clock that does not move. The reason is #67: a stalled
host serial consumer leaves the FIFO full indefinitely, and the original
unbounded spin "fine at P1-B (single CPU, no scheduler)" became a soundness
hazard when P1-F (a buffered IRQ TX) was never built and this stayed the live TX
path — an unbounded spin goes interrupt-dead (no timer tick, no IPI), and inside
an IRQ dispatch it manufactures a seconds-long INTID stall. On timeout it
**drops the byte**: a bounded-but-lossy console is strictly sounder than a
wedged CPU, and the Halls crash dump (which runs IRQ-masked on a dying machine)
depends on this. The healthy path never enters the loop body and never reads the
timer — the `t0` anchor is set lazily on the first spin, so a frozen `CNTVCT`
pre-`timer_init` is covered by the iteration backstop. That backstop is **one for all waits
together** until the wire moves again (`g_uart_blind`): on a board it is seconds, and each
character had one of its own until 2026-12-28. **So is the deadline**: after one whole wait for room in which the
driver itself put nothing on the wire, the wire is given up (`g_uart_given_up`) and each character is dropped
at its first look, until the wire takes one, the ring's too (`tx_offer`; until the second review only the
direct path's own look said so, and a line of the kernel's right behind the ring's was lost whole after a stall). A boot has more than 2000 characters, and with 20 ms each
a UART that stands held it for 42 s. A wait for the end (`uart_tx_drain_sync`) neither gives the wire up nor
goes by it, since [[sub-kernel-cons]] paces a loop with it. `uart_putc` and `uart_tx_drain_sync` wait in the
same function, `wait_for_wire`. `uart_selftest_tx_bounded`
revert-probes the bound: it points the base at a scratch region whose FR reads
full forever and confirms `uart_putc` returns having dropped the byte.

**Room and the character are one step** (`tx_offer`, 2026-12-28), under a lock of their own with interrupts
masked. The direct path and the ring's drain used to look and then store, each under other locks or none; what
came in between took the last place, and the store went into a full FIFO. The lock is asked for with a bounded number of
raw tries, for its holder may be a CPU that died there, or this very one; without it the character is offered all the
same. The direct path offers a character up to 100 times when others are quicker each time.

### The receiver's bring-up empties the FIFO once

A PL011 raises its receive interrupt as the FIFO **reaches** its level, not while it is over it (QEMU: at one byte,
`pl011_receive`), and QEMU's receives whether it is switched on or not. A byte that came before
`uart_rx_init` therefore kept the interrupt from ever being raised: one key pressed in the boot, and the console
was deaf until the next one, the break of the secure attention included. Until 2026-12-28 the bring-up only cleared the raw
interrupt, which is what made that state. It drains the FIFO now, behind the unmask, under
`g_uart_rx_lock`: whatever comes later finds an empty FIFO and an interrupt that is on.

### The RX drain: clear first, bound the loop, read every byte

`uart_rx_drain_locked` (under `g_uart_rx_lock`) is the shared RX core.

- **Once at the bring-up (2026-12-28).** `uart_rx_init` drains behind the unmask. The PL011 raises its receive
  interrupt as the FIFO reaches its level, and QEMU's takes characters whether it is on or not, so a byte from
  before `uart_rx_init` kept the interrupt from ever being raised: one key pressed in the boot, and the console heard
  nothing any more, the break of the secure attention included. Until then the bring-up cleared the old
  interrupt and left the byte. The boot says how many there were (`typed before it listened:`), and
  `tools/interactive/ls-early-key.exp` presses one before the machine starts and waits for that line.
- **Clear-first (#172).** It clears the RX + RX-timeout interrupts *before*
  draining. QEMU's PL011 RX interrupt is receive-driven and not recomputed from
  the FIFO level on an ICR clear, so clearing after the drain would strand a byte
  arriving in the post-drain window and wedge the FIFO.
- **Bounded (#172).** The drain is capped at `UART_RX_DRAIN_MAX = 64` (four FIFO
  depths). An unbounded `while (!RXFE)` livelocked the CPU under sustained input,
  because QEMU refills the FIFO as fast as the guest drains it — especially under
  HVF, where the main loop tops it up on a parallel host thread — so `RXFE` never
  became true and the handler never returned (IRQs masked → whole-OS freeze,
  reproduced holding an arrow key).
- **The break is the SAK's (I-27).** Each byte read from `DR` carries the
  `DR.BE` break flag, passed to `cons_rx_receive` as the break bit — this is where
  the serial SAK's break condition enters the trusted path.
- **Every byte is read (vote 73, 2026-11-05).** The drain hands each byte to
  `cons_rx_receive`, which never refuses, and RX is never masked for
  back-pressure. What the console's line discipline cannot take waits in its
  bounded side queue ([[sub-kernel-cons]]), so a BREAK or a Ctrl-C behind a full
  ring is read on arrival whether or not anyone reads the console. QEMU's PL011
  takes a break into the FIFO whatever its depth, and masking only gates the
  IRQ, so a masked drain left the SAK unread for as long as no reader came.
  Vote 73 retired the #174 pause, the #129 one-byte holdback and the
  publish-then-re-observe recheck that guarded them
  ([[chg-2026-11-09-serial-side-queue]]). The cost is the queue's bound: a flood
  past ring and queue drops its newest bytes, counted, where the pause held
  them in the host.

### One SPI, dispatched on what is pending; TX first

The RX, RX-timeout and TX sources share one interrupt line, so
`uart_irq_handler` asks which are both on and pending (a PL011's `MIS`, an AUX UART's `IER`
against its line status) and services those. TX is serviced first — it is the cheap non-blocking arm,
and draining it promptly keeps a blocked writer's room-wait short — then RX under
its own lock.

**Register accesses have one instruction form.** Under a hypervisor every PL011
access traps and is emulated from the abort's instruction syndrome, which exists
only for a load or store of one general register with no writeback. The two
accessors are therefore the fixed-form load and store of `arch/arm64/mmio.h`
([[sub-kernel-gic]] has the access that proved the rule), on the boot-time
physical base and the remapped one alike, and on the scratch page the transmit
self-test swaps in.

## Data structures

None heap-owned. Module statics: the two addresses and the kind of the console, whether it has a line, the record in
memory, the count of blind looks, whether the wire is given up and how many characters it took, and one test-owned flag (`g_uart_tx_test_stalled`) that production never
sets. All PL011 register offsets are `#define`d against the
PrimeCell TRM.

## Concurrency

Three locks, and the split is load-bearing:

- **`g_uart_rx_lock`** serializes the RX FIFO drain.
- **`g_uart_imsc_lock`** is a pure **leaf** that serializes *every* IMSC
  read-modify-write. IMSC is one shared register: the RX bring-up unmasks
  `RXIM|RTIM`, the TX path masks `TXIM` under the cons ring lock (a different
  outer lock), and two outer locks doing RMW on one register lose
  updates — a dropped `TXIM` re-arm is a silently wedged console, a dropped
  `RXIM` unmask is a dead keyboard. The leaf takes nothing and is held across two
  MMIO accesses, so nesting it inside either outer lock adds no cycle.

- **`g_uart_tx_lock`** makes the look for room and the character one step. A leaf, taken by raw tries and
  never waited for longer than 10000 of them, because the dying machine prints through the same function.

**Lock order: `g_uart_rx_lock` → `g_cons.lock`** (the RX drain calls
`cons_rx_receive` under the RX lock). Nothing holding `g_cons.lock` takes the RX
lock, so the order is acyclic.

**What firmware had set** (`uart_found`: which of the two kinds, the control register, the form of a character, the divisor) is read before the
driver's first write and printed in the boot's `uart: as firmware left it` line. The driver keeps all of it and sets no speed;
nobody promises any of it (Astra, 2026-12-28), so on a wire that says nonsense this line, read from the record in memory, tells
how the wire was set up. A divisor of 0 is QEMU's own and no reason to refuse.

## Invariants enforced

**[[inv-i15]]** — the registers derive from the DTB, with no exception since 2026-12-28.

**[[inv-i27]]** — the RX half of the trusted path. `DR.BE` break detection is
what feeds the serial SAK's attention condition into the console; the mint gate
on the `/dev/cons` path is [[sub-kernel-devdev]]'s complementary half. Since
vote 73 the drain reads every byte, so no state of the console ring or of its
reader keeps a break from reaching the console. An AUX UART hears no break: there is no
secure attention from that wire, the banner's `cons:` line says so, and nothing is made up
in its place.

## Error paths

`uart_putc` drops the byte from the wire on the bounded-spin timeout (a stalled consumer is not
reading it); the record in memory has it. The RX drain stops at its budget with the FIFO non-empty and leaves
the rest to the re-fire (#172); it has no failure return, since the console never
refuses a byte. Without a console the direct path writes to memory alone, the transmit FIFO
counts as empty and nothing is ever received; the interrupt is not attached. `mmu_map_mmio`
extincts when it has no place for the registers.

## Performance

The healthy TX path adds nothing — `TXFF` is clear on entry, the spin body never
runs, no timer is read. The RX drain is bounded at 64 iterations of two
MMIO (FR, DR) and one `cons_rx_receive` under the console lock; nothing in the
loop masks or unmasks.

**A real line is what the boot waits for.** At 115200 baud a character takes 87 us and the FIFO holds 16 (the AUX
UART's 8), so a kernel that prints 3.8 KB spends about a third of a second in `wait_for_wire`; under QEMU nobody
ever waits. `uart_waited` says how much that was, in counts of the virtual counter, which goes before `timer_init` as
well, and the boot prints it beside its own duration ([[sub-kernel-boot-sequence]]). Only the boot CPU's waits are in it. The
sum is stored and not added: a wait inside an interrupt lies within the one that it came into. What was counted until
then and the clock are read together, again if an interrupt counted in between (`wait_begins`; the first form read the
sum before the first look, and lost such a wait). So the figure is never more than the time that went by. It can be less:
by a wait in an interrupt right between the last clock and the store, or by two threads of the boot CPU that wait in turn.
The two self-tests that hold the driver at a wire that stands put the sum back, so a boot with its tests says what the boot has waited.

## Prosecution

- **The TX spin must stay bounded.** An unbounded spin goes interrupt-dead; the
  deadline plus the iteration backstop cover both the timer-up and pre-`timer_init`
  cases. `uart_selftest_tx_bounded` is the wiring guard, not just the arithmetic.
- **No look for room outside `tx_offer` may be followed by a store.** `wait_for_wire`'s look says only that
  it is worth an offer.
- **The receiver is never brought up without a drain behind the unmask**, on a PL011 least of all.
- **The record is written where something is printed, and once**: at the ring's entrance and in
  `uart_putc_wire`, not where the wire takes it.
- **The RX drain must clear first and stay bounded.** Clearing after the drain
  strands a drain-window arrival (#172); an unbounded drain livelocks under a
  fast refiller (#172).
- **The drain must never leave a byte in the FIFO for back-pressure.** A byte
  left there keeps everything behind it unread, a break included; what the
  console cannot take belongs in its side queue (vote 73).
- **Every IMSC write must go through the leaf lock.** Two outer locks RMW-ing one
  register lose a `TXIM` or `RXIM` update — a wedged console or a dead keyboard.
- **`DR.BE` must keep reaching the console as the break bit**, or the serial SAK
  is unreachable.
- **No break is made up.** An AUX UART delivers one as a NUL or not at all, and a NUL, an overrun
  or a run of them is something that a program at the other end can send.
- **The switch comes before every register of an AUX UART**, and its line control before its
  data. Neither shows on QEMU, whose model is always on and has no speed.
- **No register is touched before the tree has named it and the map of memory was asked**, and no
  other UART than the one it names. A written address is a store to somebody's device or memory on
  the next board.
- **No register behind `UART_PL011_SPAN` or `UART_AUX_SPAN`**, and the layout of `struct uart_kept` changes with its
  mark alone: a host tool reads it.

## Seams

- **P1-F (a fully buffered IRQ TX) was never built**, so `uart_putc`'s bounded
  spin is the live direct TX path rather than a compatibility shim. The ring
  drain (`uart_tx_try_putc` + the cons TX ring) is the buffered path that did
  land.
- **The test hooks** (`uart_test_tx_stall`, `uart_test_tx_sink` for a wire that takes some
  bytes in each wait or stands, `uart_test_tx_takes` for how many a stalled one still takes, `uart_test_tx_sunk` for what it has taken,
  `uart_selftest_tx_bounded`) live in the production file for
  access to the static base and PL011 offsets — the same precedent as other test-only hooks in
  production files. An extinction holds the ring's lock for good, so the sink is off under one.

## Caveats

- **`g_uart_base` is `volatile`** because the transmit self-test puts another address there and
  back.
- **What is not known of the board (2026-12-28).** No kernel of ours has run on one. Whether
  firmware leaves a PL011 with its speed set is taken from others' use of it, not from a
  source; with a divisor of 0 nothing would leave it, and the record in memory says what was printed.
- **The RX SPI is routed to cpu0** (the GIC target), which `uart_selftest_tx_bounded`
  relies on when it swaps the base under an IRQ mask — widen its scratch array or
  re-check the affinity before routing the SPI elsewhere or adding a `>0x3c` UART
  access reachable during the swap.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

**Console gate append (2026-10-14).** `uart_putc` is the gated wrapper over
`uart_putc_wire`: after a peer's extinction claims the console, this CPU's
bytes are dropped so the banner reaches the wire whole (sub-kernel-halls).
`uart_tx_try_putc` (the ring drain) stays ungated: it runs under the ring lock
the winner holds.

`uart_putc` passes enter's token to exit: with IRQs on the byte holds its
thread's preempt count, and with IRQs masked it touches no thread state
(sub-kernel-halls, round 3).

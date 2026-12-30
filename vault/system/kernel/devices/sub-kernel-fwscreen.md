---
id: sub-kernel-fwscreen
type: sub
parent: moc-kernel-devices
title: "What the kernel prints, on a monitor — a picture that a Raspberry Pi's firmware gives"
code:
  - arch/arm64/fwscreen.c
  - arch/arm64/fwscreen.h
  - arch/arm64/fwscreen_tree.c
  - arch/arm64/fwscreen_tree.h
  - lib/fwpicture.c
  - lib/logscreen.c
  - lib/logfont.c
  - kernel/include/thylacine/fwpicture.h
  - kernel/include/thylacine/logscreen.h
  - tools/test-fwscreen.py
  - tools/test-fwscreen-tree.py
  - tools/test-fwpicture.py
  - tools/test-logscreen.py
  - tools/bake-logfont.py
  - tools/logpicture.py
audit: hard
guarded-by: [inv-i12, inv-i15, inv-i27, inv-i34]
validated-by: [prose, gate-smp]
locks: []
abis: []
design:
  - "docs/BOARD-SCREEN-DESIGN.md"
created: 2026-12-30
updated: 2026-12-30
---
## Purpose

The console's text on a monitor, for a board whose serial wire nobody can reach (ClockworkPi's uConsole). Output only, and
no trusted path: a program can print what looks like a question. The firmware shows a span of its own memory, and no driver of
the display is needed. The operator's votes are in [[dec-2026-12-30-the-kernel-draws-its-log]].

## Contract

Nothing happens unless the card's boot settings have the word `thylacine.log-screen=firmware`, once
(`dtb_bootargs_word`, [[sub-kernel-dtb]]). Anything else behind that name is off, and one line says so without the text.

- `fwscreen_init`: the questions to the firmware, once, in `boot_main` before `phys_init`. It comes back with a picture, with none,
  or not at all: when nobody can say what the monitor shows it is an extinction.
- `fwscreen_turn`: paints what was printed since. `boot_main` calls it before each step that a new board may hang in, until
  `fwscreen_start` gives that to a thread, behind the kernel's own tests ([[sub-kernel-boot-sequence]]).
- `fwscreen_last(from)`: the last words, in twelve lines that no turn touches. The last thing that `extinction`, its recursion and
  `el1_sync_runaway` do ([[sub-kernel-halls]]).
- `fwscreen_held`, `fwscreen_display`: what no program may have. [[sub-kernel-hwcap]] reserves it.

## Mechanism

**Where the firmware is asked** (`fwscreen_from_tree`). One firmware node that is on, its one mailbox (`dtb_node_mailbox`) with 0x40 bytes of
registers in one page that shares nothing with memory, both on one bus, and the only window of that bus' `dma-ranges` that has the page of the
questions. That window is how the firmware's addresses of our memory are translated, both ways. A tree without the BCM2711's HVS
gets no picture, for the list of what has to be held would not fit it; nor does one with a part of the display that it does not place, for nobody could hold that.

**What is asked and what an answer has to pass** is `lib/fwpicture.c`: three questions that change nothing, each by itself, and then one for 1280 x 720 at 16
bits. It has four ends:

| end | what it means | what follows |
|---|---|---|
| `FWP_PICTURE` | it passed | it is mapped and painted |
| `FWP_NONE` | none, and nothing is open | the boot goes on, the mailbox is free for its owner |
| `FWP_LOST` | a harmless question has no good answer | the mailbox's page is held for good; no card in this start |
| `FWP_UNKNOWN` | the question for the picture has none, or a refused one was not surely given back | extinction |

The page of the questions is one of the image with nothing else in it. The image is held, so an answer that comes after all lies in a page that nobody is
ever given. It is cleaned and invalidated around each question, for the firmware does not see the caches. Before the questions, behind them, behind a giving back and behind the first painting the boot CPU looks for an SError
(`exception_bus_error_look`): so a mailbox or a picture that does not answer is named, and not what came before or after it.

**The map** is `mmu_map_shown` ([[sub-kernel-mmu]]): past the caches, never executed, and refused when fewer than 256 pages of the range would be left. A
picture that finds no room is given back.

**The text** goes through a ring of its own (`uart_mirror`, [[sub-kernel-uart]]), where each place says itself which byte it is. `lib/logscreen.c`
reads it, makes lines of it and draws the cells that changed. A byte that was given out and is not there is waited for one second, and then counted
as missing on the screen. At an extinction nobody is waited for, in the last words and in the log.

**What a program takes from its terminal goes from the log too:** all of the screen, what scrolled off it, or a reset (`LOGTEXT_CLEAR`). `founding` and `login` print a recovery phrase and erase the screen when it is
written down; without this it stood beside the next login's prompt. An erasure by the cursor's place is not obeyed, for no place is kept. Each escape begins a sequence, as in a terminal, also in a string that nobody ended: else that string would swallow the erasure.

**The last words** are what was printed from the banner on, in two columns of the twelve lines, 81 and 78 wide with a gap, and without the values of x0 to x28, whose
place in the text [[sub-kernel-halls]] notes (`halls_registers`). Of a dump of 47 lines the first twelve end before the backtrace; so it is there. The dying CPU brings the log up to the banner as well, unless somebody is painting
there: what was printed since the last turn stood right before the end, and the painter may never come again (it was this CPU, or a thread whose alarm hangs on this CPU's clock). A painter that lives goes on, and then
the log gets the dump too.

**The look** is Cornucopia at 7 x 16 in cells of 8, from `tools/bake-logfont.py`: 160 columns, a label that no output reaches, 32 lines, and the
twelve for the last words on red.

## Data structures

`g_page`, `g_regs`, `g_picture`, `g_to`, `g_ring`: written by the boot CPU before a second one runs, read from then on. `g_screen`
(10 KiB), `g_seen`, `g_open`: of whoever has `g_painting`.

## Concurrency

No lock. The questions come while one CPU runs with interrupts off. The log's painter is one at any time, whoever has `g_painting`: it is taken with one try and never waited for, so a CPU that dies in the middle of a turn,
or beside one, loses nothing but its own. `keep()` writes into the ring from any context and knows no painter. An extinction may come while the painter is in the middle of a
turn on another CPU: `fwscreen_last` takes nothing of its state and paints other lines.

## Invariants enforced

- **I-15.** No address is written down here. The mailbox, the bus' window and the display's registers are the tree's; the picture's address is the
  firmware's, and is believed only inside the memory that the firmware names, outside of all RAM of the tree and of all that it keeps.
- **I-27.** The first line says for good that this is a copy of the console. Nothing is typed there. A passphrase is not echoed and so not shown; a recovery phrase is printed, and stands there until its program erases the screen.
- **I-34.** While it draws, no program can have a register of the display, the picture's memory, or, behind a lost question, the mailbox (`reserve_screen`, [[sub-kernel-hwcap]]).
- **I-12.** The picture's map is not executable (asserted in `mmu.c`).

## Error paths

Each reason that there is no picture is one line, `  screen: no picture: ...`. The banner and the dump of an extinction are on the wire before anything is painted.
`tools/test-fault.sh screen_gone` has a picture that is not mapped: all of the dump arrives, and then the fault in the painting.

## Performance

Without the word in the boot settings: one more flag for each printed piece. With it a thread wakes ten times a second and looks at one count. A screen of new text is 5120 cells
of 64 stores.

## Prosecution

- **Every value of an answer** decides which memory the kernel writes to. `tools/test-fwpicture.py` changes each.
- **Two ends must not be taken for a milder one:** a lost question for `FWP_NONE` gives the page's mailbox to an owner while the firmware may still
  write; `FWP_UNKNOWN` for `FWP_NONE` leaves memory of ours on a monitor.
- **A block of the display that is not in `fwscreen_display`** can be granted to a driver while the kernel draws. `fwscreen.nobody_has_the_display` tries every register of those that are, on a machine with a picture.
- **The mailbox is not held while there is a picture.** Its owner could have the firmware take the picture back. What forbids it is outside the kernel: the owner's one fixed question ([[sub-board-owner]]) and the Warden's grant.
- **An erasure among bytes that went missing** is not obeyed: a phrase could stay until 32 new lines have come. Bytes go missing when more than 8192 are printed between two turns, or a CPU stands still for a second in the middle of printing.
- **Whoever touches `g_screen`** without `g_painting` is a race, and whoever waits for it hangs a CPU that dies: a painter that was switched out has it.
- **A mapping of the picture's memory with the caches on** would be a second one of another kind.

## Seams

- QEMU's `raspi4b` does not know the question for the display's id and names the picture by the CPU's address. A kernel built with `THYLACINE_FAULT_TEST=screen_of_qemu`
  makes a board's answers of these two (`fault_test_screen_of_qemu`), and can fall silent at the first question or at the picture's. With it `tools/board-boots.py --screen` starts eight such boards.
  Of five it reads the picture back as text by the kernel's own letters (`tools/logpicture.py`): the log, the last words of a stop before and behind the thread's start, of a fault, of one more behind its banner and of a runaway. A lost question, an unknown end and a picture given back are judged by the wire.
  No other rule is changed for it, and none in a kernel for a board. Without the generator of random numbers (`--no-generator`) those that fault late are not started, for they would end before.
- What QEMU has not is a cache that a device does not see. `tools/test-fwscreen.py` runs `fwscreen.c` on the host against a page that lies in both, and compares all that it does, for each end, as a text (22 cases, 59 planted faults).
- A handover of the display to a driver is not designed (BOARD-SCREEN-DESIGN 6).

## Caveats

One board has run this, once: the uConsole's CM4, 2026-12-30, 76955c6b7. Its firmware gave the picture, scaled it by 1.366 on 1920 x 1080 with a black border around it, and took the colours as they are written (BOARD-SCREEN-DESIGN 8b). Nothing went wrong there, so what the painter does at a crash or without an answer is shown by the emulator and the host test alone.

## Provenance

2026-12-30: `lib/fwpicture.c`, `lib/logscreen.c` and the kernel's half (Leda, with Astra's review of the design).

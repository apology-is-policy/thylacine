# The board's text on a monitor

2026-12-30, Leda; reviewer Astra (Yap 1822 to 1833 and 1892, in the text). **Voted by the operator on 2026-12-30 (votes 55 to 57, section 9).** Built: `vault/system/kernel/devices/sub-kernel-fwscreen.md`;
the uConsole showed it at its first start (8b). The look at
the unit with an ordinary Linux card is in 8.

## 1. What it is for

The first start of our kernel on the uConsole has to be seen. No wire reaches the outside: the Pi's GPIO14/15 end at the
expansion slot (Astra, Yap 1510), the panel is dark until Astra's driver runs in user space, and what the kernel keeps in memory
is read by nobody on a board that stops. The CM4's HDMI port works from the firmware on, before any code of ours.

Output only. It is the console's mirror, not a second console: nothing is typed there, and it is **no trusted path** (6).

## 2. What there is already

- **The record.** `arch/arm64/uart.c` keeps the last 16 KiB of all that is printed (`struct uart_kept`): the kernel's lines, the
  programs', and an extinction, whether a wire took them or not. `written` only grows. BOARD-MEMORY-DESIGN 17.
- **The firmware's picture memory.** Over the mailbox's property channel the firmware gives a span of its own memory that it shows on
  the monitor. No driver of the display is needed. The firmware is not known to describe it in the device tree (no source says that it
  does, the unit's tree has no such node): it has to be asked for.
- **The mailbox** belongs to `usr/board-owner` alone, once user space runs. An unanswered question keeps its page for good, and nothing
  may be asked after it (`usr/lib/vcmail`).
- **The font.** AURORA.md 3 has one source, Cornucopia, baked at build time, for Aurora, for a kernel sink and for Halls.
- **The kernel's window for device memory** has 1024 pages, 4 MiB, and going past it is an extinction (`mmu_map_mmio`). 1920 x 1080 at
  16 bits takes 1013 of them.

## 3. Who draws

| | shows | dies with | costs |
|---|---|---|---|
| **A. the kernel, from the record** | all of it, from the first line on, an extinction too | the machine | a question to the firmware, a small font, a map, about 400 lines |
| B. a program over the span | what programs print, and what they are given | user space | a call that hands out the kernel's record, and the span |
| C. Aurora over the span | a session | user space | the scanout half of a display server; Astra's panel driver gives the same later |

**A it is (vote 55).** A first start fails before user space, or by ending it, and B and C are dark exactly then. C is the way for a
session on a monitor and not in the way of A: it takes the display over (6).

## 4. What the kernel does

**One phase, once, on the boot CPU,** after its own map is in force and the console is chosen, before `phys_init`, interrupts off,
nobody else running: a few questions, each with an end in time. So there is one user of the mailbox at any time, by order and not by a
lock. Once the owner may run, the kernel asks nothing, changes nothing and gives no picture back.
- **The page of the questions** is a page of the kernel's own image, nothing else in it, never given to `phys_init`. The firmware does not
  see the CPU's caches: cleaned before it is sent, thrown out of the cache before it is read. The rules are `vcmail`'s: the address and the
  channel of the answer have to be ours, the frame has to be whole, and there is one more look at the end of the time.
- Only on a board whose tree has `raspberrypi,bcm2835-firmware` and its mailbox, the nodes checked as `usr/warden/src/board.rs` does.
- Only when the card's boot settings ask for it: `thylacine.log-screen=firmware` in the card's `cmdline.txt`, off without it (Astra, Yap 1824 and 1892). The rule is
  `dtb_bootargs_number`'s: the name stands there once, as the beginning of a whole word, inside the 4095 bytes that joey reads too, and the word is this one to its end. Another value, the name twice
  (alike or not, in either order), a word that the end of the read may have cut: off, and one line says so without the text that was given. `dtb_bootargs_count` does not do for it: it counts one exact word,
  so `firmware` beside another value would be one.
- **First three questions that change nothing, each by itself:** how many displays, which one (its id), and the firmware's own memory
  (`0x00040013`, `0x00040016`, `0x00010006`). Not in one message with the picture's: there the firmware does all Sets first and
  answers the Gets behind them. Nothing there: said, and over. A size (`0x00040003`) proves neither a monitor nor that it scales.
  **The count is not a connector.** The unit has HDMI0 on its socket, HDMI1 on nothing, and the panel on DSI1, which firmware is
  expected not to know; nobody has measured that. More than one display, or a default that cannot be told to be HDMI0 by its id
  (`0x00040016`): no drawing, and the reason is said.
- Then a picture of **1280 x 720 at 16 bits**, whatever the monitor has: 1.76 MiB, 450 pages, and the firmware scales it.
  (Seen on the unit: its start picture is a small one made large. Not seen: that it does so for one that was asked for, and no source we
  read says it in words.) 160 columns and 45 lines of 8 x 16.
- An answer may be waited for 3 s, as `vcmail` does. Three ends, and they are not alike (Astra):
  - **Never sent** (no mailbox, no room in it): the page is ours still, the owner may ask later.
  - **A whole answer that says no screen,** or does not know the display's tags: the same. The mailbox works.
  - **Sent, and no answer or one that does not match:** the firmware may write that page at any time later. The page is its for good,
    nobody asks again, no second user, and the kernel says so. The kernel refuses every map that touches the page of the mailbox's
    registers, whoever asks and by whatever name of the tree (VCHIQ and the USB firmware's node lead there too, and a wide grant covers
    it); an owner that is not started would not be enough. No card is used in that start, for the owner cannot ask.
    Whether the owner's own question would have failed too is not known, and no reason for this rule.

**The answer is not trusted before it is checked.**
- Each tag answered, with exactly its length. Both sizes (physical and virtual) as asked, the offset 0, depth and the order of colours as
  asked. An alignment that the firmware does not take gives back the picture that was there before, so an address alone says nothing.
- Pitch at least a line; pitch times 720, without a wrap, inside the size.
- **The address is translated, not cut (Astra, Yap 1830).** Other drivers take the top two bits off. On this chip that makes RAM of a
  register's address: 0x7e400000 is the HVS (0xfe400000 for us), and without its top bits it is 0x3e400000, in the firmware's gap and clear of all else.
  So the whole span has to lie in the one window of `/soc`'s `dma-ranges` that leads to RAM (0xc0000000, 1 GiB, checked for its own length first), and
  is translated by it. What begins below 0x7c000000 and crosses it is refused like the rest.
- **Open: an address that is physical already.** The firmware names its own memory so (`0x00010006`), and it may name the picture so. If a source or the unit
  shows it, that is a second form, by itself: below the end of the first GiB, unchanged, every other check as above. Until then it stays dark.
- The span, rounded out to whole pages, lies inside the memory that the firmware named as its own, and that answer is checked by itself:
  no wrap, inside the first GiB, and none of the tree's RAM in it. "Outside RAM" alone would not do: registers are outside RAM too.
- **It touches no page that the tree reserves or calls no-map.** The unit's tree has two such pages, with records in them, inside the gap
  that is the firmware's. An overlap with a page's last byte is one.
- **A picture that fails a check, or finds no room in the map, is given back in the same phase** (Astra, Yap 1831), for the firmware would go on
  showing whatever lies there. Only behind a whole answer to our own Set and Allocate, with a new question (`0x00048001`, no value, its answered
  bit and length 0 looked at), and never with the address that failed. It has no handle: it ends the picture that is there, which may be the
  firmware's own first one, so a start can lose its splash. Nothing is given back behind a preflight, a question never sent, or a lost one.
- **When nobody can say what the monitor shows, the start ends there** (Astra, Yap 1833): the question for the picture was sent and has no good answer, or
  a refused picture was not surely given back. The firmware may then be showing memory of ours. To go on without the card is not enough, for the kernel has
  secrets of its own (the stack's guard, the seeds). So: an extinction that says why, before `phys_init`, no user space, nothing more asked of the mailbox.
  It cannot take back what was shown already. It costs little: such a start would have neither a picture nor a card. The three preflight questions
  allocate nothing, so one of them lost is the case above, and the start goes on without the card.

**The map** is Normal non-cacheable, never executable, by a call of its own beside `mmu_map_mmio`, and its room is asked for before it is
taken, with what the board's later maps need left over: too little is "no screen", not an extinction. The span is reserved, so that no
driver can be granted it.

**The painter reads, and has no writer's lock.** `uart_putc` is called with any lock held, from any context. It does not learn
that there is a screen. The painter remembers up to where it has read. It keeps the cells in memory, draws those that changed, and
never reads the picture back.

**It cannot read the record as it stands (Astra, Yap 1822).** `keep()` moves `written` first and copies the text behind that, so a
reader that goes by `written` takes places that nobody has filled yet, or that the next lap is filling. No order of loads
helps: the counter says what was given out, not what is there. So the painter has a ring of its own, 8192 places of 32 bits, more
than a screen of 7200 cells, and `keep()` writes into both:
- A place is one aligned atomic store of the character with the lap it belongs to, **plus one** (24 bits): 0 is "nobody has written here",
  which is what BSS says. It is there whole or not at all, and says itself which of the bytes ever printed it is. Nothing has to be
  published in an order, by one writer or by eight.
- **It ends before a lap's number comes again.** The first byte with no number is the one at (2^24 - 1) x 8192 = 2^37 - 8192: the last lap
  is one short, because 0 is taken. From there a writer that is late would look like one that is right. The mirror goes off for good then,
  for writers, reader and extinction alike, and each byte of a longer piece is asked by itself, for a piece can lie across that place. The
  record goes on.
- **It begins with what was printed before it.** Until the card's settings are read and the picture is there nothing goes into the ring. Then,
  still on the only CPU, the record's text is copied once, with its places and a mark if its beginning is lost already, and only then the
  flag is set.
- One pass of the reader looks at `written` once and goes from its position to there, never further back than 8192, and never backwards. So
  a pass ends under any stream of writers. The lap it expects: draw. An older one or 0: not there yet, stop, and look again at the next
  turn. A newer one: overtaken; what is lost is counted, and it goes on forward from the look at `written`, not from an older one.
- A writer that stands between the counter and its store, or is late by a lap and stores over a newer character, leaves an old lap for good.
  After a second the painter counts it as lost, draws a mark in its place and goes on. **At an extinction nobody is waited for: the
  mark at once.** After any gap the reader of escape sequences starts anew.
- The record keeps its format; what reads it from a dead board's memory reads what it did.

- Before threads: called at a few places of `boot_main`, on the only CPU.
- After: a kernel thread that looks ten times a second and draws when `written` moved **or a hole is open**. A producer can take the last
  places, the painter stop at them, and the text come with nothing printed after it: by the counter alone the last words would never be
  drawn. For the same reason a hole's second runs out without a new byte. Behind by more than the ring: it says how much is missing.
- **An extinction has 12 lines of its own at the bottom, and the painter never draws there** (Astra, Yap 1825). The painter may be in the
  middle of a pass on another CPU, and nobody can wait for it: over the same lines its late strokes would lie on the last words. The first
  line is a label that neither scrolls nor can be printed over (6), 32 are the log's, and the strip is empty until it is needed.
  The dying CPU, behind the banner and the dump on the wire, draws the last words there, with nothing taken from the painter's state. A fault in there finds the message already out. With the MMU off there is
  no map of the picture, and nothing is drawn.
- **What the 12 lines have to show is why and where** (from a real dump of a board's kernel, 2026-12-30). A dump has 32 lines, or 47 with the registers' values, and its first 12 end before the backtrace. So the lines are two columns, from
  the banner on, without the values of x0 to x28: the message, the syndrome, the addresses, then the backtrace. The wire gets the whole dump in its order, which has what cannot fault first.
- **The painter may die with that CPU:** before threads it is that CPU, and a thread that sleeps is woken by the clock of one CPU. What was printed since its last turn would never be seen, and that is what stood right before the
  end. So the dying CPU, behind the last words, brings the log up to the banner and no further, for the dump would push that out. It tries once to be the painter and waits for nobody. A painter that lives goes on, and the log gets the dump as well.
- Escape sequences are dropped, a character outside ASCII is a box. No VT: this is a log.

## 5. What it must not change

- `EXTINCTION:` and the banner on the wire, byte for byte, and their order. The screen comes behind.
- A machine without that firmware, or whose card does not ask: `keep()` looks at one flag more, and that is all.
- The kernel's stack at the deepest path: the painter runs on its own thread, and at an extinction on the dying CPU's (check).

## 6. Who else wants the display

- **I-27.** The screen shows programs' text, so a program can draw a prompt on it. Nobody may ever be asked for a secret there, and the
  first line, which no output reaches, says for good that it is a copy of the console.
  Passphrases are not echoed, so they are not in the record. **A recovery phrase is:** `founding` and `login` print it, and a phrase typed at `!recover` is echoed.
  They take it from the screen when it is written down, by erasing all of it (`ESC [ 2 J`, `ESC [ 3 J`), and the log on the monitor obeys that, and a terminal's reset. Until then
  the phrase is there to read, as on a terminal at the wire. An erasure that is among bytes that went missing is not obeyed.
- **It shows what programs print** to who stands before it, as the wire does. On a machine with people's data that has to be a choice
  (9, point 2).
- **Nobody else, until the machine is reset** (Astra, Yap 1826). While the kernel may draw, it holds every display block that the tree has: the
  HVS with its list memory, all pixel valves, both DSI, both HDMI with what stands beside them (clock and reset, interrupts, colour
  conversion, DDC, metadata), and the picture. Each range of the tree is translated and rounded to whole pages before it is compared with a
  driver's wish, for several share a page. No drawing asked for: nothing is held.
- **A handover to a display driver is a design of its own, not this one.** The end of the drawing does not end the firmware's: it goes on
  reading the picture's memory. It would take the display's owner, proof that no read is on its way, a dark screen, and only then the memory.
  For then: the panel is expected on DSI1 (0xfe700000) behind PV1 (0xfe207000), HDMI0 on PV2 (0xfe20a000) and output 4 of the same HVS, so
  other pixel valves do not make them independent; PV1 and PV4 share an interrupt. No grant is decided.
- **The kernel's question sets nothing beside the picture:** no tag that changes a clock, a power domain or the monitor's mode.
- **A display that the tree does not place whole gets no picture,** for what has no place cannot be held.
- **The mailbox itself is not held while there is a picture:** its owner asks for the card's slot over it, and the firmware would take a picture back from whoever asks. Two things
  outside the kernel keep that away: the Warden gives the page to nobody but the owner, and the owner has one fixed question, with none of the display's tags (a test of its own says so).

## 7. How it is tested before a board sees it

- **On the host:** the question and the checks of the answer with a mailbox of our own (each tag refused, short, wrong, late; spans that
  touch RAM, wrap, or are too small; the HVS's address, which cut would be RAM; one that crosses into the registers; the giving back, in its order and with each of
  its ends, and that nothing goes on behind a picture nobody can vouch for), the cells against a picture in memory, planted faults.
  `arch/arm64/fwscreen.c` itself with a page that is once in a cache and once in memory, of which the firmware sees the second (`tools/test-fwscreen.py`): no emulator has that difference.
- **QEMU's `raspi4b`** has a graphic console: the picture is dumped and read back as text. It has not all the tags: 10.0.11 counts one display,
  does not know the display's id, calls an unknown tag answered, with length 0, and gives nothing back when it is told to. Its picture's memory lies elsewhere than the unit's. What
  it needs beside the rules above is in a kernel for tests alone; no rule for the board is made weaker for it. That is `THYLACINE_FAULT_TEST=screen_of_qemu`, two answers changed behind QEMU's back, and
  `tools/board-boots.py --screen` starts eight such boards. Of five it reads the picture back, letter by letter: a start that ends by itself, early or late, by a fault, by one more fault behind the banner and by one too many. The other three
  have none, and what they print on the wire is judged: a question that is lost, a picture nobody can vouch for, and one given back.
- **The setting, on the host and in the suite:** the word once; absent; another value; the word twice alike; the word and another value in both orders; the name inside another word's value; longer and shorter by a
  character; cut by the end of the read. Only the first draws.
- **The kernel's suite:** the painter behind a ring that runs away, places never
  written, a writer stopped between the counter and its store, one late by a lap, a pass under writers that never stop, the last lap (the
  counter seeded, and one piece that lies across its end), a hole that is filled with nothing printed after it, one that never is, the
  text from before the mirror, an extinction with the painter in the middle of a line
  (`tools/test-fault.sh`).
- What only the board can show: that the CM4's firmware gives a picture at all with our `config.txt`, that it scales, and colours.

## 8. The look at the unit, 2026-12-30

The unit's ordinary Linux card; a monitor on the HDMI socket (operator), then a capture stick there and a film of the start (Leda).

| | |
|---|---|
| Is there a picture before Linux takes the display? | **Yes, on HDMI, and none on the panel.** The firmware's start picture, a square of blended colours, stood for 6.4 s on this film. It is a small picture made as high as the screen. |
| Which socket, and does `config.txt` say anything for it? | Linux calls it HDMI-A-1, connected; HDMI-A-2 is not. The file has the overlays `vc4-kms-v3d`, `-pi4` and `-pi5` and `max_framebuffers=2`, and no line that names HDMI, the splash or a mode. |
| Does a capture stick keep up? | **Yes**: full HD, 30 pictures a second, the firmware's first picture is on the film, and text about 16 lines high is sharp. A start of ours can be recorded and read. |
| How long is a screen dark in a good start? | Linux: 4.5 s behind the firmware's picture, and 7.2 s before its desktop. Some dark seconds say nothing. |

**What it does not show:** that this firmware does the same with our `config.txt`, that it gives a picture to a program that asks, and that it scales that one. The first start shows it.

Nothing was asked of the firmware from Linux (Astra, Yap 1831): the split of the memory follows `config.txt`, so an answer there does not hold for our start, and the count of displays says nothing once
Linux has them. Each start of ours asks anew and holds the answer against its own tree.

**In the first `config.txt`: `max_framebuffers=2`,** as the unit's own file has it and whatever overlays are loaded (Astra, Yap 1892). The vendor's page calls it the most framebuffers that firmware makes: 0 makes
none, a Raspberry Pi 4's configuration has 2 by default (it does not name the CM4), and they "will only be created when an attached device is actually detected". So 2 is a ceiling and no sign of two displays, and nobody sets it to 1
to make the count of displays come out right. Nothing shows that the line is needed, or that the start picture or a picture asked for hangs on it. The page says of these options that they are for the firmware's own graphics and not supported any more.

**Not in the first `config.txt`** (Astra): `display_default_lcd=0`, which is for a Raspberry Pi touch display that was detected, and `hdmi_force_hotplug=1`, which makes up a monitor, so that a count of displays
says nothing. The monitor is attached before the start. `hdmi_force_hotplug:0=1` only in a separate diagnostic, asked for, once the detection has been seen to fail.

## 8b. The first start of our kernel on the unit, 2026-12-30T23:17Z

76955c6b7 with the word on the card, a capture stick on the HDMI socket, a film from before the unit was switched on. What the film says of what nobody could know before:

| | |
|---|---|
| Does this firmware give a picture to a kernel that asks? | **Yes.** With `start4.elf` of raspberrypi/firmware 9e4cd2592a, `gpu_mem=76` and `max_framebuffers=2`. |
| Does it scale 1280 x 720? | **Yes**, by 1.366 on 1920 x 1080, and it leaves a black border of 85 columns and 48 lines around it (its overscan; our `config.txt` says nothing of that). Every line can be read. |
| Are the colours in the order that we wrote them? | **Yes.** The bar is (31, 59, 86) on the film and (32, 60, 87) in the rehearsal's picture. |
| Is the start itself on the film? | **Not its beginning.** The stick gave its first picture when 31 lines stood there and the oldest had left the screen already. The firmware's own picture is not on it either. |

The last line stood there for the minutes that the film goes on, and no line is missing between the first that can be read and the last.

## 9. What the operator decided

On 2026-12-30, each as recommended. Refused: a program draws; the text whenever a monitor is connected; a start that always goes on, without the card.

1. **Who draws (vote 55):** the kernel, from its own record of what was printed (A in 3). Once it has a picture it keeps the display hardware until the machine is reset, so **in such a start the unit's own panel stays dark**: its driver
   gets nothing (6).
2. **When (vote 56):** only when the card's boot settings ask for it, off by default. Whoever sees the monitor, or has a capture stick on the socket, sees all of it: what was printed before the picture was there, what programs print, and
   the last words of a crash. No question for a secret on it may be believed (6). To be rid of it: take the word out of `cmdline.txt` and start again.
3. **What a silent firmware costs, with that setting on (vote 57).** A lost preflight question: that start goes on without the card, and this can happen with nothing on the monitor. A lost question for the picture, or a refused picture
   that was not surely given back: that start ends, because the monitor may then be showing memory of ours. A refused picture can take the firmware's own one away.

## Sources read

Linux's `bcm2711.dtsi` and `vc4_crtc.c` (Astra), the vendor's page on the old config.txt options (raspberrypi.com, "Legacy config.txt options"; read by both); firmware wiki "Mailbox property interface"; Linux `bcm2708_fb.c` (rpi-6.6.y); FreeBSD `bcm2835_fbd.c`; U-Boot `bcm2835.c`; Zephyr
`display_rpi_bcm2711_fb.c`; QEMU 10.0 `bcm2835_property.c`, `bcm2835_fb.c`. Facts, no code. No driver of these checks the span; all
trust the firmware. No source found says what firmware does when `vc4-kms-v3d` is not loaded.

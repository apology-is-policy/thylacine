# A disk for a board: the SD card

2026-12-28 (leda), approved by the operator the same day (section 10). Steps 1 to 5 of section 9 are built: the card's driver (`usr/lib/sdhci`), the card's
server (`usr/cardfs`), joey's two words and two files, and stratumd's `--device-fd`. On QEMU's Raspberry Pi 4 the machine starts from a card (section 8). On the uConsole itself two
programs have used a real card from RAM, one that only reads (2026-12-31) and one that writes listed places (2027-01-01, section 13). No pool has been on a real card yet (section 14).

The first board is ClockworkPi's uConsole with a Compute Module 4 (docs/BOARD-MEMORY-DESIGN.md). The facts about it come from Astra's review of
that machine. This is the design for S1 to S3 of its storage part.

## 1. What is missing

The firmware loads the kernel and the ramfs from the card by itself, so a board starts without a driver of ours. Then joey wants two disks: the
system's, which is read only, and the pool with everybody's files (docs/SYSTEM-DISK-DESIGN.md). Without them there is no login.

On QEMU each stratumd drives a virtio disk of its own, inside its process (Stratum, `src/block/bdev_thylacine.c`). A card is one device with one set
of registers and one interrupt, and both disks lie on it. Two processes cannot both drive it.

## 2. One process has the card, and each disk is a file of it

The card belongs to one program, the card server. It is a driver like any other: the Warden starts it when the device tree has a card controller,
with that controller's registers, its interrupt and a bounded amount of memory for devices, and nothing else (I-34). It serves the partitions as
files over 9P, as Plan 9's `sd(3)` does and as docs/MENAGERIE.md section 6 has it for drivers (`/dev/mmc0`).

A stratumd is given one of these files, open, when it is born. It reads and writes it with `pread`, `pwrite` and `fsync`. For that Stratum needs no new
client: its file backend (`src/block/posix.c`) does this already, for images on Linux and on the Mac, and it can take a file that somebody else has opened
(`claimed_fd`). It is left out of our build because our C library had no positioned I/O when it was written. It has now. What has to change there: the
backend is chosen for a file that was open at birth and never falls back to a path; a descriptor that is no regular file, has another size than
the partition, the wrong access mode or `O_APPEND` is refused before anything is read; and `fcntl`, `fstat`, short transfers, EINTR and the last sector beyond 4 GiB are tried on Thylacine.

So there is **no new protocol between the two**. What crosses is 9P2000.L as every file server here speaks it: Tread, Twrite, Tfsync, Tgetattr. A long transfer goes in pieces of at most one
message, and the kernel's client cuts it at the message's size. So the server names a size that holds a Twrite's head and whole pages (124 KiB of data). With a round number each piece would end
inside a sector, which is then read first and written twice.

**The kernel must not cache these files.** It begins to when a server answers one Twalkgetattr, on any mount (`dev9p.c`, the `cacheable` latch), and then it would read on from its
memory after the card is gone. So the server answers that extension ENOSYS, as netd does. A test reads a sector, ends the server, and reads the same sector again: it has to fail.

What was looked at instead:

| Way | Why not |
|---|---|
| A block protocol of our own over a private channel | It would have offset, length, data, flush, size and errors. 9P has all of them, and its client in the kernel has been reviewed many times. Ours would be new on both sides |
| Rings in shared memory (Loom, Weft) | They save copies. A card in this slot moves at most 25 MB/s at 3.3 V (50 MHz, four lines), so there is nothing to save yet. It can come later behind the same files, when a measurement asks for it |
| A card driver inside stratumd, one pool for everything | One server, but the system's files and the people's would be in one pool again, which SYSTEM-DISK-DESIGN has just ended, and a program that parses a file system would hold the device |
| Two drivers that take turns | One queue, one reset, one interrupt: each would have to undo what the other one left |

It costs two more switches for each request. Section 8 says how that is measured.

## 3. Who may open what

- joey connects to the server once, before the root is there, opens the two files and hands each of them to its stratumd at birth (I-4). Then it drops
  the connection's root, the connection, and its own two handles; each stratumd is born with one file and not with the other's. The server asks the kernel who its client is and takes
  only the first program (pid 1), once. The name stays in `/srv` as long as the server lives, and whoever opens it later waits five seconds for nobody.
  It is posted as a byte service (`DMSRVBYTE`): joey attaches to it itself, and the server's reads wait for the next bytes. The kernel's 9P kind attaches at the open and its reads do not wait.
- joey looks at both before it starts either: the two words, the table, the ramfs's version. The system's stratumd starts first, and the pool's when the system disk has been
  compared, on every machine: a pool that has a server is written to (it notes who has it open), and beside a system disk that is refused it may be somebody else's. A test with an old system disk and a good pool wants not one write.
- The system's file is opened for reading alone. The kernel refuses a write through that handle, whatever the stratumd that has it does (I-6). `--read-only`
  stays as well, but nothing rests on it. The server refuses writes to that partition too, and on both files every change of size, every creation and every truncation.
- Each file is open once at a time. A write that would reach past its end is refused whole.
- A stratumd on a board gets no `CAP_HW_CREATE` and names no device. That is less than it has on QEMU today.
- The server knows the names of two disks, `2` and `3`, and one more, `health`, that can only be read (section 13; vote 66). It lists none of them. The firmware's partition has none, so nothing here can write what the board starts from. Updating it is a design of its own.
- A card that takes no writes (it can say so of itself, and worn cards do) has a pool that nobody can open for writing: EROFS at the open, and a sentence at the start.
- The server is trusted. It sees the whole card, the firmware's partition with it, and as long as the pool's key lies in the boot files there, it could read the pool. What it cannot do is change
  a block of a pool without Stratum noticing (I-14). A key that does not lie beside its pool is INSTALLER section 7's matter.

Each file begins at its partition's first byte and ends at its last. An offset or a length that leaves it is refused before a command goes to the card, with the
sums done so that they cannot wrap. A partition table whose entries overlap, or leave the card, is refused as a whole.

## 4. Which file is which

Whoever makes the machine says so on the kernel's command line, as today:

    thylacine.system-disk=card/2 thylacine.pool-disk=card/3

A plain number goes on to mean a virtio slot. There is no guessing: one word without the other, one of each kind, the two swapped, two words that name one file, or a file that is not there
end the start with a sentence. So does a pool without a system disk: the older arrangement, everything in the pool, is not looked for on a card.

A word that names no place at all (`3x`, `sd/3`, nothing) ends the start too, on every machine: taken for a missing word, it would have the pool searched for from the highest slot down.

Joey and the Warden read the same line, and must see the same words in it: the one starts the server that the other then needs. A word is what lies between blanks (space,
tab, line feed, form feed, carriage return, NUL), so `xthylacine.system-disk=card/2` is not one of the two; and a disk that is named twice, a slot or a place on a card, ends the start, also
when both say the same.

The table has one form, agreed with Astra for the test images:

| Entry | What | Type | |
|---|---|---|---|
| 1 | the firmware's files, FAT32 with LBA | 0x0c | checked, not served |
| 2 | system | 0x39 | served, never written |
| 3 | personal | 0x39 | served |
| 4 | empty | all 16 bytes zero | |

In this order on the card too, without overlap, all within the card. Anything else is refused as a whole. The place says which is which. **What is in the partitions has to say it as well.** Each of the two has a key
of its own in the ramfs, so two disks that are swapped do not open. The build gives each a seed of its own too, and with it an identity. Both disks **and** both keys swapped would open. That is
noticed by what they say of themselves: the pool's `/thylacine-version` has a line more than the system's disk's, and joey compares the text of whatever is in the system's
place before it starts the pool's server. One key for both places is refused too (SYSTEM-DISK-DESIGN 4).

## 5. When a write is on the card

- The server answers a Twrite when the card has taken the data **and** has finished programming it: the busy line is released and the card's status says
  that it is ready and has no error. So nothing that was answered is still on its way, and after the last answer the power may go.
- A card may have a cache of its own (SD 6.0, eMMC). It is off until a host turns it on, and we do not. So a Tfsync has nothing to flush. It asks for the card's
  status and answers with that. But the slot keeps its power when the machine starts anew, and Linux turns the cache on, so it may be on when we come. A card that has the registers for it (CMD48,
  function code 2, byte 260) is therefore asked at the start, and one whose cache is on is not taken: its power has to go, so it has to be taken out, and the machine says so. One that says that it has those registers and does not
  give them may have it on, and is not taken either; Linux does the same.
- What the card really does with its promise cannot be seen from here. Some cards lie. That wants power cuts on a card that may be lost (section 8).
- Writes are not ordered between two flushes, and Stratum does not count on it. A flush speaks for every write that was answered before it was asked for; the server does one thing after the other,
  so there is no other kind.
- **A write that failed is not forgotten.** From then on Tfsync fails until the machine starts anew, and so it does after a Tfsync that failed. A card tells of an error once, and a later flush that
  succeeds would cover it.
- Stratum writes lengths that are no multiple of 512 bytes, for an extent has its tag at the end. The server reads the last sector, puts the new bytes in and writes it
  back, and the first one as well where a request begins inside it: 9P cuts long requests where it likes. It has one queue, so nobody comes in between. `bdev_thylacine.c` does the same today, and it once was a bug there: the rest of the sector was zeroed.

## 6. What goes wrong

- **A command fails on its way**: no answer, a wrong checksum, a block that never comes. The controller is reset, the card is asked where it stands, and when it is ready the same
  is done again, three times in all. That goes for a write as well: the same blocks written twice are the same blocks, however many of them came over before. After that the request is
  answered with EIO. Every wait has an end, and a request has one too: after 30 s it is not waited for any longer and not tried again, however well each of its blocks comes and however many transfers it is made of. Then the
  card is brought back, for at most some seconds more. The start has an end as well: 8.5 s for both tries, for whoever waits for the server ends it after 10, and then nobody hears why. A card that is slow
  is named on the console, when a request takes 2 s and then whenever one takes twice as long as any before. So is one that needs its second or third try: good bytes do not show that, so what was
  good only with help is counted (a try that was done again, a read that the controller had not ended, a spoiled command behind good blocks), and the console hears of the first, of each doubling, and when the client goes of all of it in one line:
  the pace, whether the card is held back at one line and 25 MHz, how many requests never got good, and how many did only with help. That line begins with `NOT CLEAN`, or says `no request had to be repeated` when there was nothing of the kind.
- **The card says of itself that something went wrong** (its status has an error that is not about a command's checksum), in the answer to a write, at its end, in the status after it, or while
  it is brought back from another fault. A write is not tried again then, for the error can be about any sector, and a second write that goes well would hide it. It is answered with EIO. For a read
  the error is about that read, since whatever was before it was over and without one, and a read is tried again. What the card finds while it sends the data of a read stands in its next answer and nowhere else, so a read
  asks for the status as well before it is over. Otherwise an error of a read would be taken for the next write's, and no flush would say yes from then on.
- **Whose word it is.** Bits 22 (ILLEGAL_COMMAND) and 23 (COM_CRC_ERROR) of the card's status are the wire's: the command was not taken, so nothing of it was done. All other errors in it are the card's.
  A card says an error once, so each of its answers is read before the controller is reset, also when the driver comes late and finds the answer together with an error of the data. An answer that
  the controller calls spoiled is not believed. What stood in it nobody knows; the whole write is done again then and asked about again, and more than that cannot be done.
- **The end of a long write** is a CMD12 that the driver sends itself, for what went wrong with one of the blocks stands in the answer to that and nowhere else. A long read is ended by the controller,
  asked or not, and the standard names the place where the answer to that is kept. Nobody has seen yet that this chip keeps it there, so nothing rests on it: what the card found it says in its next answer.
- **A read whose blocks have all come is good**, whatever the card says about the end of it. If it is still sending after a millisecond, the controller's CMD12 never came to it, and it gets one from the driver.
  If it says that a CMD12 did not fit (bits 22 and 23), the controller had sent one too many. If it looked past its last sector (OUT_OF_RANGE), it has sent what was asked for before. None of the three is about the
  blocks, and a chip that did one of them each time would otherwise leave no read of more than one sector. What the card found in the data (bits 19 to 21 and the others) is an error.
  The status is asked for while the controller's own CMD12 may still be on its way. OpenBSD does the same after every read on this controller (`sdhc.c`, `sdmmc_mem.c`), so it is expected to go well; the first long
  read on the board shows it.
- **A card that looks past its last sector** says OUT_OF_RANGE at the end of a long transfer that ends there. The range was checked before, so at the end of such a write, and only there, it is no error.
  A single sector is not told to stop, so there it is one.
- **A request is called off** (Tflush, because its thread was killed). What has gone to the card is finished first. The answer to the Tflush comes after that, so the tag is not used again before.
- **The card is taken out, or stops answering.** The request under way gets EIO, and the server ends behind that answer, so every later one fails too, for good. A card that is put in later is not taken for the old one,
  even in the same slot: it has not been started, and does not answer. Where the controller sees its slot, the card counts as taken out from the moment it says so, even when the same
  moment brings the end of a transfer, and nothing is asked of whatever is there after that. The device tree says whether it sees it (`broken-cd`); a line that means nothing is not listened to. The driver knows both kinds; the
  server takes every slot for one that does not see, until the Warden has a word for the other. On the uConsole the slot hangs on a supply that cannot be switched, so there is no last resort by cutting its power either.
  Neither disk comes back, so the server does not go on as if they could: whoever asked gets the answer, the console gets why and the last line, and the server ends with an error. From there it is the next point.
- **The server dies.** Both files are dead and so are both pools. It is not started again behind their backs: the Warden names it in the log, the machine says what
  happened, and a restart is what helps. Stratum never overwrites what it has committed, so what was synced is there afterwards. Starting it again under a
  living system is a later step, and wants the clients' side first.
- **Memory.** After it says READY the server allocates nothing, and nothing of it is still to come: the kernel gives a program its pages when they are touched first, so it has all of them before
  (`memory::have_own`: its code, its buffers and its stack; the other thread is made with its whole stack). Without room for them it says so and does not start. Its program lies in the ramfs. So it never waits for the disk that it serves, and does not end on the day on which memory is short.

## 7. The controller

The CM4's `brcm,bcm2711-emmc2` is an SDHCI controller of version 3 with peculiarities. Only facts are taken from the Linux drivers, no code.

- Registers are written 32 bits at a time. The block size and count and the transfer mode are held back and written together with the command.
- Its input clock is CPRMAN's channel 51, which the firmware has set up. The board's service (Astra's) reads the rate and hands it to the server when it is started, for clocks, supplies and
  the mailbox are not the server's. It changes none of them. For identification 200 to 400 kHz: at 100 kHz this chip can hang.
- 3.3 V only, no switch to 1.8 V (CMD11) and no UHS modes. The slot's power cannot be cut here, so a card that has been switched stays at 1.8 V until the machine is
  without power. The board's service reads the voltage line too. If it says 1.8 V, or its state cannot be known, the server does not start, and the machine says that it needs a cold start. A rate below 200 kHz or above what the divider can bring down is refused before anything is written to the controller.
- The card is asked as well (2026-12-31, reviewed with Astra). Its answer to CMD6 lists its bus modes in function group 1 (bits 415 to 400; SD Physical Layer Simplified 9.00, 4.3.10). SDR50, SDR104 and DDR50 stand there while its signals are at 1.8 V and not at 3.3 V; Linux finds a card
  that kept its 1.8 V over a restart in the same way (`mmc_sd_card_using_v18`). So the driver asks right behind CMD7, with the slow clock, over one line and before a sector is read, in each of its two tries. Only 0x8001 and 0x8003 are good, and always the same one. Anything else, or no answer, ends
  the start without another try, and the sentence says to take the card out, for a restart does not cut its power. The price: one spoiled answer at this place costs a good card its start, where one at any other place is made good by the second try. (That is so with one interval for all, as in start 2. With the pool's word of section 11 a start has no second try behind the slow clock, so there one spoiled answer at any of its thirteen commands behind it costs the start: the look at the card's registers and its switch. Only the last look at the first sector is repeated in place. No disk then, and nothing is written. It is kept so: the way back would wake the card at a clock that nobody bounds.) Whatever a start fails with once it drives the controller, the card has no clock behind it, also when it never came to the question. (A controller that is not driven here, or hangs in its reset, is left as it is, and so is one whose input no divider fits: that is refused before a register is written, and a clock of the firmware's stays.) What it is worth: a card that names none of these modes is not at 1.8 V now, by its own word, so nobody has switched it since its power came. It is no measurement. And it comes behind the identification, which a card in the wrong state gets at 3.3 V and at 200 to 400 kHz:
  that it bears those commands stays an assumption (what speaks for it is in section 11). They are ten or so, and two that are repeated: whether it is up, every 10 ms for 2 s at most, and behind CMD7 whether it is ready, without a pause for 5 s at most. A usual card says so within its first three answers, and one that takes all the time gets some ten thousand commands. All of it comes twice if an answer is spoiled on the way.
- Four data lines if the card has them (it says so in its SCR), and High Speed at 50 MHz if CMD6 offers it. If a start with them fails on the way, or the first sector then reads
  otherwise, all is started once more with one line at 25 MHz, and the server says what went wrong. Slow is better than no disk. Where the input clock may leave its two bounds (step 3, section 11) that holds only for a start that has not left the slow clock yet.
- First by polling and one block at a time. Then the interrupt, many blocks with CMD23 or CMD12, and ADMA2 out of the memory for devices. Each step has to give
  the same bytes as the one before it.
- Its interrupt line, 158, is shared with the controller of the WiFi. Until section 21 of BOARD-MEMORY-DESIGN is built, the server has the line and the other
  controller's interrupts stay off.
- An eMMC module instead of a card is another start sequence and eight lines. It is left out until there is such a machine.

The driver is a library without any system call: it is given registers, a clock and buffers. So the same code runs in the host tests, on QEMU and on the board.

## 8. How it is seen without a board

1. **On the host**: a card and a controller that are made up, with every fault of section 6 at every step: no answer, a wrong checksum, an error in the middle of many
   blocks, busy for ever, a card that goes away, a status that lies. Planted faults in the driver have to turn it red.
2. **QEMU's `raspi4b`** has the controller at its place, but its card slot is not wired to it: `-drive if=sd` puts the card on the first controller (0xfe300000) or on the
   old host, as the GPIO says, and never on this one (QEMU 11.1.3, `hw/gpio/bcm2838_gpio.c`). The first start seen, on 2026-12-28, ended with "no card answers", and that was
   true. The card is given to the controller by name: `-drive if=none,id=card,format=raw,file=...` and `-device sd-card,drive=card,bus=/generic-sdhci/sd-bus` (both controllers
   have that name, and the one made last is found; seen in the state registers of QEMU 10.0.11, bit 16). With the uConsole's own tree this is the whole way: firmware's memory map, Warden, card server, two stratumds, login.
   It has no HVF: a start takes about 11 minutes to the login on a Raspberry Pi 400. Seen there on 2026-12-28 with two starts from one card: the login, an
   orderly end with the power off 1.8 s after the request, and in the second start a line that the first had written and never synced.
   (Until 2026-12-31 this said 40,000,000 bytes read too. They were those of `/bin`, which lies in memory: QEMU's log has 0.02 MB from the card meanwhile. So `last` reads `/goroot/bin`
   now, and counts what the card gives. The first such start, the same day: 40,000,000 bytes in 102 s on the emulated processor, 44.5 MB from the card, the server with 174 pages before and behind.)
3. **QEMU's `virt`** takes `-device sdhci-pci -device sd-card`: the same registers behind PCI, and fast on the Mac. The Warden sees only virtio functions
   today, so this asks for a second kind of PCI function in `/hw/pci`. It is worth it if step 2 proves too slow to work with.
4. **Measured there**: a login and a build with the pool on a virtio disk directly, and on a file of the server. That is the price of the two switches.

Only the board shows: real cards and their timing, the caches, the power, and whether synced data survives a cut.

## 9. Order

1. Stratum: the file backend in our build, and an argument that names a file which was open at birth. Seen on QEMU with a pool that lies in a file.
2. The driver's library and its host tests.
3. The card server, its manifest, the partition table, 9P.
4. joey: the two words, one connection, two files, stratumds without hardware.
5. A login on the emulated Pi, with a card image by Astra's tool.
6. The board: first reading alone, with both ends of each partition compared with hashes from the Mac. Then writing on a card that may be lost. Then cuts of the power.

## 10. What the operator decided (2026-12-28)

- Vote 41, the way as a whole: one server for the card, two files, no new protocol. The names `/srv/card` and `card/<n>` on the command line.
  Refused with it: the driver inside stratumd.
- Vote 42: when the card's server dies, the machine says so and wants a restart (section 6), until a later design does better. Refused: to design
  the recovery first.

## 11. Who vouches for the slot (voted 2026-12-28, dec-2026-12-28-who-vouches-for-the-slot; with Astra, #bare-metal 1214 to 1223; her review: docs/BOARD-CARD-OWNER-REVIEW.md in 349fbe9a0)

The card's driver may not touch a real slot before somebody has said two things about it: its signals are at 3.3 V, and its input clock lies between two
known bounds. The registers for neither belong to the card's server. A program of its own asks the firmware, the **board's owner**, and the Warden
starts it before the server.

**What is known of the unit.** Under its Linux the slot ran at 1.8 V, and the firmware measured 99,997,560 Hz where Linux said 100,000,003. The published
boards join the card's supply to the system's 3.3 V, and the switch for the slot (`SD_PWR_ON`) is not connected: nobody here can take the power from the card.

**The card's voltage before our kernel** (2026-12-31, read by Leda, and by Astra down to the controller's registers). A card is at 3.3 V when its power comes. It goes
to 1.8 V only by CMD11, and one that got ACMD41 without bit 24 (S18R) takes CMD11 for an illegal command (SD Physical Layer Simplified 3.01, 4.2.4.4). Two programs use
the slot before our kernel, and in what was read of them neither sets that bit. The bootloader in the EEPROM (2025-02-11, 75c1e570) sends 00100000, and bit 30 to a card
that has answered CMD8. start4.elf (9c4a9caf on our card, and f68405bc on the unit's own) sends one bit of the voltage window and bit 30, and there is no CMD11 among the
direct calls of its sender. So a card that was put in while the unit was off is at 3.3 V when our first command comes. That is an assumption with good support for this one
way of starting and no measurement: not every path of the two programs was read, and neither CMD6 nor the samples of the slot's line say anything of the clocks before
them. It holds for these files of the firmware, and for a card that was out of the slot before each start, never for a restart. If it is wrong, the card may be harmed, and
that the slot or its supply is harmed cannot be ruled out. Whether that is good enough is the operator's word. The card that cannot be at 1.8 V, below, is the way with less
uncertainty.

**The clock.** A sample is no bound, so the profile of the unit pins a pair, L = 71,000,000 and U = 140,000,000 Hz, that the owner and the server both know. The owner
refuses a sample outside of it. The driver divides by an even number d for which every input of the pair is right in the slow phase: 200,000 d <= L and
U <= 400,000 d. For this pair that is 350. It refuses a pair that has no such d. The pair leaves a factor of 1.4 to either side of the sample, far more than a crystal and a PLL
drift. What it does not hold off is a firmware that sets the clock anew while the card is used. The owner asks again while it lives, which finds that
late and proves nothing about the time between. A checksum makes a wrong byte unlikely and does not exclude it. So the bounds want a reason of their own,
and **this is a prerequisite that is not met yet**. What there is:

- The mailbox belongs to the owner alone, so nothing in Thylacine asks the firmware for another rate.
- The firmware scales its core clock by itself, 200 to 500 MHz on this chip. `core_freq_fixed=1` in `config.txt` ends that, and is documented to keep "any
  peripherals that use the core clock" at one speed (Raspberry Pi's documentation, *Overclocking options*).
- That says nothing yet of the slot's clock, which has a source and a divider of its own (Astra, 1225). Which source, and whether it is one with the core's, the unit's
  own Linux can say: a reading of both clocks, their parents and rates, before the first start with a card.
- The core clock is a danger of its own. Linux's driver for this controller (`sdhci-iproc.c`, `sdhci_iproc_bcm2711_get_min_clock`) knows that it hangs "when the difference between
  the core clock and the bus clock is too great", seen with an empty slot, a card's bus at 100 kHz and the core at 500 MHz *or more*. Its cure is a bus of 200 kHz at the least, which is
  where this driver's floor comes from; the floor is needed at 500 MHz already. For the first starts the core stays at 500 at the most besides, which is its default ceiling and not a constant: no `hdmi_enable_4kp60`,
  which makes it 550, and no `core_freq` or `gpu_freq` above it.
- **Where the rate most likely comes from** (2026-12-31). The unit's Linux said 100,000,003 Hz, which is 750,000,023 / 7.5 to the hertz, and 750,000,023 is what `plld_per` has on
  a published Pi 4 (Saenz Julienne, linux-kernel, 2021-02-25, `2102.3/01380`, and `01381` for 100 MHz as the firmware's own rate). For an experiment that board divides the same tap by
  5.00390625, and its slot has 149,882,908 Hz. The core's clock hangs at another PLL there (`pllc_core0` / 2). So the rate would be a tap of PLLD with a divider of the slot's own, which the firmware sets. If the
  fractional divider alternates between 7 and 8 at 7.5, single periods are those of 93.75 and 107.14 MHz (Astra). This is read off another board and under Linux, and not at the handoff. The unit has been asked since
  (2026-12-31, under its Linux, firmware f68405bc of 2026-07-01, Astra's `uconsole-followup.py --handoff` and `uconsole-emmc2.py --limits`): Linux has `plld_per` as the parent, at 750,000,023 Hz. The firmware gives 500 MHz as the
  highest rate of this clock and no lowest one that can be used, so its policy is no bound.
- **While it loads, the firmware reckons with another rate** (the same reading). Its log has 200,000,000 Hz as the slot's input (200 M / 512 and 200 M / 4 for the card), 2.86 to 2.99 s behind the power, and the ARM starts at 9.35 s. Linux and the mailbox say 100 MHz
  afterwards. Who changes it and when, the log does not say: these are two phases, and no change behind the kernel's start was seen. 200 MHz lies outside of the pair, so an owner that asked before the change would refuse. In start 1, with the card's own firmware (9c4a9caf of 2026-12-11), the first answer was 100,010,744 Hz already.
- **Linux rests on the same assumption, for writing too** (read 2026-12-31 in raspberrypi/linux, rpi-6.12.y; facts, no code). Its driver for this controller takes the clock's rate once, in
  `sdhci_setup_host`, and enables the clock without setting it (`sdhci-iproc.c`, `sdhci_iproc_probe`). Every later divider comes from that number (`max_clk` in `sdhci.c`, written nowhere else), at a change of speed and
  after a resume as well, and there is no notifier. So a firmware that moved this clock under a card would meet each Pi 4 that runs from one. That is a practice and no promise: it makes the assumption a common one, and gives no bound.

**None of that is a bound** (Astra, 2135). The divider alone can be set anew, and the parent stays as it is: 1281/256 in the place of 1920/256 makes 149,882,908 Hz of the assumed tap of 750,000,023, and when that lasts 10 ms between two
answers, both say 100,000,003. A wider pair is no way out, for L = 71 MHz takes no even d above 354, and that rate needs 376. This clock had another rate while the firmware loaded, by the firmware's own log (above). Nothing says that
it changes behind the start of the kernel, where the firmware has no more use for the card, and nothing says that it does not. What would close the question is a promise of the firmware's makers for this version and `config.txt`, or a hand on the parent, the PLL, the
divider and the gate up to the last transfer, throttling included. There is neither. `core_freq_fixed` is not that promise, and the card's server does not get the page of the clocks.

**So a start that reads goes by an assumption: once it has given the machine to the kernel, the firmware leaves this clock alone.** A later sample outside of the pair
ends the owner, and the Warden then ends the start. Where it is wrong between two samples, by as much
as the rate above, the card is identified at 428.24 kHz, which is over its 400, and it may not answer. While it is read the average rates at that input are below their ceilings: 37.47 of 50 MHz with d = 4, and 24.98 of 25 with
d = 6, where 0.08 % of the input is all the room there is. The ceilings are reached at an input of 200 and 150 MHz. So at the one other rate that this
firmware is known to use, 200 MHz, a card in High Speed (d = 4) would get 50 MHz, its ceiling and not more; before the switch to it, and for a card without it (d = 6), 33.3 of 25, and the identification 571 kHz. This is one example. It bounds no single period, and not what a change of the rate looks like on its way. Step 2 writes nothing, and what it reads is compared with what was put there. The operator hears of the assumption
before the card is written for that step. For step 3, which writes, it is not enough by itself: that step wants an answer of its own.

What it changes in the driver: `Card::start` takes both bounds; the time between two writes in the slow phase comes from the 200 kHz floor, 20 us, since a
rate computed from U would make it too short (Astra, 1215). The server is told both, `emmc2-hz=71000000-140000000`, and prints the card's rate with "at most",
rounded up to the next kHz. The fixed-clock QEMU fixture supplies the same rate at both ends. A last word, `read-only`, keeps every command that writes from the card.

**Step 3 clock rehearsal, 2026-12-31.** Only the writable QEMU owner example asks for
`pool-record=3`. Its query retains the four tags and adds GET_MAX_CLOCK_RATE
(`0x30004`, clock 12) before the terminator, for 124 bytes. Each sample
must satisfy the original checks, including 71–140 MHz measured and the low selector.
The supported maximum must cover that measurement and be at most 800 MHz.
A different maximum in the second answer or any renewal ends the owner's word,
even if the new value passes those checks. The two samples remain at least 5 ms
apart. The owner withdraws before it reports a refusal.

The 16 bytes are `EMC2` followed by three little-endian u32 values, the controller
address, the 800,000,000 Hz design ceiling and the reported maximum. This version
fixes the 3.3 V slot and the identification interval. Warden checks the entire
address, the version and ceiling, and that the maximum lies between 71 and
800 MHz. The owner alone sees the contemporaneous measurement. Both versions
require their own fresh pipe, complete record, EOF, READY and continued watch.
Neither side converts an EMC1 record to write permission.

The pool server requires the exact suffix
`emmc2-pool-hz=71000000-140000000-800000000 emmc2-io-mv=3300 notice=3`.
One rate word prevents loss of the ceiling from leaving a valid old argument, and the old
word with two different rates is taken for reading alone (`read-only`): with it the server does
not write. One rate at both ends, the fixed clock of the QEMU fixture, may still write.
Identification divides by 350. That trusts the 71 to 140 MHz until the driver leaves
this slow clock for the first time, and it does not go back to it: a start that fails
behind it ends with its error, for a second try would wake the card anew. With one
interval for all, as in Start 2, the careful second try stays. Transfers divide by 32, or by 16 after High Speed
selection, even if the firmware reports 500 MHz. The highest supported setting
does not bound each physical period. A slower input is no harm to a card that is known, and the driver keeps
its writes to the controller 20 us apart for it, but under 6.4 MHz (3.2 with High Speed) the card's clock is below
200 kHz, where this controller can hang. A change between observations, a transient
short pulse and a stopped clock remain outside this check. Physical writes remain
disabled. Before enabling them, establish slot and clock behaviour through
identification and transfers, check deadlines at the slowest rate and repeat
the withdrawal and recovery trials in section 12. The owner-backed Start 2
comparisons retain the four-tag query and EMC1. The fixed-clock QEMU reader
continues to bypass the owner.

**The deadlines at the slowest rate** (2026-12-31; counted on QEMU by its log of the card's blocks, with the wire's time reckoned). A start of the whole system
reads 14 MB until the login asks, 3.6 from the system's disk and 10.3 from the pool, and a shutdown writes 0.4. At an input of 71 MHz the wire needs 13 s for the
first when it is divided by 32 and 7 when by 16; at 100 MHz 9 and 5 (four lines, 1050 rounds to a sector). A card that
names one line alone in its SCR would need some 50 s in place of the 13 (Astra). The card's own time is not in that, nor the processor's, which takes
each word by hand. Nobody waits for it by a clock: joey waits for the word of each stratumd. The largest request, 256 sectors, takes 0.12 s of the 30 that the driver
gives it. One margin is small and has nothing to do with the rate of the data: the Warden's 10 s for the server begin before it is spawned, so behind a start that takes its whole 8.5 s there are 1.5 for
all the rest (Astra; to be looked at on a cold unit). A save that takes longer than 30 s is waited for all the same, and the console says so (POWER-DESIGN 5). A home's server keeps no
write that it has answered, so nothing of a home is lost when the 15 s for the sessions run out. This is reckoned for the bounds of the input, and says nothing of a rate below them.

**The voltage.** Anything but a selector that is an output, not inverted, and low is refused, and so is every answer that is not whole. A low selector says
where the switch stands now and nothing about the card. That the firmware has just read the kernel from it speaks for 3.3 V, and is written down as an
observation: the firmware may have moved the switch afterwards. The sentence is *SD signalling or card reset state unverified. Card boot disabled.*
It says nothing of buttons, for none of them is known to take the slot's power away.

**Two answers stand behind the word** (Astra, 2076; 2026-12-31). A switch that was thrown just before the first answer has not settled. So the owner waits 5 ms
behind a good answer, asks once more, and gives the record away only when the second one is good too and says the same, word for word but
for the measured rate, which has to lie between the bounds. Whatever else comes, silence among it, is no word: the stdout is closed, the second answer is
said, how long the first one took if that was more than a tenth of a second, and the sentence above with it. The two take 6.2 s at the most, and the Warden waits ten
for the word (`READY_WAIT_MS`), from before the owner is started; `machine.rs` does not compile where that is no longer so. This is a guard for what happens *while* the owner asks. It proves nothing about the time before the first
answer, and the two prerequisites (the clock's bounds, the card at 3.3 V since its reset) are as open as they were.

**The owner.** It holds the page of the mailbox (0xfe00b000, which the second window of the USB controller shares, and no other driver gets) and one page of the memory for devices.
It asks Astra's four questions in one text, by `usr/lib/vcmail`: one at a time, three seconds for an answer (section 12), and after a question without a good answer the page is the firmware's
and nothing is asked any more. What two good answers say goes to the Warden as one record of 16 bytes over a pipe that it was born with (`EMC1`, the controller's address, U,
3300), then the end of the file, then READY. It lives on as long as the server does. It is not started again; when it is gone, the server is stopped.
It is `/bin/board-owner` (`usr/board-owner`), with one word behind its grant: `ask-only` for the first start of the unit, which says the answers of a minute and
has nothing to vouch with, or `record=3`. It asks again a second behind each answer, and at once for a `?` on its stdin, which it answers with `SAME`: so the Warden's last look
is an answer that is newer than the look, and not only a process that is still there (with Astra, 1264 to 1270). The end of its stdout takes its word back, before
any sentence: a console can make who writes to it wait.

**The Warden's half** is Astra's: the shutdown keeper first, then the owner, then the server. One deadline covers the owner's two pipes: the record, its end, READY, and an owner that
still lives. The server has a time of its own after that (its start alone may take 8.5 s), and the owner is looked at all through it and once more before joey
is told that there is a card (the server posts `/srv/card` before its own READY, Astra, 1228). The record is compared with the grant, the server's two words are made from it, and no other leaf ever gets the mailbox's page, not even after the owner's end.

**The order on the unit**

1. The owner alone, from RAM: it asks, and the console has the four answers as they came, those that it cannot use too. The program is the one of step 2,
   but its Warden gives it no descriptor 3 and not the word `record=3`, and gives nobody the controller, so the card is not touched whatever the firmware says.
   The first program is `usr/board-first`: it starts the Warden once, says how it ended, and stays without a login.
2. Reading alone, from RAM, both partitions, on a card made for this. The bytes to compare with are in the image: both ends of each partition, the middle, reads that
   begin and end inside of a sector, and data that differs from sector to sector and between the partitions, for the same wrong sector read twice agrees with
   itself. One comparison is wrong on purpose and has to fail. The server is told `read-only`, so a write is refused (that no command that writes goes out is seen on the host, where each command is noted; a guest has no such list). It serves the first program alone, and that
   stays so: the reader is a first program made for this test, or a way through joey that opens the pool for reading and starts nothing from it (Astra, 1228).
   When the owner ends, or a later sample leaves the pair, the owner exits and the Warden ends the card's server and itself. The reader looks at the Warden behind each read, so the whole comparison is void, what was on its way too: the end of a
   process takes its rights and not the command that the card has already got. A result counts when the reader has ended and the owner was asked once more after it.
   The reader is `usr/board-read`, and `tools/board-read-card.py` makes its card. The image has a salt and the two sizes, from which any sector's bytes follow, in place of the bytes themselves.
   **Run twice on the unit, both on 2026-12-31; the second one is the result.** In the first all that was compared was right: 242 places, 2,246,972 bytes, over four lines at 35 MHz at most (a quarter of the highest input that was allowed for; a quarter of what was measured is 25 MHz), on a 64 GB card that named no bus mode of 1.8 V (0x8003), with
   the slot's clock at 100,010,744 Hz. The verdict was VOID all the same, and it stays that: the card's server ended with an error of its own at the client's close, and took with it the one line that says whether the card needed a second try.
   What it said is consistent with a race at that close: the kernel closes a file without waiting for the server's answer and takes the line down behind it, so nobody hears the last answers, and the server called that a fault. The film shows that a
   send failed behind the last comparison, and not which. In an emulated start a server that waits for the hang-up before its first such answer loses the race every time: the one of that day then ends with the sentences that the unit had, the mended one in order.
   The second start had the mended server (f18b6ed64), a new salt and the same card, put in while the unit was off. As many places and bytes were right, though not the same ones: the 128 scattered places come from the salt (Astra). **No request had to be repeated**, the server and the owner ended in order, and the
   verdict was that the card reads right. The slot's clock was at 99,997,560 Hz, the card named 0x8003 again. Three pictures of the film, 0.3 s from the first to the last, have both partitions between them. What neither start shows: the card's own
   clock and its voltage, which nobody measured, the rest of the two partitions, a card that was not put in cold, and anything about a write.
3. Only then a pool on a card that may be lost (section 14; behind a start that writes without one, section 13), and later the cuts of the power (section 9, step 6). What the owner's end means there is section 12. The save by the clock that this step
   waited for is there (vote 45, main 7321b7d21): what was written more than about six seconds before a cut is on the card.

**A card that cannot be at 1.8 V** would take one unknown out of step 2: an SDHC card of the older kind (SD 2.0, 4 to 32 GB, without the UHS mark), for 1.8 V came
with SD 3.0. Its own register says it (SD_SPEC 2, SD_SPEC3 clear). The slot's voltage, its settling and the clock have to be shown for it all the same. The unit's own
card is no such card: it ran at 1.8 V there.

**Tests.** `tools/test-mailbox.py` has the channel over a made-up firmware. QEMU's firmware knows the state of the clock, and leaves the measured rate and both
questions about the selector without an answer (QEMU 10.0), so there the owner has to refuse: that is its test in a guest. A good answer comes from a
made-up firmware, on the host and in a guest (`usr/board-owner/examples/qemu-owner`). On the unit all 60 answers of step 1 were good ones
(2026-12-30): 99,997,560 to 100,010,744 Hz, and the selector an output, not inverted, low. Step 2 gave a record away in both of its starts (2026-12-31), at 100,010,744 and 99,997,560 Hz.

**Open.** The reason for the clock's bounds (above).

## 12. The owner ends while the pool is written (voted 2026-12-29, dec-2026-12-29-stop-at-once-when-nobody-vouches; with Astra, #bare-metal 1333, 1334, 1338)

A comparison that loses its owner is void and is done again. With a pool there are people's files behind the card's server: what the last commit does not cover is gone when it is stopped, and so is
everything that is open.

| What is seen | What is known about the slot |
|---|---|
| The firmware answers with another answer: the selector stands elsewhere, or the clock is outside of the bounds | It is wrong, now |
| No answer in time, or none that can be read. The owner dies, or does not answer the Warden. The Warden dies | Nothing. The last good answer was seconds ago |

The two cannot be told apart for certain: the owner can die before it writes that something is wrong, and the Warden before it hands it on. What is left is silence in both cases.

**The rule: at once, in every case.** When the owner's word is gone, for whatever reason, the card's server is stopped. Both disks are gone, the machine says so and wants a restart (vote 42).
Nothing is written to a slot that nobody vouches for, and nobody has to work out who may write for how long.

**What it costs.** Less than a power cut: the card keeps its power and finishes what it has taken, and Stratum overwrites nothing that it has committed. What was written more than about six seconds before is
there. What programs still hold is lost, an unsaved text among it.

**The Warden's own death.** Its children live on without it, and the server would write to a slot that nobody watches. So the server is born with a pipe as its stdin whose other end the Warden alone holds, and that nobody
ever writes to. Whatever ends the Warden closes it, and a thread of the server's that does nothing else then ends the server, without a sentence: the console can make who writes to it wait. The pipe is asked for before the first
register is touched, and without one there is no start; `/dev/null` is none. The owner has had the same rule from the beginning. A Warden that lives and hangs is not covered: nobody asks the owner then.

**Before the first pool on the unit.** The four points below and the pipe are built. The Warden joins an owner with a card that may be written in `usr/warden/examples/qemu-owner-card` alone, for the emulated board. No entry that is
installed, no boot flag and no board's profile selects it, and that stays so until all of it has been seen together ("How it is seen").

1. *Silence is made rare.* The owner gives the firmware three seconds for an answer in place of one. Linux had one second as well, and a patch of May 2025 raises it to three, because the firmware took longer over a
   question about the display. The Warden waits eight for its `SAME`, since a question may be under way when it asks. The owner leaves a second between an answer and its next question, so a firmware that is busy is not pressed, and the look that
   only asks ends by the clock, a minute after its first answer, for the Warden ends it after 75 s.
2. *Silence is measured.* The longest answer so far, from a tenth of a second on, is named on the console each time that it grows. A thread of the owner's that vouches for nothing says it: while the word stands, the one that gives it writes to no console, for an open
   trusted panel would hold it there past the Warden's eight seconds, once the 8 KiB are full that the kernel keeps of the log. The image that only asks says the longest of its sixty already.
3. *The sentence is seen.* What the Warden says of a lost card goes to the log, and with a session on the screen the log goes to the serial line alone (DISPLAY-MODES 3.5). So this one sentence gets a way
   of its own to the person: fixed words, sent once, after the server is stopped, and never waited for. No exception for the Warden's log as a whole, and none of the shutdown keeper's rights. The death of the
   Warden itself is a case of its own, since it cannot report that.
4. *The slot's health is told at a shutdown.* The last line of the card's server never came there, because its client does not go before the power does (seen 2026-12-29): the system's disk stays open to the end. The pool does not. Its
   stratumd is the only one that writes, and ends at a shutdown, so the server says the same line when the pool's file is closed: `the pool's file is closed: no request had to be repeated, …`, or `NOT CLEAN` with what was counted. The line has
   a place of its own, however much was told before, and whoever carries the shutdown through leaves it a twentieth of a second before the power goes. Nobody waits for it: one that is missing says nothing, as ever.

**How it is seen.** In a guest: QEMU's Raspberry Pi 4 with the whole system on its card, over a card that is written to, `usr/warden/examples/qemu-owner-card` as the Warden and `usr/board-owner/examples/qemu-owner` as the owner.
`tools/board-owner-boots.py` makes one start of it, and the starts follow each other over one card, with one kernel, one archive, one judge and one program that starts the machine (`tools/board-boots.py`). Each PASS names the four. Every case but `trial` also wants the words of the pool's contract before the server is ready: the question for `pool-record=3`, the highest rate of the made-up firmware (500 MHz) and the card at 50000 kHz (800 MHz / 16), and the same rate in the last word at a shutdown. An archive from before that contract writes to the card as well, at 35000 kHz, and does not pass (round 67).
A start that did not pass stays in the chain, and the verdicts behind it say FAILED of it: the rule is shown by a chain without that word.

| Start | What is done | What has to be |
|---|---|---|
| `late` | each answer takes 2.2 s and longer, and a trusted panel stands open for half a minute while a program writes | nothing is stopped, the program goes on writing under the panel and the card gets it, and what the owner had to say meanwhile comes behind it |
| `high` | the slot is switched while a program writes | the sentence, once, within a second of the switch |
| `silent` | the firmware falls silent while a program writes | the sentence within five seconds of that: three are waited for an answer |
| `stuck` | the owner stands still while a program writes | the sentence within eleven seconds of that: two until the Warden asks again, eight that it waits, and one more |
| `panel` | the slot is switched while a trusted panel is open | a program has the card written about twice a second, with no pause over three seconds until the loss; it is quiet a second behind that, ten seconds before the person has typed a key; the sentence comes within five seconds of the panel's end |
| `panel-stuck` | the owner stands still while a trusted panel is open | until the loss the disk saves by its own clock, with no pause over ten seconds, and what it has saved is there at the next start; the card is quiet eleven seconds behind the loss, ten before the key; the sentence as in `panel` |
| `killed` | the Warden is killed while a program writes | the sentence within two seconds of its end, and not a word of the Warden's |
| `last` | a long read of files on the card, and a shutdown | the card has given at least as many bytes as were read, its server is the one that the Warden named and has as many pages behind the read as before it (what it had in between nobody sees), the slot's health in the last line, and the machine is off |

The made-up firmware goes wrong at a second of the guest's clock that the judge has chosen, and says so. From there the time counts, not from when the owner has seen it. Under the panel nobody can say anything, and the clock alone tells when it was: with the first question from that second on, and there is one in each. So the loss is known to little more than a second there.

Behind the sentence no byte reaches the card. The disk saves some five seconds apart, so a server that lived on for less than that might have had nothing to write. That it is gone and that its owner is gone says the list of the processes (`/ctl/procs`), three seconds behind the sentence or as soon as the program in front has ended. It is read once more 20 seconds behind the sentence, for somebody may have started them again.

*How soon is soon.* Under a panel the last write to the card tells when the server ended, and each of the two starts says for how long a server would have had to write on to be seen: some three seconds in `panel`, where `board-owner save-often` of the example writes and saves all the time, and some eighteen in `panel-stuck`. So `panel` shows whether a Warden waits for the console before it stops the server. Each save of that program is one of the whole disk. In `panel-stuck` it does not run, for it would hide whether the disk saves under a panel by its own clock. No other start shows that: `late` ends with a shutdown, which saves everything.

The next start's guest reads what the ones before it have written: every line and every large file from more than ten seconds before the loss is there, whole and in order. Behind a loss under the panel it is all that is older than ten seconds and the time that the program takes for one line more, one or two seconds, or four behind a large file: nobody could say there how far it was. If the program once took more than eight seconds for a line, nobody can say what has to be there: the start behind it fails, and so does each one after that. The chain has to be begun again.

And the pool of each start is looked at from the host, with `tools/board-pool-check.py`. The scrub checks the data of each file that it has the key for; the pool's own tables and the encrypted homes it only counts. So every folder and every file outside the homes is read to its end as well. Of the homes that check says nothing: what the starts before have written there the next start's guest reads.

*An open panel alone shows nothing.* The kernel keeps the first 8 KiB of the log while a panel is open and lets the writer go on (`cons_held_put`). So a Warden that speaks before it stops the server would come through as if it had stopped it first. `board-owner fill-log` of the
example fills these 8 KiB, and `late`, `panel` and `panel-stuck` count only when it is seen that they were full.

*Seen on 2026-12-29, 22:43Z to 23:13Z*, with the tools of 8402d7026 on QEMU 10.0.11: one chain in the order `late`, `panel-stuck`, `panel`, `high`, `silent`, `stuck`, `killed`, `last`. Eight PASS, none FAILED, and the pool GOOD behind each. All times are behind what went wrong, or in the two starts under a panel behind the panel's end, unless something else is said.

| Start | The last write to the card | The sentence | Neither the server nor its owner in the list |
|---|---|---|---|
| `high` | 2.9 s before it | at once | 3.2 s |
| `silent` | 3.0 s | 3.0 s | 6.2 s |
| `stuck` | 8.0 s | 8.0 s | 11.2 s |
| `killed` | 4.0 s before it | at once | 3.2 s |
| `panel` | 0.8 s behind the loss at the most | 0.2 s | 3.4 s |
| `panel-stuck` | 6.3 to 7.8 s behind the loss | 0.2 s | 3.3 s |

A server that had written on for 3.3 s in `panel`, or for 17.6 s in `panel-stuck`, would have been seen. In `late` the panel stood open for 30 s while answers took up to 3.3 s: the program wrote 22 lines meanwhile, and the card was quiet for 5.7 s at the longest. A start from an empty disk with joey's boot tests (`first`, archive `8e18d05879ba9d1ff95b2b49a121a7c670c7b0059345b3e8a6af8debeefc3dfc`, the same kernel, judge and starter) passed alone afterwards, with its pool GOOD.
The kernel (SHA-256 `d3fbaec4fa680119d1dd95d6b75ff686e376f1ca4713d5666d77ccb7e1c2ccf2`) has no boot tests and does without a random number generator, which this QEMU does not have; the archive is `ee002f4ca2b72fee1765d6c1da8c9f8eadb41900813c993e4492f19cbd727225`, the judge `a79a6b6c44e678332807705a5f2224af27da76955cd372a12acf2397319e1922`, the starter `f1d8162eebfc280c35057f164d6b4a929c987d8a233cbe6e98cd927b1e9d1991`. Neither that kernel nor the two examples may ever get to a real card.

What this does not show is shown elsewhere. That the server ends because the Warden has ended, and not because its user has let go of it, says the image that only reads: it looks at the processes first. It gives them five seconds for that, so of "at once" it says no more than this. That the sentence is there with a session on the screen, on
the text console and beside an open secure attention screen say three scenarios on the desktop's machine (`ls-gfx-card-lost`, `ls-gfx-console-card-lost`, `ls-graphical-sak-card-lost`; BOARD-CARD-LOSS). On the unit the same, with the card that may be lost.

**What was refused**

| Way | Why not |
|---|---|
| Save first, then stop, when the owner is only silent | It would keep the open work, and writes on the strength of an answer that gets older. To be sound it needs a bound that the card's server keeps by itself before each command, counted from the last good answer; a shutdown with an end; an answer for a keeper that is dead too. A mechanism with a model of its own. It takes nothing back, so it can come when point 2 shows that silence happens |
| Say so and go on until somebody switches off | Nothing is lost at that moment, but the card is written for hours with nobody who knows its clock, against vote 44 |
| Start the owner again | It would ask over a page that the firmware may still write to |

## 13. Writing alone, from RAM (voted 2026-12-31, dec-2026-12-31-a-write-without-a-pool-first; with Astra, #bare-metal from 2425 on; reviewed in the rounds 69 to 73; run on the unit on 2027-01-01, and right)

A step between 2 and 3 of section 11: a program that starts from RAM writes known bytes to known places of a card that may be lost, reads them back, and stays. Then the power goes, and the Mac reads the whole card.

**Why not a pool.** On the unit nobody can type, for the keyboard has no driver yet, and nothing can switch the machine off in order, for the power chip has none either. So whatever starts there ends by six seconds on ON/OFF. A pool would tell late,
and in its own words, that a sector went to the wrong place, and it would write to places that nobody has listed. Here each byte that may change is known before the start.

**Four things that no reading start can show:** the bytes get to the card; they get to the right place and nothing else changes; what was answered is there when the power has gone; and whether the card needed help for it.

**One list of writes, in one order**, 104 on the card of the unit. The plan has it, byte for byte: number, offset, length. The program and the Mac make it from the same few numbers, each with its own code. Many of these overlap (the sectors 1, 2 and 4 are among the first eight), and that is what the order is for.

| Written in partition 3 | Why |
|---|---|
| the first and the last eight sectors | the last one is the card's last |
| 1 MiB that begins at no multiple of 4 KiB | long requests, cut where 9P cuts them |
| lengths that begin and end inside a sector | the rest of that sector has to stay as it was |
| each sector whose number has one bit alone, and 64 scattered ones | a lost bit of the address |
| four places a second time | the later one stays |

The bytes of a write follow from the plan's salt, the partition, the sector and the write's number. A write that has a single byte of a sector may still put there what was there before, in one plan of 64, and then neither the program nor the Mac could tell whether it had been done (Astra). Such a plan is none: the Mac draws another one, and the program and the judge refuse it. What a sector has to hold after write *k* is what was there before with the new bytes laid over it: for a sector that is written in part, and for one that is written twice.
Before the start the Mac lays *old* bytes, from a salt of their own, into every sector that the list touches and into the eight on both sides, as far as the partition goes; where two of these meet they are one. Partition 2 is never written. The server refuses it (section 3), and the program asks for that once.

**The course on the unit**

1. The owner is asked with the pool's five questions, and the server gets the pool's contract: divided by 32, or by 16 in High Speed, for any input up to the 800 MHz of section 11. An answer that does not fit ends the start before the card is touched.
2. All old bytes are read and compared, those beside the places too. With the partitions' sizes that shows a card with this plan on it, and not that it is one certain card. One wrong byte, and nothing is written.
3. The reading goes on until 30 s have passed, counted from the moment at which the Warden's word came that the card is there. The firmware on this card has never been asked the fifth question.
4. **Leave to write.** Neither the time nor a Warden that is silent is enough: a firmware that falls silent at the 29th second is noticed up to eight seconds later. So behind the last comparison and the 30 s the program asks the Warden, the Warden asks the owner anew, and the five answers to *that* question, good and with the same record as ever,
   are the leave. It has to come within 18 s: a look at the slot may be under way, of 8 s at the most, then comes this one's own with as many, and two for the pipes. What the Warden said before it was asked is no leave. `health`, opened anew behind the last access of the comparison, has to say that no request was repeated or failed,
   that the card is not held back, and that it has four lines at 25 or 50 MHz at the most, as the pool's contract has it. Whatever is missing, late or different: nothing is written, and the start says why. Behind `health` nothing is read any more before the first write, for of a repeat there nobody would hear (Astra).
5. The writes, one after the other. The console has number, place and length of each call before its place is looked at and it goes out, and behind the last answer a line that all were answered. An end among them says how far it was: so many writes answered, so many bytes of the next one, and so many more that were asked for and not answered; once at once, before the session is closed, and once as the verdict. A film has the monitor, and the kernel paints that ten times a second: so behind each of these lines the program waits for three tenths of a second before it asks the card for anything, or the card would be some calls ahead of the film (round 73); behind that it looks at the Warden and the server once more. Nobody acknowledges a painting, so a film is the best that there is of such a start, and no record of it: a byte that another program has only begun to print holds the painter back for a second at most (Astra). That is half a minute for the whole list. On the film of the reading start (2026-12-31) each of the four paintings that changed most of the log is in a single picture of 33 ms, and two of them lie 0.10 s apart; so what the program says is on the film within about 0.23 s. The first one that fails for good is the last. Each call is one message to the server, 126976 bytes at the most: the kernel cuts a longer one there, and an answer to the first half alone would say less than was answered. A short answer counts for what it says, and is the end all the same. Until the leave partition 3 is open for reading alone; only behind it a file that can be written is there. All writes go through one function, which checks number, place, length and content together against the list, each once and in its order. Before the leave it is asked for a wrong place, over a sink that only notes. Each place but the first one is read and compared before it is written, for some are written more than once, and else nobody would see that
   the first time did nothing. Behind them one flush, which has to be good.
6. All of it is read again and compared with what it has to be by now, the old bytes too. Nobody on the way keeps a copy: not the kernel, which caches no server that refuses Twalkgetattr, nor the server, nor the card, whose own cache has to be off (section 5).
7. The session is closed, the server says its last line, the owner is asked once more, and nobody may be left, as in step 2. The verdict says *THE CARD GIVES BACK WHAT WAS WRITTEN. Whether it stays without power is for the Mac to say.* No second try, no login.

The server is not told the list. It holds the program to partition 3, as it will hold a pool: one that knew the list would be another program than the one that this is for. A write that goes astray below it is for the Mac to find.

**What is new in the server** (and stays, with a pool as well): a third name, `health`, that can only be read. It has the numbers that the last line is made of, as they were when it was opened: requests that were repeated, requests that failed for good, whether the card is held back. To read it touches no register and sets nothing back, and it takes no flush. The console's text is for people, and no program decides by it. In an installed system joey alone has the
session's root, and lets it go before anybody else runs. And a line of its own behind the one that names the card, *card start N ms*, for the 1.5 s of section 11; the Warden says its own time, from before the spawn to READY.

**What the Mac does**

- *Before.* The plan is written and read back as today. Right before each piece that goes out the Mac is asked once more whether the card is mounted, then whether the mount is still refused, and then whether somebody has ended this (Astra): what comes meanwhile writes nothing more. Then, with the card still open for writing, for so long the Mac mounts none of it, every byte of the card is read once and a digest kept for each 64 KiB; the pieces that the list touches are kept whole. Only then is it ejected, and the picture gets its name only when no disk of the card's size has been there for some seconds: a reader can give back at once what was ejected from it, and the Mac would write to that. So the program that refuses the mount (below) runs here too, and goes on for ten minutes behind the card's last sight. An ejected card that stays in its slot is none that the Mac sees, so somebody has to take it out within that time, and the program says so. What the Mac does not let go of somebody takes out by hand, and the picture waits for that. Where this picture cannot be taken the card is not to be started, for nobody could say afterwards what has changed.
- *After.* The Mac must not mount the card when it comes back, for it would write to the first partition. A small program refuses the mount from before the card goes in until it is ejected again, and where the look ends in another way, with a pressed key or a closed window too, for as long as the card is in the reader and ten minutes more, for one that is out for a moment is not gone. A key that is pressed throws nothing: it leaves a word, and the program looks for it where it can end in order, so no second key can stand in the place of what has to be said of the card. Whether that works is tried beforehand with a made-up disk, on this very path. Every byte is read, into a second picture of the same kind, and the card can stay out from then on: the judgement is over the two pictures and can be repeated. Each says whether it is from before the start or from behind it, and the first has to have the old bytes wherever the list writes: two pictures from behind would agree in everything. Each piece without a place has to have its digest, each other one is compared
  byte by byte, with the list where it writes and with what was kept everywhere else. A card that is in the reader before the refusal stands is none: the Mac may have written to it. What it can say is that the card has the *final* bytes of the list. That a write which a later one covers was there, only the program can say. Of a start that ended among the writes it takes the program's three numbers (`judge --far`): what was answered has to be there, sector by sector, of the call under way there may be any of its sectors, and nothing behind it (Astra: counts alone hide a hole and a sector too many). Each sector is whole, for the server hands the card nothing less: one that is new in its first part and old in the rest is the card's own doing, is said, and is no good card.
- Built: the judge, and the scripts that take the two pictures, which know this one card and stay outside of the repository. The whole course ran on 2026-12-31 with the Mac's own commands over a file of 3 GiB that was attached as a disk: ended among the writes, whole, one bit where nothing goes, one byte in the first partition, and a card that was there too early.
  Each was judged as it has to be, a mount that was asked for by hand meanwhile was refused, and no look changed a byte. On the real card on 2027-01-01, see below.
- If it was mounted all the same, or the first partition is not what it was, there is no verdict that the rest is untouched. Then its files are compared, and that is called a part.

**What an outcome means**

| Seen | Meaning |
|---|---|
| the verdict on the film, no request repeated, and the Mac finds what the list leaves and nothing else | the four things above are shown, for these places on this card |
| the verdict, and the Mac finds less than was answered | what was answered is not there. No pool on this card before the reason is known |
| something else at a place that the list does not touch | something was written there. No further start before that is understood. It does not say who did it |
| the start ended among the writes | not void. Each write that was answered has to be there, none behind the one under way may be, and of that one any part of its sectors may have the new bytes: neither the card nor the driver promises an order. A sector that is neither the one nor the other is a finding |
| the film ends with `write K of N from its byte D: L bytes at byte X.` and no verdict | the machine stood. There is such a line before each call, and before the look at its place, so all that went before it was answered: the Mac holds the card to K - 1 writes, D bytes, and L more that may have been asked for (`judge --far`), also where somebody switched it off there. The call that the line names (K, D and L together; K alone is the write) stays open. It was announced, and nothing says that it went out, or that it was not answered before the next line was there; a card without it passes. What such a judgement shows is that all before it is there, and no more (Astra) |
| the film ends with `all N writes were answered. Now the flush, and everything is read again.` and no verdict | the machine stood behind the last answer: N writes, 0 bytes and 0 more. By the last call's own line a card that lost it would have been good (round 72) |
| the film ends behind `so far: K write(s) were answered, then D bytes of the next one, and L more were asked for.` and no verdict | the writing had ended, and the machine stood before the verdict: these three numbers |
| the film has no line of a write, and no verdict | no call is shown. 0, 0, 0 is what the card is compared with, and no more: a card that is as it was does not show that nothing was asked of it, and for one that is not, the next row (Astra) |
| more is there than those numbers allow, and nothing else is wrong | the monitor, or the film, may have stood before the program did. Then the numbers are the least that was asked for, and the judge without them says which writes are there and whether one is missing among them |
| `NOT CLEAN`, or no last line at all | two things, and they are said apart: the card needed help, or nobody knows whether it did |

**What it does not show.** A cut in the middle of a write (section 9, step 6, afterwards); the card's voltage and its clock, which nobody measures, nor a change of either between two questions; heat, age, and hours of use; a file system.

**How it is seen without the unit.** The program's course over a made-up world, as `board-read` has it, with planted faults. In a guest over QEMU's card: right; a card with another plan; one wrong old byte; a firmware that falls silent at the 29th second, one that is late with the leave, one whose highest rate changes; a request that had to be repeated before the leave; a server that loses a bit of the address,
one that says yes and writes nothing, the first time alone too, one that puts zeroes into the rest of a sector; an owner that ends among the writes. The judge on the Mac is tried on the images that these leave. Each fault has to be found by the one that is there to find it.
Seen on 2027-01-01 over 7a50e3da0, on GitHub's machines (QEMU 11.2, `raspi4b`, a card of 4 GiB with 100 writes): sixteen starts, all as they have to be. An owner that falls silent at 29.4 s, with the half minute over at 31.5 s, is noticed at 32.5 s, and one that stands still at 29.3 s at 38.4 s: no leave, and no byte written. Two were ended among the writes, by the owner and by a card that was pulled, both in the long third write. Each card is held to the film's last line too: the four that lost or spoilt something are bad by it, the two that were ended are good. The writes of a right card take 34 s, nearly all of it the waiting for the film.

**Run on the unit, once and cold, on 2027-01-01** (66335ac13, Stratum 67f83068; the operator's yes to the card's preparation and to this one start). The firmware named the clock as on and measured 100,000,632 Hz, the selector was an output and low, which stands for 3.3 V, and to the fifth question, which it was asked for the first time, it said 500 MHz. So the 800 MHz that the pool's contract allows for are above what this firmware names.
The server had 60906 MiB at 50,000 kHz at the most over four lines: a sixteenth of 800 MHz, and of what was measured 6.25 MHz. That is arithmetic and no measurement at the card. The old bytes were read 39 times in the 30 s, those beside the places too; `health` had no flaw, and the leave came. 104 writes went out in 113 calls with 1,315,293 bytes, were answered, flushed and read back right. No request was repeated, here or in the last line of the server. From the first text to the last line it took 67 s.
It was switched off by ON/OFF 89 s after that. The Mac refused one mount and read every byte: of the 974,496 pieces of 64 KiB just those 103 are others that the list touches, and they are byte for byte what the list leaves. Nothing else has changed, in the first partition neither. So the first row of the table above holds, for these places on this card, and what the section does not show it has not shown.

**Who builds what.** The program, the list, `health` and the Mac's half: leda. The Warden's entry for the real owner with the pool's contract and the leave to write, in a program of its own that no installed image has: Astra. The pair for the notice and the pipe that stops the server stay as in section 12, with the writing program as the one who listens; an end that comes early ends the start.
`card-notice=none` stays with the reading start alone. Each half is reviewed by the other, and both in one audit round, before a card is made.

**Decided between the two.** Astra wanted the five questions and the slower dividers in a reading start of their own first. The leave to write catches on the very start that matters what that one was for, and saves one more start under the assumption of 3.3 V.

## 14. A pool on a card that may be lost, from RAM (voted 2027-01-01, dec-2027-01-01-a-pool-from-ram-first; with Astra, #bare-metal 2791 to 2812; not built yet)

Step 3 of section 11 in its smallest form. A program that starts from RAM serves partition 3 with Stratum's own server, writes one fixed list of files, ends everything in order, reads all of it back through a server
that is started anew, and says so. The power goes by hand, and the Mac looks at the card. Then the same card starts a second time, and finds what the first start has left.

**Why not the installed system.** Nobody can type on the unit, and nothing there can switch the machine off. A login would show a prompt to nobody, and joey, two disks, the pivot, corvus and a session would all run for the first time in the same start: whatever went wrong there, a film would hardly say where.
What a person's files rest on is less: the card's server, Stratum's server on top of it, and the order in which the two end. That is what this step has, as the installed system has it, and nothing beside it.

**What is as installed, and what is not**

| | |
|---|---|
| as installed | `stratumd` itself, born with the file of `card/3` as its descriptor and without a right to hardware; joey's arguments for it, the save by the clock after 5 s among them; the pool as large as partition 3, with the cipher of a person's pool (`xchacha20-siv`, for a processor without AES); the writes through the kernel's own 9P client, over a session that is opened as joey opens it, so that the kernel keeps pages and small writes for a while (`T_ATTACH_9P_LOOSE`); `halt`, its answer, the daemon's end |
| not | no joey, no system disk, no pivot, no login, no home, no corvus (`--corvus-socket` is left out). No program comes from the card. Nobody formats: a pool that is not the one that the Mac has made is not written to. joey's `stratumd` is born under a memory account of its own, and this one under none |

joey takes the pool only beside the system's disk, and stays as it is (Astra). The program has the handoff once more, in its own code, and a host test reads joey's arguments and the program's, and fails for any difference but the one named here.

**The pool** is made on the Mac, with Stratum's own tools, as large as the partition, 63,225,987,072 bytes. It has one file, with the plan's number in it. Measured on 2027-01-01: such a pool has 303,104 bytes that are not zero, in 12 places at both ends. The Mac lays all that the tools have written, zeros too, 1.3 MiB. The key in the image is made with this pool and opens no other. The rest of the
partition keeps what it has, the traces of section 13 among it, as a used disk would. Partition 2 keeps its bytes and is never written.

**The list**, from the plan's salt alone, and made three times: by the program, by the Mac and by Astra's comparison, each with its own code. What they have in common is a text that is written and frozen first, docs/BOARD-POOL-LIST.md: how the bytes come from the salt, every name, where a step begins and ends, kinds and rights, and which states an early end may leave. At most 24 MiB in the first start and 8 in the second. About 60 steps, one after the other, each file closed before the next step begins:

| | |
|---|---|
| lengths | 0, 1, and one byte around 512, 4096, 64 KiB, 128 KiB and 1 MiB; one file of 8 MiB |
| names | folders in folders, one folder with 200 small files, a name of 255 bytes |
| changes | more at the end, other bytes in the middle, cut short, made longer, a new name, a new name over a file that is there, into another folder, removed, a folder removed |
| saves | behind each step an `fsync` of the file and of every folder in which a name has changed. Only when all of these are answered the step counts as *saved*; to close a file is no save. The last three files have none. The end has to leave them saved, and whether the clock of 5 s has done it before nobody can tell (Astra) |

The second start changes files of the first one too, so that blocks are freed and used again over two mounts.

**The course of a start**

1. One session with the card's server, open in the first program from here to the end. As section 13, steps 1, 3 and 4: the owner's five questions, the pool's contract for the clock, the card's server, 30 s in which the slot has been good, `health` without a flaw, opened behind the last look and before the question, and the Warden's leave. The Warden's entry for that start is taken as it is (Astra).
2. During the 30 s the pool is *looked at*: partition 3 is opened for reading alone, a `stratumd --read-only` serves it, every folder is listed and every file is read and compared, nothing that it says may be of damage, the server is ended and waited for. Each look has a daemon and a session of its own. That again, until the time is over. What has to be found the image says, and not the pool: in the first start's image the pool as it was made, in the second's what the first has to leave, whole. Anything else, and nothing is written. So a card that has changed is not written to again with the same image, and a pool that has fallen back to an earlier state is not taken for a new one. A card that still is just what the image wants, after a start that ended before anything stayed, could be started again (Astra): against that stands the yes for each start, and that nothing starts the unit by itself.
3. Behind the leave partition 3 is opened for writing, and the `stratumd` that writes starts. Before it asks for that opening the program notes that something *may* be written from now on: the opening may hang, and a daemon writes when it opens a pool, before the first step. The list, step by step. The console has number and name of each step before it is asked for, and the program waits 0.3 s behind that line, for the film's sake (section 13). The lines of the last three, which have no save of their own, say that `halt` alone saves them.
4. The end, in this order, and each has to be good before the next one begins:

   | | Good is | At most |
   |---|---|---|
   | all files and the session with `stratumd` are closed | each close without an error, asked of the call itself: it sends what the kernel has kept of the file, and nobody else would say that this was refused | 2 min |
   | `halt` is written to its control file | the answer that all is committed. EIO, EROFS and every other answer are not | 5 min |
   | that `stratumd` ends by itself | its status is 0, its last line says `clean shutdown`, and none before it is of damage or of a write that failed | 1 min |
   | `health`, opened anew behind that | no request repeated, none failed, the card not held back | |
   | the pool is looked at once more, as in 2 | everything as the whole list leaves it | 10 min |
   | `health`, opened anew behind that daemon's end | as above. A look that was repeated may still give the right bytes (Astra) | |
   | every handle of partition 3 and the session with the card's server are closed | the server ends by itself. What its status was the Warden knows, and ends with an error for any but 0 | 1 min |
   | the Warden asks the owner anew, and ends | its status is 0, and the list of the processes, read behind that, has neither a `stratumd` nor the card's server, the owner or the Warden | 1 min |

5. The verdict: *THE POOL IS CLOSED AND READS BACK. Nobody writes to the card any more. It is safe to switch off. Whether it stays without power is for the Mac to say.* The last line of the card's server has to be on the film above it: the program cannot see whether it came out (Astra), and says so.

**Why `health` behind the daemon's end.** Its status alone is not enough. Behind the answer to `halt` the daemon commits once more, and where that fails it still says `clean shutdown` and ends with 0 (read in Stratum 67f83068, S29-854L; it is mended there first). The line of section 12 at the close of the pool's file may be out before something fails as well (Astra).
The card's server has counted every request, and nobody else can ask the card for one.

**The bounds are kept by a thread of their own** (Astra). The one that works waits inside of calls that a server may never answer, so another one has the clock, the Warden's output, the pipe that ends with the card's server and the daemon's words, looks at all four at every turn of every wait, and ends the start if the first one is stuck. It gets no call that waits for a file server: the program's types have none for it.
What the daemon says it takes as it comes, for a full pipe would stop that one, and only its six lines are allowed, each once and in their order, the first of which says whether it opens its disk for reading alone: so a flood is over at its first wrong line, or after 400 bytes without an end (Astra asked for a bound). One place in the program says the last line, once, and behind it nobody begins anything: step M is known only when nobody can ask for another one.

**Partition 3 is opened once for each look, perhaps some dozens of times in one session**, and a file of the card's server is open once at a time. The kernel may send the end of a closed file a little later. So EBUSY is asked again for 10 s where the program itself had the file before, and only when that daemon has been waited for and every handle is closed. Between two tries it looks at the Warden, the pipe and the clock, and it says how many there were. Any other error, and an EBUSY that stays, ends the start. No request for data is ever repeated.

**Why a server of its own reads back.** The kernel keeps pages of a session, and a `stratumd` has a cache. Both go with the one that has written. So what the second one gives has come from the card, and the last that happens on the card before the power goes is reading.

**No second try and no way past.** An installed machine asks a failed save once more, and goes on without it in the end, for a person wants to leave (POWER-DESIGN 5). Here a failed save is what the start is for. `fshalt::carry` is not used: it ends in a machine that is switched off. What both share, the daemon's `halt` and its pid, comes from the same library.

**A start that ends early.** From the first wrong answer on nothing more is asked for. To close what the program has is not enough, and the Warden does not help: behind its leave it takes a closed pipe for a program that is done, and waits for the card's server (Astra). And that one lives as long as anybody has its session, a `stratumd` with its file among them. So:

1. The `stratumd` that runs is killed and waited for. That closes its file.
2. `health`, opened anew, has no request that failed for good: a command that was given up need not be over on the card (Astra).
3. The program closes its own handles, the session last. The card's server finishes what it has in hand, for it does one thing after the other, and ends by itself.
4. The Warden ends with 0, and nobody is left.

Only all of it together says that nobody has the card any more, and that no command is under way. A server that somebody *killed* does not say it: the command that it had given to the card may not have been done. So a start that loses its slot's owner behind the leave, where the Warden stops the server at once (section 12), always ends in the last of these lines:

| The last line | When |
|---|---|
| *THE POOL IS CLOSED AND READS BACK. ... It is safe to switch off.* | everything above was good |
| *NOTHING WAS WRITTEN. No file of the card was opened for writing.* | no opening for writing was attempted. That rests on what this program has asked for and on nobody's end: before the leave the Warden takes every end of the server for a fault, a good one too, and ends with an error (Astra). Who still runs is a line of its own before this one |
| *THE TEST ENDED EARLY, AND SOMETHING MAY BE WRITTEN: step K is saved, step M was asked for. Nobody has the card any more.* | the four above were seen |
| *IT IS NOT KNOWN WHETHER THE CARD IS STILL WRITTEN TO.* With K and M, if there are any | an opening for writing was attempted, also one that never answers, and one of the four was not seen, or was not in order |

Behind the last one the unit is switched off all the same, after ten minutes. Those ten minutes prove nothing (Astra): they are there because most of what could still be under way is over by then, and the Mac judges as for any early end.

**What the Mac does.** Before: as in section 13, a digest of each 64 KiB of the whole card before it goes in. After, with the mount refused: every byte once more.

- Outside of partition 3 every piece is as it was.
- Partition 3 goes whole into a file during that one reading. A piece is a hole there only where the Mac has *read* zeros, and nothing is put together from what ought to be on the card (Astra). On 2027-01-01 just 257 of the partition's pieces had anything in them, 16 MiB. Then each piece of the file is compared with its digest from that reading, and the file is closed to all writing. One that is short, or a disk of the Mac's that is full: no verdict. The card is not needed from then on.
- Each look at the pool has a clone of that file, for a check that may write must not change what the next one sees. Stratum's scrub goes over one. Its server serves another, for reading alone, and every folder and every file is compared: names, kinds, lengths, rights, the end of each file, every byte; nothing missing, nothing more, no name twice, and no listing that breaks off. Of what the server says each line has to be one that a whole pool gives, for it serves a damaged one too, for reading, and says so there alone (Astra). It has to end with 0.
  `tools/board-pool-check.py` does less: it scrubs and serves one and the same copy, which it lets be written to, and it counts the files that can be read. So this is a tool of its own, `tools/board-pool-judge.py`. Astra compares with code of her own.
- Stratum's label stands on the disk four times, 256 KiB each, two at either end, and each commit writes one of its first 63 blocks, in all four; the last block is the disk's identity and is written once, when the pool is made (Astra). One good copy is enough for a server: it opens such a pool and says nothing of the rest. A card that loses a bit of each address wrote the two at the far end elsewhere, in a guest on 2027-01-01, and both the program and the files were content. So the judge holds the four beside each other. Generation g goes to block g % 63, so the 63 hold 63 generations that follow each other, or what a new pool has: those that there were, and zeros. One that is in none of the four is missed by that.
  Behind an end in order, which a good `halt` is whatever came after it, the four are the same. Behind an early one a commit may have been under way. It writes the next block and no other, and in one order: the first and the third copy of its reservation, the older map, that map's head, the second and the fourth copy, and then the four of its last label. So the judge takes what such an order leaves, one copy of it not whole, and nothing else (round 74B: it had taken any one block that differs, however old). In the same way the map of the nodes that Stratum's trees stand in is there twice, each with a head that has its checksum, and each commit writes the older of the two and then its head. A mount that finds one not whole takes the other, marks what the trees use and goes on without a word. So the judge reads both pairs before that mount, and asks the mount how many nodes it had to mark. One pair may be broken only where the newest label has just those first two copies.
- For the second start the Mac's picture from behind the first one is the one from before it, for every piece outside of partition 1. What partition 1 has then is checked on its own, against the second image.
- Of a start that ended early: the pool opens and is whole, and the judge says whether what it has is *in order*, *out of order* or *not allowed*, or that there is *no verdict*. What these mean is in the frozen text, by the number of the last sync that was answered and of the last call that was asked for, which the program says before its last line
  (Astra: a step is too coarse, for inside of it there are saves as well). Where that line is missing the film's last saved step takes its place, and the judge says so. None of the four makes such a start good.

**What an outcome means**

| Seen | Meaning |
|---|---|
| the verdict, the last line of the card's server without a flaw, and the Mac finds the list | Stratum's pool stays on this card, for these files, over an end in order. Behind the second start: and the unit can go on with what it has written |
| the verdict, and the pool is damaged, or a file is not what it has to be | what was answered is not there. No system on this card before the reason is known |
| the look behind the writing finds a flaw | the same, seen on the unit. The Mac's file says whether the card has it, or only the reading did |
| ended early, and the pool is in order | the card has a state that the saves allow. One look does not prove in which order they came (Astra). Why it ended is the finding. With the line *not known* no start follows before the reason is known |
| ended early, and the pool is out of order | a reason that nobody knows yet, in Stratum, in the kernel, in the card's server or in the card. Looked for before anything else |
| ended early, and the pool is not allowed | the worst that can be found, and the reason why this step comes before a person's files |
| a piece outside of partition 3 has changed | no further start before that is understood |
| no last line | K is the last save that the film has: the step before the last one that is named, and never one of those that `halt` alone saves. M is not known: a line before a step says what was meant, and not that it was asked for or that nothing came behind it. But where the film has the line that the pool's server answers that everything is saved, `halt` was answered as good: then all that the list leaves has to be there, and no step is asked for |
| the second start finds something else than the first one's end | it writes nothing. The Mac has looked in between, so one of the two looks is wrong, or the card has changed since |

**Two starts, and a question before each.** Between them, and only with the second yes, the Mac puts the second start's image into partition 1, and nothing else on the card changes: every piece outside of it has to be as the Mac has found it behind the first start. Each start is cold, with a card that was out of the slot, and wants a yes of its own, which stands for the two assumptions of section 11 too: that the firmware leaves the clock alone, and that the card is at 3.3 V. There is no second one unless the first is right.

**What it does not show.** A login, joey, the system's disk, a home and its key; a power cut while something is written, on the real card; hours of use, a pool that gets full; the clock and the voltage. That a write went astray inside of partition 3, onto a place that no file has, would be a changed piece and nothing else, and the Mac does not know which pieces a pool may change.

**The machine does not switch itself off.** The bus address fits an AXP228, and neither the device tree nor Linux's driver proves the part. If it is one, all of its outputs but LDO1 go off by bit 7 of register 32H. The other bits have meanings of their own, so it would be read first and written once with these as they were, after the storage has ended, and never again where the answer is unclear (Astra, from X-Powers' AXP228 v1.1). On another part the same write may do something else.
So this step sends nothing to that chip.

**How it is seen without the unit**

- The course over a made-up world on the host, as `board-write` has it, with a planted fault for every line of the tables above. The list, made by both codes, and compared.
- In a guest, over QEMU's card and the made-up firmware: both starts; a firmware that falls silent before the leave and while files are written; an end of a closed file that comes late, and a handle that somebody has kept; a `halt` that is refused; a `stratumd` that does not end, one that cannot even be killed, and a card's server that hangs in a request; a card that is pulled; the faulty cards of section 13 (a lost bit of the address, a yes without a write, zeros in the rest of a sector); a wrong pool, and one with a file too many.
- **A cut behind every request, in the guest.** QEMU can log the writes to a block device (`blklogwrites`). From the card as it was before the start and the first n of these, n from 0 to all, a card is put together each time, and each one is judged as a start that ended early, with the step that was saved by then. The log alone is not enough (Astra): it notes a write that failed like one that was done. So it counts only from a run in which every request was answered as good, one after the other, with one pinned version of QEMU, with zeros and flushes taken along, and when all of it together gives the card of that run byte for byte.
  The idea is that of CrashMonkey for Linux's file systems (OSDI 2018), which found most known faults with few steps on a new file system and a cut behind an `fsync`; that is what this list is. It shows nothing of half a request, of requests in another order, and of what a real card does when its power goes.
  Done on 2027-01-01, on GitHub, QEMU 11.2.0, Stratum 94920b08: 4752 requests in the first start and 1406 in the second, none of them before the partition was opened for writing. All 6160 cards (one behind each request, and the two from before) are in order, and so are 5887 more that were cut *within* a request of several blocks.
  The control, over the same logs: each of the 6158 requests is left out by itself, and the card is judged where the commit that it belongs to has just ended, for the next commit frees what it replaces, and a block that nobody uses any more is missed by nobody. All 6158 are seen: 2576 of labels, 2218 of nodes, 722 of data, and 321 each of the map of the nodes and of its head. With none left out the same 323 places are in order.
  That control judged each card as an end in order alone. As an early end the judge took a lost copy of any older label, or a lost map (round 74B). Since then each label, map and head that is left out is judged as an early end too, and behind each commit all four copies of both labels of the one before are left out at once.
  At first 389 of 552 were not seen. Most of them had been replaced by a later commit before the judge looked, so that control was wrong. But the map and its head were a gap in the judge: a mount that finds the older pair marks what the trees use, and nobody hears of it. Since then the judge reads both pairs, and asks the mount what it had to mark.
  Astra's own comparison, written from the same text and with a build of their own, took the three cards (as the Mac made it, behind the first start, behind the second) and agrees at every point: 226 files and 13,644,893 bytes, then 275 and 12,692,839, in 7 folders each.
- The Mac's whole course over a disk in a file, three times, as before.

**What was refused**

| Way | Why not |
|---|---|
| the installed system with a login now | above. It wants a keyboard, and an end that somebody can ask for |
| joey without a login | joey would get a way through that no installed system has, and the image everything that joey starts |
| a small pool | its second label would lie in the middle of the card, and nothing would show that a pool of the whole partition opens in a time that anybody waits for |
| saving only when asked (`thylacine.commit-interval=0`) | easier to judge, and not what will run |
| Plan 9's way, `fshalt` at a console | the same order, halt the file servers and then the machine, and nobody there to type it |

**Who builds what.** leda: the program, the list, the Mac's half, the rehearsals, `stratumd`'s status. Astra: the Warden's and the owner's side and the check of the package; her own comparison of the files; the power chip. Each half is reviewed by the other, and both in one audit round, before a card is made.

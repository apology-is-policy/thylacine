---
id: sub-cardfs
type: sub
title: "The card server — an SD card's two disks as two files"
parent: moc-userspace
code:
  - usr/cardfs/src/main.rs
  - usr/cardfs/src/lib.rs
  - usr/cardfs/src/card.rs
  - usr/cardfs/src/boot.rs
  - usr/cardfs/src/tests.rs
  - usr/lib/sdhci/src/lib.rs
  - usr/lib/sdhci/src/card.rs
  - usr/lib/sdhci/src/disk.rs
  - usr/lib/sdhci/src/table.rs
  - usr/lib/sdhci/src/model.rs
  - usr/lib/sdhci/src/tests.rs
  - tools/test-card.py
  - usr/card-notice/src/main.rs
  - usr/card-notice/src/lib.rs
  - usr/card-notice/src/tests.rs
  - usr/card-notice/src/strip.rs
  - usr/card-notice/src/words.rs
  - usr/card-notice/src/words.bin
  - tools/bake-card-notice.py
  - tools/host-tests/card-notice-type.rs
  - tools/test-card-notice.py
audit: hard
guarded-by: [inv-i34, inv-i5]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/BOARD-STORAGE-DESIGN.md", "docs/BOARD-CARD-LOSS.md"]
created: 2026-12-28
updated: 2026-12-31
---
## Purpose

On a board the system's disk and the pool are two partitions of one SD card. One
controller, one set of registers, one queue: two stratumds cannot both drive it.
`/cardfs` has the card alone and serves each partition as a file over 9P2000.L.
joey opens the two and each stratumd is born with its one, open
([[sub-stratum-boot]]). Why a server, and why no protocol of its own:
[[dec-2026-12-28-one-program-has-the-card]].

It is three layers, and only the outermost makes a system call:

| Layer | What it is |
|---|---|
| `usr/lib/sdhci` | the controller and the card (`card.rs`), the partition table (`table.rs`), one extent as a run of bytes (`disk.rs`). Registers and a clock come in as the trait `Regs` |
| `usr/cardfs/src/{lib,card,boot}.rs` | the 9P half: `Server`, the two disks behind `Disks`, the words it is started with, the loop that talks |
| `usr/cardfs/src/main.rs` | the program: a libdriver driver that maps the registers, posts the service and says `READY` |

So the same code runs over a made-up controller on the host, over QEMU's and over
the board's. The host model and the emulated Pi have both run.
The 4096 MiB QEMU comparison at `2377f7151` passed with a matching
disk digest before and after the run, and again at `3476b4ca3`, with an input clock that it knew only the bounds of too. On the real board (2026-12-31, 46904bb62, read-only) it read 242 places, 2,246,972 bytes, without a wrong one, and ended with the fault that is told below (**It ends in order**), so that start does not count. Mended, it read them all again the same day and ended in order. On 2027-01-01 (66335ac13) it wrote there for the first time: 104 writes of partition 3 for `board-write` ([[sub-board-owner]]) at 50,000 kHz at the most over four lines, none repeated, and the Mac found them on the card when it had been without power, and nothing else changed.

## Contract

- **Started by the warden** for `brcm,bcm2711-emmc2`, with the register window, no
  interrupt and no memory for devices. `argv` has four words, or five: the name, libdriver's descriptor,
  `emmc2-hz=<least>-<most>`, `emmc2-io-mv=3300`, and `read-only` where nothing may be written. Two different rates are taken for reading alone, so without that word they end the program; a server that writes has one rate at both ends (the QEMU fixture) or the pool's word below. The controller's
  input clock lies between the two rates as long as the server lives: above `most` the card is driven faster than it bears, and below `least` the controller may hang.
  Anything else ends the program before it maps a register (`boot::told`), and so do bounds for which no divider makes 200 to 400 kHz out of every
  rate between them, before the controller is touched (`Input::is_fit`; 71 to 140 MHz has one, 350; a sample over and times the root of two has none).
- The writable owner rehearsal has exactly three arguments after the grant,
  `emmc2-pool-hz=71000000-140000000-800000000 emmc2-io-mv=3300 notice=3`.
  This one word binds both identification bounds and the transfer ceiling.
  Dropping the ceiling or notice, changing the voltage or substituting
  `read-only` fails in `boot::told` before MMIO. The caller must supply
  the notice pipe. No physical launch selects this form.
- **With `read-only`** no command that writes goes to the card (`Card::only_read`): the pool opens for reading alone, as on a card that takes no writes, and joey, which opens it
  for writing, does not start from it.
- **`/srv/card` is a byte service** (`DMSRVBYTE`): joey attaches to it with `SYS_ATTACH_9P_SRV`, and a read here waits.
  Posted without that bit, the open itself would attach, joey's attach would be refused, and an empty ring would look like the client's end.
- **`/srv/card` serves one client in its life**: the first program, by the pid that
  the kernel names (`t_srv_peer`). The listener is closed then. The name stays, and whoever opens it later
  waits five seconds for nobody.
- **Two files**, `2` (the system's, for reading) and `3` (the pool's), each open once
  at a time. They begin and end where their partitions do. A write past the end is refused whole;
  a new size, a creation, a removal, a truncation and `O_APPEND` are refused. The pool of a card that takes
  no writes opens for reading alone (EROFS). The mode is 0600 for both files, whatever can be written: it says who may open
  one, and the kernel answers EACCES out of it before the server is asked. Until 2026-12-29 a disk that takes no writes had 0400,
  so its EROFS reached nobody; the first write-open probe on the emulated board showed it.
- **A third, `health`**, for reading alone (dec-2026-12-31-the-cards-server-says-how-it-is; BOARD-STORAGE-DESIGN 13): how the card has done so far, for a program that is about to write and may not go by the console's text. One line,
  `repeated=N failed=N held-back=N khz=N lines=N`, always these five in this order, the numbers behind the last line (`Disks::health`). It is made when the file is opened and every read of that open gives the same bytes; the next open makes it anew. The card hears nothing of it and no count goes back.
  One open at a time, for there is one text. EROFS for any other way to open it, EBADF for a Twrite and for a Tfsync, which would ask the card. Its qid is 0x100, no partition's number, its mode 0400 and its size 0. No name is ever listed. In an installed system joey alone has the session's root, and lets it go.
- **The start says how long it took**, `card start N ms`, behind the lines that name the card: from the reset of the controller to the first sector. The Warden's ten seconds begin before that.
- **`Twalkgetattr` gets ENOSYS.** The kernel caches a mount that answers it, and a
  disk out of the kernel's memory would live on when the card is gone.
- **A Twrite is answered when the card has programmed the data.** The card's own cache is off, and a card that comes
  with it on is not taken, so a Tfsync asks for the card's status. After a write or a flush that failed, every later
  Tfsync fails until the machine starts anew, also when the card just takes no writes.
- **It dies once.** `restart = never`: whoever had the files keeps dead ones, and
  the machine says that it wants a restart
  ([[dec-2026-12-28-one-program-has-the-card]]).
- **It dies with its Warden** ([[dec-2026-12-29-stop-at-once-when-nobody-vouches]]). Its stdin is a pipe whose other end the Warden alone holds, and nobody writes to it. `keep` asks before a register is touched that there is nothing to
  hear on it, so `/dev/null`, a pipe that is closed and a byte are no start; then a thread reads there (`kept`), on a stack whose pages are all there before it starts, and whatever comes ends the process, by `t_exit_group`. That thread says nothing and shares nothing. It is
  not the one that speaks, which may wait a minute for the console.
- **People hear of its end** ([[dec-2026-12-29-what-people-see-when-the-card-is-gone]], `docs/BOARD-CARD-LOSS.md`). With the word `notice=3` its descriptor 3 is the end of a pipe that somebody
  reads. `heard` asks for that before a register is touched, and nothing here uses it again, not even to close it: it goes with the last thread, when no command can go to the card any more. The Warden has the only other
  writer, and closes it right behind its readiness line. The word does not go together with `read-only`. `/bin/card-notice` is what joey starts at the pipe's other end for the text console ([[sub-stratum-boot]]): it waits for a hang-up without anything to
  read, asks once more by a read that has to give 0, writes the voted sentence in one call and ends. A byte, an error or a descriptor that is no pipe is a line in the log and never the sentence. The sentence is `card_notice::WORDS`.
- **It ends when the card is gone** (`End::Gone`): the answer to whoever asked, why, the last line, and an exit with an error.
- **It ends in order when the client has let go of its files and closes** (`End::Closed`), also behind an answer that cannot be written any more. The kernel sends the Tclunk of a file that is closed without waiting for the
  Rclunk, and may take the line down at once. The first real board that read its card (2026-12-31) ended behind its last comparison with "the client does not take its answer", and the comparison was void: consistent with a line that was down before the last answers, which the server called a fault. The film does not show which answer it was.
  So a clunk of the kernel's length that was done, and whose answer cannot be written because the line is down (`Line::says`: a poll with the hang-up and the error, for a write that fails has no error of its own for this), is no fault. From there on only more of
  them may come, then the end on the border of a message. Any other answer that cannot be written is `End::Broken`: a read's, a write's, a refused clunk's, or any on a line that is there and takes nothing. What is asked behind the close is not done. An answer that the line took counts as given, also if nobody read it.
  A client that goes with a file open ends the server with a fault (`Server::in_use`): the kernel hangs up in the same way on a session that it has given up, and builds no Tclunk for it.
  A broken end says why, in a line that has its own place, and then the last line, how the card fared, as an orderly end does.
  In a guest (QEMU's Raspberry Pi 4, 2026-12-31) a server that waits before its first Rclunk behind the data until the line is hung up loses that race every time: the one of 46904bb62 ends with the board's sentences, this one in order.
  No guest of ours has ended like that without such a hook. Whether each of them was faster than the close, or only never failed a send, was not measured.

## Mechanism

`Card::start` resets the controller, raises 3.3 V, and identifies the card at 200 to
400 kHz (this chip can hang at 100), whatever the input is between its bounds. Between two writes to a register there are 20 us then, four rounds of the slowest clock, for the true rate is not known. With an input that may leave its pair they stay that far apart for good, for it may fall and nobody says so; under 200 kHz at the card the controller can hang all the same. It refuses what it does not drive with a sentence: a card of the first version, one of
standard capacity, a locked one, one that does not run at 3.3 V. Then 25 MHz, and
with `Pace::Best` four lines and High Speed, each only if the first sector then reads as before.
A start at its best that fails on the way is done once more from the reset on, with one line at 25 MHz, and
`held_back` keeps what went wrong for the console: a slow disk is better than none.
All of it together has one end (`START`, 8.5 s: both tries, every way back, and the first sector, which `Card::first` keeps for the
partitions), for the Warden waits 10 s for READY and then ends the server without a reason. If the second start fails for want of time, what went wrong with the first is told. On the
made-up card, which needs 1.9 s to get up there, no start takes longer than 8.6 s, with one kind of fault anywhere and with three at once.
What comes behind a CMD55 is sent only when the card's answer says that it took that (`next_is_its_own`), as Linux does: without it CMD42 is the card's lock and CMD6 another switch.
There is no way to 1.8 V in it: a card that is switched stays there until its power goes, and the slot's
power cannot be cut on this board. So the card is asked which bus modes it has (`level`: CMD6, which switches nothing), behind CMD7, with the slow clock and before any sector: one at 1.8 V names SDR50, SDR104 or DDR50. Only 0x8001 and 0x8003 are taken, and the same one each time it is said.
Another answer or none is `Error::Level`: it ends the start without the careful second try and says to take the card out, for a restart does not cut its power. A question that never went out, for the controller's lines were taken, is asked in the second try. With an input that may leave its pair (`never_above` over `most`) there is no second try once the slow clock has been left (`may_wake_it_anew`): it would wake the card at a clock that only the pair makes a slow one. A start that fails takes the clock from the card, wherever it fails once it drives the controller (`begin`, and `start` for the first sector), so also one that never came to the question; only a controller that is not driven here, or hangs in its reset, or whose input no divider fits (`Input::is_fit`, before any register), is left as it is. The console gets the word ("the card names no bus mode of 1.8 V (8003)"). It is the card's word and no measurement, and it comes behind the identification. What comes behind the identification is divided for `Input::never_above`, the highest rate that the input clock may ever have, for nobody can promise that the firmware leaves it alone; the identification needs the narrow pair. The ordinary rate word uses the pair's upper end (`Input::between`). The owner pool word sets 800 MHz independently, giving divisors 16 for High Speed and 32 otherwise. Both retain 350 for identification with the CM4 pair. For the same reason a card with extensions (CMD48) is asked whether somebody has left its
cache on (`is_cached`), and 1.2 s are given to each of the two looks, for the standard allows the card a second. One that has the registers and does not give them may
have it on, and is not taken either, as Linux does not.

Everything is by polling, in blocks through the data port, up to 256 to a command. A long read ends with the
controller's own CMD12, which this chip sends asked or not. A long write ends with one that `write_once` sends,
for its answer is the only place where one of the blocks is complained about.

A request has 30 s (`REQUEST`), whatever it is made of (`Disk` puts its pieces into one `Card::request`): the controller's own limit would be 45 minutes for each block. Then
it is not waited for and not tried again. The way back from a fault comes on top, five seconds for a card that is still busy, so that the next request finds a card. `over` is the end that holds, `within` narrows it. `took` says how long it was, and `OnCard::tell` names a slow card on the console.

**Two kinds of error, and that is the centre of it.** `Card::tried` decides by who
says it:

- *The way there* (no answer, a wrong checksum, no data in time): the lines are
  reset, the card is asked where it stands until it is ready (`recover`), and the
  command is done again, three times in all. Blocks written twice are the same
  blocks.
- *The card itself* (`Error::of_the_card`: its status has an error bit that is not
  22 or 23). It says so once, in one answer. A write is not tried again, because the
  error may be about any sector and a second try that goes well would hide it. A
  read is, since whatever was before it was over and without one. What the card finds while it sends stands in its next answer, once: so a read ends with a CMD13 of its own, or that
  answer would be the next write's, and no flush would ever say yes again (round 54A, F1).

**Good bytes do not say what they took**, so what was good only with help is counted, with the last cause (`Card::repeated`): a try that was done again, a first CMD8 that nobody heard, a read that got its CMD12 from
the driver, and COM_CRC_ERROR behind good blocks. A request that comes to nothing after every try is counted beside that (`Card::never_good`), at the one place that each of them leaves by (`tried`). `OnCard::tell` says it at the first and each time the count has doubled. `boot::last` always leaves a last line when the client goes (`Whole`): the pace, and either
`no request had to be repeated` or `NOT CLEAN` with why the card is held back and what was counted, both kinds. The first of the two is said of nothing else, for whoever looks for a clean run looks for the last such line. The line at the pool's end has the same words and speaks for the time until then, so a last one behind it may still say `NOT CLEAN`. One
that is missing says nothing. A wire that loses every tenth block brings right bytes too, and so does a card that runs on one line because the others are broken (round 57B, F1). And a client that
hears of an error may go in order as well: without the second count a card that had failed three times running was told of as a clean one (57C, F1).
On a machine that runs from the card the client does not go before the power does, so that line never comes there (seen on the emulated Pi, 2026-12-29). So the same words come when a file that was open for writing is let go, which only the pool's can be, by
a clunk, a removal or a new session's Tversion: `the pool's file is closed: `, and then the line. The pool's stratumd is the only one that writes and ends at every shutdown. It is said once.

So each answer is read before the lines are reset, also by a driver that comes late
and finds an error of the data beside it (`failed`). Two things are excused (`excused`). A write that ends
with the card and has more than one sector may be answered with OUT_OF_RANGE at its end, by a card that looks at the next sector before it is told to stop.
A read whose blocks have all come may be answered with that anywhere, and with bits 22 and 23, for a CMD12 of the controller's that was one too many (`BESIDE_THE_BLOCKS`); and
a card that is still sending a millisecond later gets a CMD12 from the driver (`ready`). Before the blocks have come nothing is excused, so a card that has fewer sectors than it says is told by its own word (round 54C, F1).
The two looks at the cache end with a CMD13 as well (54C, F2).

**The disks do not wait for the console.** Who writes to it can be held for as long as a trusted panel is open.
So an answer goes out before anything is said about it, and from READY on the server only leaves its sentences
(`Said`: 32 places, one for the pool's end, one for a fault that ends the serving and one for the end), which a second thread puts on the console. When the server ends,
that thread has five seconds for what is left.

**A card that is gone stays gone.** Taken out, silent for three tries, or in a state
that only a newly started card has: nothing is asked of whatever is there, for it is
another card or has forgotten its address. A slot whose line means nothing
(`broken-cd`, the uConsole's) is not listened to (`Slot::Mute`).

`Server::answer` takes one whole message and makes one answer. The longest has a Twrite's head and 31 pages,
so a client that fills it writes whole sectors; with a round number each piece of a
long write would end inside a sector, which is then read first and written twice.
`Disk::write` does that reading for the first and the last sector of a request.

## Data structures

- `Card<R>` — the registers, the card's address and size, the clock that it has now,
  `gone`, and `lost`: the first write or flush that failed, which is never cleared.
- `Disk` — an `Extent` and whether it takes writes. It cannot be made to reach beyond
  the extent.
- `Server<D>` — a fixed table of fids, each a node and how it was opened, the size of
  message that was agreed, and the 96 bytes of `health` (`Numbers`) as they were at its open. No path and no name is kept.

## Concurrency

One thread serves, one request after the other; one speaks, and one waits for the Warden's end. An answer to a Tflush therefore comes when
the request that it names is over, and a Tfsync speaks for every write that was
answered. From `READY` on nothing is allocated: its buffers are static and its
sentences are made on the stack, for memory may have to be got from the very disk
that it serves. And no page is still to come: `memory::have_own` ([[sub-libthyla-rs]]) has the image read and the
buffers and 64 KiB of stack committed before it, or the program says that there is no room and ends; and the speaking
thread is made with its whole stack committed, or not at all.

## Invariants enforced

- [[inv-i34]] — it has one register window out of the warden's grant and no way to
  ask for more. It changes no clock, no supply and no pin.
- [[inv-i5]], and I-6 of ARCH 28 — the system's file is opened for reading by joey, and the
  kernel holds the stratumd to that. The server refuses writes to it as well.
- I-14 of ARCH 28 — it sees both pools' blocks and cannot change one without Stratum's
  noticing.

## Error paths

The controller thread takes a checked [[sub-libdriver-grant]] clock
before mapping EMMC2. The speaker has no access to its history. A lost
clock or stalled spin after acquisition ends the entire process, also
during card setup. No request is retried and no speaker drain delays
withdrawal. Such an exit voids the RAM comparison.

| What | What the client sees | What the console says |
|---|---|---|
| a word, the table, the card or the controller does not fit | nobody at `/srv/card` | a sentence, and no `READY` |
| a command fails on its way three times | EIO | the card's sentence, 32 of them at most |
| the card says an error to a write | EIO, and EIO for each Tfsync from then on | the same |
| the card takes no writes | EROFS for who opens the pool to write | that it does not, at the start |
| the card is slow | nothing up to 30 s for one request, then EIO | how long one took, and which: read or write, how much, where on which disk; at 2 s, and each time that it doubles |
| a transfer is good only when it is done again | nothing | how many so far and the last cause: at the first, and each time that they double |
| the client goes in order | nothing | how many were repeated, or that none was |
| the card is gone | EIO, and then a connection that has ended | that it is, and the last line |
| the Warden ends | a connection that has ended | nothing: nobody may wait for the console then |
| nobody holds the other end of its stdin | nobody at `/srv/card` | a sentence, and no `READY` |
| `notice=3`, and descriptor 3 is no pipe that somebody reads | nobody at `/srv/card` | a sentence, and no `READY` |
| the pool's file is closed | nothing | the last line's words, behind `the pool's file is closed: ` |
| the client breaks the protocol, or goes with a file open | the connection ends, both disks with it | why, and that a restart is what helps, then the last line |

## Performance

Not measured. Four lines at 50 MHz carry at most 25 MB/s. The price of the two switches
beside a virtio disk is to be measured on QEMU (design, section 8).

## Prosecution

- **Can a flush say yes over a write that is lost?** Only if the card lies. Every answer of
  the card is read before it can be asked away, and `lost` latches.
- **Can a request reach another partition, or the firmware's?** An offset and a length are held to
  the extent before a command is made, with sums that cannot wrap; a table whose
  entries overlap or leave the card is refused whole.
- **What does the firmware's partition rest on?** On this program alone. It is
  checked, not served, and the server has the whole card.

## Seams

- The interrupt, ADMA2 and CMD23 come later, each to give the same bytes as the step
  before. The line is shared with the WiFi's controller (BOARD-MEMORY-DESIGN 21).
- An eMMC module instead of a card is another start sequence.
- Starting it again under a living system wants the clients' side first.

## Caveats

- **The rate and the voltage are somebody else's word.** Nothing here can measure the input clock. The
  board's service has to say it, and a QEMU build of the warden says one that is made
  up.
- **The made-up card is written by the hand that wrote the driver.** What both take
  for granted wrongly no host test sees. QEMU's controller is the first judge that is
  not ours, and a real card the second.

## Tests

`tools/test-card.py` runs both crates' tests on the host: a controller and a card that
are made up (`model.rs`), with each fault of the design's section 6 at each step.
`--mutants` plants 414 faults in the driver and the server. The close of a line has two tests: at each whole answer with what may follow, and at each byte of the last two (`the_two_clunks_at_each_byte_of_the_close`). (A new refusal can answer an older test for it: when two different rates were refused to a writer, the test of the malformed ones passed for that reason alone, and three planted faults went by unseen. It asks as a reader and wants the very error.) That every page is there before `READY` has no test on the host, and neither have the thread that waits for the Warden and the poll of a line that is down (what is made of its bits has one): a guest has to show them. The thread was seen on the emulated Pi 4 with the packer's archives of b331ab159 ([[sub-board-owner]]), with a server that has no such thread as the control. A guest is also what told that a build did not start at all, for a call that the kernel refuses (101e9af86).

`tools/test-card-notice.py`: nine tests and 28 planted faults, over a pipe that is made up and a strip in memory. It also holds `tools/interactive/gfx_notice.py`, with which two scenarios read a guest's screen, against the painter. In a guest (QEMU's Raspberry Pi 4, 2026-12-29, 82820d8ef): with descriptor 3 held through two starts, a long read and `fshalt` the sentence never came, with this program killed it came 0.2 s later, once, and with the card pulled out 1.7 s later, once: that is this program's own way out, behind the last request that failed for good. The Warden of those runs kept a writer; with the one that lets go behind its readiness line the kill gave the same (b26863f80).

**The strip for a screen** (`usr/card-notice/src/strip.rs`). Whoever paints it needs no font: the sentence is one alpha picture for each of a display's five scales, 77 KB, baked by
`tools/bake-card-notice.py` out of the face, size, box and whole advances of the trusted screen's label ([[sub-lictor]]). `strip::paint` gives every pixel of a strip once, the sentence in the middle, of one
that is too long the start. It begins on a whole pixel of the layout, as the trusted screen's does. The test tool draws the same sentence with Lictor's own `typography.rs` and compares: at 100 and 200 per cent no pixel is further off than one level of a colour, which happens in
one and two pixels, where letters touch and Lictor rounds twice. The baker needs fonttools and is run by hand; `--check` says whether what is there is what it bakes, and the words it was baked for are a test.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

---
id: sub-board-owner
type: sub
title: "The board's owner — who vouches for the SD card's slot"
parent: moc-userspace-boot-chain
code:
  - usr/board-owner/src/main.rs
  - usr/board-owner/src/physical.rs
  - usr/board-owner/examples/cm4-write-owner.rs
  - usr/board-owner/Cargo.toml
  - usr/board-owner/src/lib.rs
  - usr/board-owner/src/machine.rs
  - usr/board-owner/src/tests.rs
  - usr/board-owner/examples/qemu-owner/main.rs
  - usr/board-owner/examples/qemu-owner/firmware.rs
  - usr/board-first/src/main.rs
  - usr/board-first/src/lib.rs
  - usr/board-first/src/tests.rs
  - usr/board-read/src/main.rs
  - usr/board-read/src/lib.rs
  - usr/board-read/src/tests.rs
  - usr/board-read/src/machine.rs
  - usr/board-read/src/write.rs
  - usr/board-read/src/write/tests.rs
  - usr/board-read/src/board-write.rs
  - usr/board-read/src/hand.rs
  - usr/board-read/src/board-pool.rs
  - usr/board-read/src/worker.rs
  - usr/board-read/src/pool.rs
  - usr/board-read/src/pool/list.rs
  - usr/board-read/src/pool/work.rs
  - usr/board-read/src/pool/course.rs
  - usr/board-read/src/pool/tests.rs
  - usr/lib/vcmail/src/lib.rs
  - usr/lib/vcmail/src/tests.rs
  - tools/test-board-owner.py
  - tools/test-board-first.py
  - tools/test-board-read.py
  - tools/board-read-card.py
  - tools/test-board-write.py
  - tools/test-board-pool.py
  - tools/board-pool-ramfs.py
  - tools/test-board-pool-ramfs.py
  - tools/board-pool-card.py
  - tools/board-pool-judge.py
  - tools/test-board-pool-judge.py
  - tools/board-write-card.py
  - tools/board-write-ramfs.py
  - tools/test-board-write-ramfs.py
  - tools/test-mailbox.py
audit: hard
guarded-by: [inv-i34, inv-i15]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/BOARD-STORAGE-DESIGN.md sections 11 and 13"]
created: 2026-12-28
updated: 2027-01-01
---
## Purpose

On the uConsole nobody but the firmware can say at which voltage the card's slot runs and how fast its controller is clocked.
`/bin/board-owner` asks it, and the card's driver ([[sub-cardfs]]) starts only on its word (vote 44). The guest query exercised the owner alone.
The read rehearsal bypasses it. A physical comparison still needs independent slot evidence.

## Contract

[[sub-warden]] starts it with the mailbox's page, 4 KiB for devices, and one word behind the grant.

- `record=3`: it asks once and says the four answers. When they are good it waits 5 ms and asks once more. Only when the second answer is good too, and the same
  but for the measured rate, it writes the 16 bytes of [[sub-emc1]] to descriptor 3, closes
  that, and says `READY`. A switch that stands elsewhere at the second question shows there. One that moves behind it is found by the next question, up to a second later, and what was before the first answer, nothing here says. It asks again a second behind each answer, and at once for a `?` on stdin, which a good answer turns into `SAME`.
- `ask-only`: it says the answers of a minute, those that are not good too, and vouches for nothing. This is meant for the first start of the unit.

The QEMU example accepts `pool-record=3` with no hardware allowance.
The separate `cm4-write-owner` RAM example accepts only that word.
Both physical entries use the same mailbox page, one DMA page and
no controller access. The executable fixes the parser and the query.
`own_pool` supplies the separate `PoolClock` commitment for identification
and the lifetime ceiling, adds the supported maximum on clock 12, checks all five tags
through [[sub-emc1]] and keeps the same settlement and renewal loop.
The maximum must cover the measurement, stay within 800 MHz and remain
identical across both initial observations and every later answer.
A change withdraws stdout before diagnosis, even on an idle check.
The ordinary physical task parser still rejects the pool option.

**Its word holds as long as its stdout is open.** An answer that does not fit, or none, closes stdout before a sentence goes to the
console, since the console can make who writes to it wait. Then it ends, and nothing starts it again. The end of its stdin
means that the Warden is gone, and it goes too.

## Mechanism

`usr/lib/vcmail` is the channel: one question at a time in a page that both sides reach, three seconds for an answer (vote 46) and one last look at
its end. After a question without a good answer the page is the firmware's for good, and nothing is asked any more
(`Error::Lost`). Where the firmware finds the page comes from the tree's `dma-ranges` for `soc` (`for_the_firmware`), and without
that property, or with another number of cells, the program ends: there is no address to fall back on.

`usr/board-owner/src/lib.rs` makes no system call. `own` asks, then `look` or `hold` runs over a trait that is the Warden in a guest and a list
of what happened in the tests. Before `own` begins, the second thread is made and then each page is there (`memory::have_own`), and nothing is allocated any more: the machine's disks live no
longer than this program.
While its word stands, who vouches says nothing: a trusted panel holds the console for as long as somebody leaves it open, the Warden's next `?` would find nobody, and a healthy server would be stopped (round 58, F1). Of each answer that took longer than a tenth of a
second and than any before it (of the two in front of the word, the longer one), it gives the number away (`slowest`), and a thread that vouches for nothing says it (`tell` in `machine.rs`, a [[sub-libthyla-rs]] `ServiceWorker`). Nobody waits for that thread, at the end of the program neither. The next question comes a
second behind the last answer. Who only looks asks 60 times or for a minute, whichever ends first, and says how long that was: the Warden ends it after 75 s, and a firmware that takes seconds each time
would never have come to the line that says so (found by Astra, #bare-metal 1386).
`machine.rs` is that Warden in a guest: the two pipes, the record, the console.

`examples/qemu-owner` is the owner over a firmware that is made up, for the emulated board, whose own firmware does not know the slot. Everything above the
mailbox's registers is the program that a board gets (`Channel`, `own`, `machine.rs`), so that the Warden's side and the loss of the word can be rehearsed. It takes no
grant, says `QEMU ONLY`, and goes wrong as `/chosen/thylacine,owner-scenario` says: `good`, or so many good answers (two are used up before the word) and then 1.8 V (`high-after=N`), a refusal
(`refused-after=N`), silence (`silent-after=N`), an owner that lives and does nothing (`stuck-after=N`), or 1.8 V and a console that holds the owner's reason back for half a second (`slow-after=N`, `Held`). With `faster-after=N` all answers stay as they were but the highest rate of the pool's fifth question; an owner that is asked with four has no such scenario and refuses the word. In `late-after=N` nothing is wrong: each later answer is good and takes 2.2 s, and 8 ms more than the one before really took up to 2.9 s, so that the owner has a new longest one to name each time. (Counted from what was planned, one answer of an emulator that stood still for a moment was the longest for the rest of the start: round 61C, F6.) With `-into=N` it goes wrong so many seconds behind the second good answer, with which the word begins: the owner asks by itself each second and whenever the Warden does, so a number of answers is no time. With `-at=N` instead of `-after=N` it goes wrong at the N-th second of the counter that `date` reads too on a machine without a clock of its own. Before the first wrong answer the example says what is wrong (`QEMU ONLY: the slot is switched from now on`): from there the rehearsal measures how soon it is found out. `unsaid` is `high` and `still` is `stuck` without that word, for a loss under a trusted panel, where it could make the owner wait.
`board-owner fill-log` of this example, which anybody may type, only writes 400 short lines into the log: what the kernel keeps of it under an open trusted panel (8 KiB, [[sub-kernel-cons]]) is full then, and the next line has to wait. `board-owner save-often FILE` writes a line to FILE and has it saved, twice a second until that fails.
It must be in no image for a board.

`usr/board-first` is `/bin/joey` of the image that only asks, for the emulator and for the unit: it starts `/bin/warden` once, which is
[[sub-warden]]'s `cm4-query` there, with `T_CAP_HW_CREATE` and nothing else, looks each 100 ms for its end, at most 90 s, says how it ended and stays. A
Warden that still runs is left alone: nothing else in the machine wants what it holds. No other image has this program.
Without a clock that can be read nothing is started, and a clock that stands still ends the wait: `sleep` reports no failure on one.

`usr/board-read` is `/bin/joey` of the image that only reads a card. It starts `/bin/warden` once, waits for the whole line `STAYING`, the end of that
output and a Warden that still lives, and attaches to `/srv/card` once. That each read is one of the card, and not of the kernel's memory, rests on [[sub-cardfs]] refusing
Twalkgetattr: the kernel keeps pages of a strict session too when the server has answered that. An open for writing has to answer EROFS. Then it reads both partitions at the places of `plan` and compares every byte: both ends, past the end, the middle, across the
borders of sectors, a run of 1 MiB, 64 scattered sectors, and each sector whose number has one bit alone or all below it, where a lost bit of the address shows.
A byte that is wrong on purpose has to be seen. Behind each read it looks whether the Warden still runs, since nobody asks the owner without it. It closes the whole session, which ends the server, and only a Warden that ends
with 0 behind that makes the comparison count, for the owner is asked once more there. Before `THE CARD READS RIGHT.` it says how many bytes that were, some 1.1 MB of each partition,
and that the last line of the card's server has to say whether the card needed help for it: good bytes do not show that. Any other end is said to be void. A read that never comes back leaves the machine without a verdict.
Behind the verdict it says whether anybody has the slot without a Warden (`alone`). It looks at the processes by name, `cardfs` and `board-owner`, once the Warden has ended (`left`; that is waited for as long), up to 50 times with a tenth of a second between, by count and not by the
clock, for the clock may be what was wrong. The close alone ends the server, with the pipe or without it, so a reading that went wrong looks before it closes, up to five seconds long for the Warden and then as long for the others, and the sentence then says `That was seen before the session was closed.` (round 58, F2; that the Warden's end may be seen a moment later than the server's is Astra's, #bare-metal 1421).
A reading that was right is void too when the Warden has ended before the close. It looks once while the card is served too, and says which of the two it saw then: a list that never
had the server's name proves nothing by not having it later, and is said to say nothing, and so is one that was read where no card was served.
The keeper of a shutdown lives on and is not meant.
Of the reader's 60 seconds for startup, [[sub-warden]] allows 10 each
for the owner and server and eight for a fresh confirmation before
publication. Live challenges and the check after a clean exit each
have the same eight-second bound. Any loss still voids the comparison.
The whole run has one clock, which is looked at behind each call that may block and before anything is accepted. An answer that comes late is none, and a clock
that shows 0, an earlier time or the same time twice voids the run, whatever it shows afterwards. The start has 60 s, the session with all reads 600 s, the end 60 s.
`tools/board-read-card.py` makes the card's image and the line for `/board-read.card` in the RAM image (a salt and the two sizes). It has the pattern and the list of
places for itself, writes those sectors alone, and never opens a device. It makes both files or none, and opens neither by name a second time. The two lists are compared by the test. An image that is smaller than the card leaves
the highest bits of the address untried, and only its `--mib` says so.

**The one that writes** (`board-write`, the crate's second program; [[dec-2026-12-31-a-write-without-a-pool-first]], BOARD-STORAGE-DESIGN 13; it has run in guests, and on 2027-01-01 once on the unit). It shares the reader's half of the machine (`machine.rs`), its clock and its end. `write::List` is every write in its order, 104 on the
card of the unit; `List::sector(s, k)` is what a sector holds behind the first k of them, made anew each time from two salts, so nothing has to be kept. All that is written goes through `Way::put`, which takes the next piece alone: number, place, length and every byte. It is asked for five wrong ones and one right one over a
sink that counts, before the card is touched for more than reading. The line of the card has its numbers as a partition table has them, below 2^32 together and without a nought in front, or there is no plan. A list in which a write leaves one of its sectors as it was at some time before is no plan (`List::tells`; one of 64 has that, where a write has a single byte of a sector): nobody could see that write there. The program refuses it before the Warden is started, and the tool when it makes the card and when it judges.
Before each write but the first its place is read and compared, so one before it that did nothing is seen; behind `health` and the leave nothing is read any more, for a repeat there would be one that nobody asks about (Astra). Every request is followed by three looks: the clock, the Warden, and the pipe that ends with the card's server.
The leave to write: the old bytes read whole and for 30 s, counted from the moment at which the Warden's `STAYING` was received (what its start took is no time that the slot has stood; Astra), `health` ([[sub-cardfs]]) without a flaw on four lines at 25 or 50 MHz at most, then a pipe with nothing in it (a word that is there before the question is no answer to it; Astra), one `?` to the Warden and its `WRITE` with the end behind it within 18 s. The verdict has three forms: given back, nothing written, ended early with how far it was: writes answered, bytes of the next one answered, and bytes more that were asked for (`Far`). One call is one message to the server (`CHUNK`, 31 pages): the kernel cuts a longer one there, and its answer would leave out a first half that was taken (round 69). A short answer counts for what it says, and ends the writes. Before each call, not only before each write, there is a line with the write's number, how much of it went before, and how much this call has: where the machine stands and no verdict comes, the last line on the film has the three numbers for the judge (round 71: one line for a write of nine calls made a good card look bad, and a bad one good). It comes before the look at the call's place too, and behind the last answer there is one more, before the flush: no request but a write goes out while the last line names a call that was answered, or a card that lost that call would pass (round 72). A film has the monitor and not the console, and that is painted ten times a second: behind such a line the program waits for three tenths of a second (`SHOWN`) before the card is asked for anything, and where the writes have ended it says the three numbers at once, before it waits for anybody or closes the session (round 73). Behind that wait it looks at the clock, the Warden and the server once more, before a read and the flush as before a write. The tests work out at every request what a film would have by then, and want it to be what was answered. The last call that a film names stays open all the same: a machine may stand behind its answer and before the next line is painted, and nobody acknowledges a painting (Astra). So such a judgement shows what went before that call, and no more. Partition 3 is open for reading alone until the leave, and opened anew for writing behind it.
`tools/board-write-card.py` lays the old bytes and judges two images of a card, from before and behind the start, with a list of its own; `tools/test-board-write.py` has the program write to the tool's images and the tool judge what is left. The tool speaks of the list's final bytes: what a later write covers only the program sees, which reads each place before it writes there. Of a start that ended early `judge --far` takes the program's three numbers and holds each sector to them: what was answered is there, of the call under way any of its sectors may be, and nothing behind it. A sector is there whole or not at all, for the card's server hands the card whole sectors whatever 9P asks of it, so one in two parts is a finding about the card and is told as that. Before all else the picture from before has to hold the old bytes in each sector of the list: one that was taken behind the start would agree with itself. Where the tool cannot judge, its status is 2, for 1 is a word about the card.
`tools/board-write-ramfs.py` packs the archive for the unit (`--cm4`) or for the emulator (`--qemu-owner`): this program as joey, the Warden and the owner that have the leave to write in them, and the card's line as `/board-write.card`. It knows each program by words that it must have, so what `NAME` puts before each line stands there whole. The packers of the first two starts (`tools/board-query-ramfs.py`, `tools/board-read-ramfs.py`) refuse any program with `pool-record=3` in it but the emulator's owner: the word that they look for, `record=3`, is within that one, so the owner of the start that writes passed for the reader's (Astra).
It ran in guests on 2026-12-31 (GitHub, QEMU 11.2, `raspi4b`, 6366ea9e4): sixteen starts, right ones and such with one thing wrong, among them servers that were spoilt for it (a write that is answered and not done, a lost bit of the address, zeroes in the rest of a sector) and an owner that falls silent just before the half minute is over. Each ended as it had to, and the judge found on the card what the program had said.
On the unit it ran once, cold, on 2027-01-01 (66335ac13): the firmware's five answers good, with 100,000,632 Hz measured and 500 MHz as the highest rate, the card at 50,000 kHz at the most over four lines, the old bytes 39 times in 30 s, the leave, 104 writes in 113 calls, all answered and read back right, no request repeated, 67 s from the first text to the last line. Once it had been without power the Mac compared every byte with the picture from before: the whole list is there, and nothing else has changed. That says nothing of the voltage, of a cut in the middle of a write, or of a file system.

Both programs write a line to the console in one call. They made one call for each piece of the format string once, and in the first start with a card that was taken out
(`pulled`, 2026-12-29) the server's line landed in the middle of the reader's: `answer cardfs: the card is gone`, and `-5.` on a line of its own.
`tools/check-console-lines.py` refuses that form in the whole tree.

**The one that lets Stratum have the card** (`board-pool`, the third program; it has run nowhere yet; [[dec-2027-01-01-a-pool-from-ram-first]], BOARD-STORAGE-DESIGN 14). `list.rs` is docs/BOARD-POOL-LIST.md in code: 56 and 23 steps, 968 and 314 calls with a number, and the pool behind each of them.
`course.rs` is a start from the Warden's first word to the one last line. One thread decides everything and has the clock. It hands each request that a file server could leave without an answer to another thread (`Board::begin`, `Board::answer`), one at a time, and at every turn of every wait it looks at the time, the Warden, the card's server and the pool's server, and takes what that one says. That one has six lines, each once and in their order, and the first of them says whether it opens its disk for reading alone (`ro=1`); any other line ends the start, and so do the last two before `halt` was asked for.
A step counts as saved with the good answer to its last sync. The last three have none: `halt` alone saves them, and their lines on the film say so, for whoever has only the film takes the step before the last line for a saved one. From the close of the card's session on the Warden may end, and so may the card's server: neither end is a surprise while the close has no answer yet. Before the last line it says `calls: synced=F asked=G short=none halt=good|no`, which the Mac's judge takes. The text has a number for `short` too, so many bytes of the last write and none behind them. This program never gives one: the kernel answers a write with the bytes of the requests before one that failed, and that one may have been carried out. An end that is not in order kills and reaps the pool's server, asks the card's server for failed requests, closes the session last and waits for everybody: only all of it together gives the line that nobody has the card any more, and anything else *not known*.
The traits say who may wait: `World` and `Leave` have no call that waits for a file server, `Session` and `Hand` have, and `Board`, which is all that the thread with the clock gets, wants the first two alone. `worker.rs` is the other thread: one job at a time over a word that both wait on
(`FREE`, `ASKED`, `DONE`), the session with the card's server, the one with the pool's as joey opens it (`T_ATTACH_9P_LOOSE`), one partition and one file. Which calls a job is, how each name is opened, which answer counts and what is closed stands in `pool/work.rs`, over a trait that has the kernel's calls one by one, so the host runs it; `worker.rs` has these calls, and its flags are held beside the kernel's when it is compiled. Each `close` is asked for its own answer. What is not open is `SHUT` (-9) and never -1, for with that the kernel would look for the pool's names among the files of this machine's own memory. `halt` is asked once, through `fshalt::device::FileServer`, and only of the
process that was started here. `hand.rs` has the Warden's start, the question for its leave and `health` for both programs that write. `ARGUMENTS` in `course.rs` is what joey starts the pool's server with, without corvus; a look has `--read-only` behind it. joey's has a memory account of its own, and this one has none.
`tools/test-board-pool.py` runs the crate's tests for it: both starts over a made-up machine, one thing wrong at each of 143 requests in 17 ways (the start is good exactly when that thing has changed nothing, and the last line is true each time), and single cases for the rest. It holds the steps of `list.rs` beside the tables of the frozen text, and `ARGUMENTS` beside joey's source. With `--mutants` each planted fault has to turn
something red.
The other thread's part runs over a kernel that writes down what it is asked for: the calls of each job, and each of them failing once. Each of the 157 faults planted in the three files has been seen (2027-01-01): 155 on GitHub's machines, and two that no test had asked for, the server's last words before its `halt` and an errno kept as a folder, behind a cure of the tests. The first guest (GitHub, QEMU 11.2's Pi 4) found what none of them was: the program listened for stratumd before it had started one, for which the made-up world had a kinder answer than the real half. That world answers as the real half does now, and the old course is one of the faults. Since then both starts run over one card in the emulator, one behind the other, and the Mac's judge finds every file behind each. Cut behind each of their 6158 write requests, and inside of those with several blocks, the pool always stands at a place that the list has. Each of these requests left out by itself is seen by the judge behind its own commit, all 6158, and Astra's comparison, which shares no code with it, agrees on the cards before, between and behind the two starts (the design, section 14).
`tools/board-pool-ramfs.py` packs its image, for the unit (`--cm4`) or the emulator (`--qemu-owner`), with a stratumd that is given by its path and its digest, the pool's key (mode 0400, without a passphrase) and the line `board-pool.card`; what it asks of the other programs is board-write-ramfs.py's. An image has the key of its pool in it, so it is made readable for its owner alone.
`tools/board-pool-card.py make` makes that pool with Stratum's own tools, as large as the partition, its key and the lines of both starts, and gives it out only when the judge finds the text's section 2 in it: one made with Stratum 67f83068 has the Mac's group and is refused (S29-855L). `lay` puts all that these tools have written into partition 3 of an image, and the rest of the partition keeps what it has.
`tools/board-pool-judge.py` is the Mac's judge, with code of its own. It reads the steps out of the frozen text, whose digest it knows, holds the four copies of Stratum's label beside each other (one good one is enough for a server, which says nothing of the rest): their 63 blocks hold 63 generations that follow each other, and behind an early end only the next one may differ, in an order that Stratum writes in (`ring`). Its first line names the judge and the host's Stratum by their digests, and `HOSTSHA256` refuses any other build. Then it has the scrub go over one copy of the pool (`tools/board-pool-scrub.c`, which says too how many of the two maps of Stratum's nodes are whole with their heads, and how many nodes the mount found free in the map that a tree is in: a mount mends both, and says nothing of it) and a stratumd that only reads serve another, and takes every name, right, link and byte over a small 9P client. The two ends in order want the whole pool. For an early one it has the four grades of section 7, from the program's numbers or from the last step that was seen to be saved. For a step without a save of its own it gives no verdict, and names the last one that has: on a whole card of a start that stood still there it would else miss what nobody has promised.
`tools/test-board-pool-judge.py` holds it against pools that are made up from its own list: every place between two saves, a cut in a write, a count that is too low, each state of section 7's table and its neighbours, numbers that do not fit, and a made-up 9P server and a made-up daemon that are each wrong in one thing. `--mutants` plants faults in the judge.

## Data structures

`QUERY`, 26 words with four tags, copied for each question; the answer comes back over it. `Channel` holds the registers, the page, the page's
address for the firmware and `lost`. The record is 16 bytes ([[sub-emc1]]). Nothing else is kept between two questions but the record that was given.

## Concurrency

The thread that vouches, and with a record one that speaks: they share a number (`SLOWEST`) and the worker's pipe, and the first never waits for the second. The first waits in `poll` on its stdin for a second at most. The page is touched by one side at a time: `handed_over` is a write barrier before the
register that starts the question, `taken_back` a read barrier after the one that ends it.

## Invariants enforced

- [[inv-i15]]: the mailbox's page comes from the node that the Warden bound, and the page's address for the firmware from `dma-ranges`.
- [[inv-i34]]: its grant is the mailbox and 4 KiB for devices. It has no window on the card's controller, so it cannot touch the card whatever the firmware says.
- **It asks nothing about the display.** The kernel may be drawing on a picture that this firmware gave ([[sub-kernel-fwscreen]]) and does not hold the mailbox against its owner; a question about
  the picture could give that memory back under it. `asks_nothing_about_a_picture` goes through the tags of `QUERY`.

## Error paths

The firmware transport and request loop borrow one [[sub-libdriver-grant]]
clock on the owner thread. Check progress before mapping and on expired
waits. Bound repeated identical samples in the mailbox spin. On clock
loss after acquisition, exit the process immediately. That closes the
reply and record pipes even if a diagnostic writer would have blocked.
Never recycle a DMA page on this path.

| What | What happens |
|---|---|
| no answer | `record=3`: the word is taken back, then a sentence; `ask-only` has given no word: the sentence. Exit |
| a refusal (`0x80000001`: one tag that the firmware does not serve spoils the code of all four), an answer of another length | the same, and the page is told as it came: the good answers, and the tag without one. Nothing in it is used |
| an answer that does not fit | the same, with the four answers as they came |
| the record or READY is not taken | the same |
| `SAME` is not taken, or stdin ends | it ends without a sentence: the Warden is gone |
| the tree names no address, or the memory is not there | a sentence, before anything was asked or vouched for |

## Performance

One question a second. How long the unit's firmware takes for one is not known, and the program spins meanwhile; `ask-only` says the longest of its sixty (`Channel::took`). A question that is
not answered costs three seconds of one CPU, once, for the program ends with it. An answer that is slow costs as long as it takes, each time.

## Prosecution

Look for a way to a record without a whole good answer; for a sentence before stdout is closed; for a `SAME` whose question began before
its `?` was taken; for a page that is used again after `Error::Lost`; for anything allocated behind `have_own`.

No host test runs `machine.rs` or a `main.rs`. That `slowest` in `machine.rs` waits for no console shows in the rehearsal over a written card alone (`tools/board-owner-boots.py`, below): its case `late` holds a trusted panel open longer than the Warden waits, over a log that is full. An open panel by itself shows nothing: a line of the log is kept then, and its writer goes on. What else a good rehearsal cannot show of them, the bad ones do (below): that `open_to_write` does not
answer 30 by itself, and that `look` hands on how the Warden ended. That `take_back` closes the pipes shows in `slow-after=N` alone: an owner that only ends closes them too, and its reason stands in front of the reader's failure then, not behind it. A `dma_rmb` that is missing behind the mailbox's answer shows nowhere but on a board, if at all.

## Seams

None.

## Caveats

That a selector stands at 3.3 V says nothing of the card behind it, and a sample of the clock is no bound. `vouch` passes both to
[[sub-emc1]] as given, because the profile of the board stands for them; section 11 names the reason for the clock's bounds as open. A
firmware that changes the clock between two questions is found late, or not at all when it is back at the second one. While the unit's firmware loads the files it reckons with another rate of this clock, 200 MHz by its own log (read 2026-12-31 under its Linux); that rate is outside of the pair, so an owner that asked then would refuse. A start that only reads goes by the assumption that the firmware does not change it behind the start of the kernel;
the section says what is known of the rate's source and what a jump would do.

## Provenance

`usr/board-read` starts its Warden with `card-notice=none`, in so many words: it has nobody to tell of the card's end, and a Warden that is told nothing is to refuse a card (`docs/BOARD-CARD-LOSS.md`).

Before EMC2, `tools/test-board-owner.py --mutants` ran 26 tests over the real channel and the real record, nine of them of the made-up firmware, 120 planted faults.

The second answer in front of the word ran in guests on 2026-12-31: fourteen starts of 93f823c89 on GitHub's machines (QEMU 11.2, `raspi4b`, archives of `tools/board-read-ramfs.py`) were as they have to be, and none changed a byte of its card. With N=0 and N=1 no server for the card was started; with N=2 it was, and the reader got no card; with N=3 the fault came while a partition was read. The card is slowed to 450 KB/s there, for that machine reads all of it in one second.
The whole system over a card that is written to ran with it the same night, four starts in one chain (`tools/board-owner-boots.py`, QEMU 10.0.11 on a Pi, kernel d3fbaec4fa68, the archive of the chain before with this owner in it, 483e4c4098ca): `late`, `high`, `stuck` and `last` pass, each finds what the ones before had written, and each pool is GOOD behind it (`scrub`: 41,141 to 41,790 blocks, none failed). In `late` the first two answers are quick and every later one takes 2.2 s; the card's server was READY at 3.33 s, and with the owner that asked once at 1.23 s, so one answer more stands in front of it. The sentence came 0.0 s behind the slot that is switched and 9.0 s behind the owner that stands still. `panel`, `panel-stuck`, `silent` and `killed` followed over the same card with the same four sums (04:39Z to 04:58Z), and `last` once more behind all seven: each PASS, each pool GOOD (42,068 to 42,991 blocks, none failed). Under the panel the last write to the card came within 1 s of the switched slot, and within 10 s of the owner that stands still (1 s and 11 s are the bounds). The sentence came 3.0 s behind the silence and 0.0 s behind the Warden's end. So the chain's rule has been seen with the second answer. What follows is from before it.

On the emulated Pi 4 fifteen starts of b331ab159 (2026-12-29, 11:56Z to 12:00Z), with the archives that `tools/board-read-ramfs.py` made, were as they have to be, and the thirteen over a card left its bytes as they were. `late-after=2`: answers of 2.5 s are good, the comparison is right, and the thread names the one that was longer than any before (2501 ms). `silent-after=3`: the server is stopped at 6.1 s of the start.
A rehearsal is of the packer's files. A plain `cargo build` of these programs reads the counter without ISB outside the device clock, so it makes other programs than the unit would run.
`tools/board-owner-boots.py`: the whole system on the emulated Pi 4 over a card that is written to, this example as the owner and `qemu-owner-card` as the Warden ([[sub-warden]]), one start a call and a chain of them over one card. `late` and `last` have to
run on; in `high`, `silent`, `stuck`, `panel`, `panel-stuck` and `killed` the word ends while a program writes. Each of these wants the pool's contract said before the server is ready, each once whatever it says, and in this order: `pool-record=3`, the made-up firmware's highest rate (500 MHz), and the card at 50000 kHz over four lines; the last word at a shutdown has the same rate. Without that rule an archive of the contract before (`record=3`, 35000 kHz) passed as well (round 67, F1): the consoles of four such starts of 2026-12-31 have none of the three. The sentence has to come within a bound from what the example says of the cause (1 s, 5 s, 11 s), from the panel's end (5 s) and from the Warden's end (2 s), and the image is not written behind it.
In `panel` and `panel-stuck` it goes wrong under the open panel. The guest's clock tells when, and the card is quiet 1 s and 11 s behind that at the latest, ten seconds before the person types the key. In `panel` `board-owner save-often FILE` of the example has the card written about twice a second, so the last write tells when the server ended: on the emulated Pi (2026-12-29) the writes were 0.7 s apart at the most, and a server that wrote on for some three seconds would have been seen. In `panel-stuck` it does not run: its saves are of the whole disk (Stratum's `h_fsync`), and would hide whether the disk saves by its own clock under a panel (round 61E). Three seconds behind the sentence and 20 seconds behind it `/ctl/procs` has neither the server nor its owner. (Asked by a shell that was in `/ctl` before the loss: `/proc` hangs under the system disk's root, so `ps` ends with an I/O error once that is gone. Seen 2026-12-29.) The next start's guest has to find what was written more than ten seconds before the loss. `tools/board-pool-check.py` looks at the pool behind each start from the host, but for the encrypted homes, of which it says nothing; its test is `tools/test-board-pool-check.py`.
The whole chain of eight passed on 2026-12-29 with the tools of 8402d7026, each pool GOOD; its times and its four sums are in `docs/BOARD-STORAGE-DESIGN.md` 12.
Its own test, `tools/test-board-owner-boots.py --mutants`, needs no guest: 306 cases with QEMU made up, 233 faults planted in the driver. Under a panel over a full log the owner is ended before it has said a word (seen 2026-12-29): there the Warden's reason stands for its word.
`warden-dies`: the Warden ends in the middle of partition 3, the read under way fails with -5, and neither of the two is left, seen before the session was closed. The same over the card's server of f1ed34b38, which knows no pipe: it reads on, the reader finds it for the whole of its five seconds and says so.
`tools/test-board-first.py --mutants`: 7 tests of the first program, 17 planted faults. The image that only asks was started once on
the emulated Pi 4 (2026-12-29, 3e7e6812f): 60 answers in 59 s, refused as not fitting, the Warden ended with 0, and the last line came.
**On the uConsole (2026-12-30, 76955c6b7, read from the film of its HDMI output):** the clock is on, its measured rate 100010744 Hz in the first answer and between 99997560 and 100010744 Hz over the minute, the selector's pin an output with polarity 0 at level 0, which is 3.3 V in the board's tree. 60 answers in 59 s, none that differs from the first in anything but the rate, 1191 us for the slowest. The answer fits; it says nothing of a card, and no voltage was measured.
`tools/test-board-read.py --mutants`: 20 tests of the reader, one over a card of 4 GiB that the maker made, 77 planted faults.
The maker test also checks the 4096 MiB default against the explicit size.
On the emulated Pi 4 at `2377f7151` the reader accepted 234 locations and
rejected a wrong salt and a flipped bit. See `docs/BOARD-CARD-WARDEN.md`
for both earlier failures and the limits of the rehearsal.
At `3476b4ca3` ten more starts there, each with the card's bytes the same before and after:

| The tree says | What came of it |
|---|---|
| no owner (`--qemu`), and `good` with the made-up one | right, 2,242,876 bytes, no request repeated. With the owner's bounds the card's clock was 35 MHz at most |
| `high-after=0` | no record, and no server |
| `high-after=1`, `stuck-after=1` (one answer stood behind the word then: N=2 now) | the server was up, and the reader never heard of a card. The second took the Warden's five seconds |
| `high-after=3`, `refused-after=3`, `silent-after=3` | the server ended in the middle of the reading: void at the next read |
| `stuck-after=3` | every byte was right, and the Warden got no `SAME` and ended with 1: void |
| no owner, and a server that may write | the pool opened for writing: void, and nothing was read |

At `5a1bd7507`, with the cures of round 57B, `good`, `--qemu`, `high-after=3`, `silent-after=3`, `stuck-after=3` and the server that may write came out the same
(2026-12-29, archives built on Linux, the card's bytes the same before and after each). The last line of the card's server was
`no request had to be repeated, at 35000 kHz at most over 4 line(s)`, without an owner 50000. New there:

| The tree says | What came of it |
|---|---|
| `slow-after=3` | the reader's failure and `VOID` at 3.1 s, the owner's reason at 3.6 s: the word is taken back before the console lets the owner speak. In `high-after=3` the reason stands in front |
| the image that only asks | 60 answers in 59 s, 61 us at the longest, refused as not fitting, the Warden ended with 0 |

At `f1ed34b38`, with the cures of round 57C and both programs' lines in one call, ten starts on 2026-12-29 (archives built on Linux, the kernel of `ed36831a6`, the card's bytes the same before
and after each of the eight with one). `good`, `--qemu`, `high-after=3`, `slow-after=3`, `stuck-after=3`, the server that may write and the image that only asks came out as above. New there:

| What was done | What came of it |
|---|---|
| the card is taken out when partition 2 is through (`eject` in QEMU) | the next read answers -5, the server's last line is `NOT CLEAN, ...; 1 request(s) failed for good, the last one with this: the card is gone`, void |
| the controller's `status` is `disabled` | the property with its bytes, `no enabled EMMC2 host`, no server, void |
| the mailbox has a `phandle` and a `linux,phandle` that differ (the image that only asks) | both with their bytes, no owner, the Warden ends with a failure |

When the owner is lost (`high-after`, `slow-after`) the server's last line does not come: the Warden ends it at once. So such a void says nothing of the slot's health either.
The reader names that line by how it begins, `cardfs:`, and says none of its words itself, so whoever looks for them in a log finds the server's line alone.
A request that needed help never came in a guest: the emulator's card needs none. The host tests of [[sub-cardfs]] hold that part of the line alone.

`tools/test-mailbox.py --mutants`: the channel, 9 tests, 38 planted faults. QEMU's firmware does not know the measured rate and the selector, so in a guest
the owner has to refuse.

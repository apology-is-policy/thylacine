---
id: sub-mac-line
type: sub
title: "The line to the Mac -- the mac1 framing and the virtio-serial driver behind /srv/mac"
parent: moc-userspace
code: [usr/lib/macline/Cargo.toml, usr/lib/macline/src/lib.rs, usr/virtio-serial/Cargo.toml, usr/virtio-serial/src/lib.rs, usr/virtio-serial/src/console.rs, usr/virtio-serial/src/relay.rs, usr/virtio-serial/src/main.rs, usr/mac-line-probe/Cargo.toml, usr/mac-line-probe/src/lib.rs, usr/mac-line-probe/src/main.rs, tools/mac-app-fake.py, tools/interactive/ls-mac-line.exp]
audit: hard
guarded-by: [inv-i34]
validated-by: [prose, gate-interactive]
locks: []
abis: []
design: ["docs/MAC-RUNNER.md"]
created: 2026-11-14
updated: 2026-12-24
---
## Purpose

Carry the Mac app's 9P2000.L tree into the guest (`docs/MAC-RUNNER.md` 4.4, votes M5 and
M10-M13). The virtio console port `org.thylacine.mac` is one byte stream to the app. The
`virtio-serial` driver posts `/srv/mac` and gives every guest connection to it one channel of
that stream, so every connection is its own 9P2000.L session with the app, attached by the
kernel with the opener's principal and at `/srv`'s message size. The driver relays bytes and
parses no 9P. `macline` is the channel framing, `mac1`, which the driver and the app both build
from one source.

## Contract

- **The framing (ABI, `mac1`).** Every frame is `size[4] type[1] chan[4] data`, little-endian,
  `size` counting the whole frame. HELLO (0) carries `version[s] maxframe[4]` and opens a fresh
  line from each side; OPEN (1, the driver's) starts a channel; DATA (2) carries the next bytes
  of a channel's stream; CLOSE (3) says its sender sends no more, and an id is free only once
  both sides sent it; RESET (4, the driver's) says the driver found the line malformed. A
  version other than `mac1` or a `maxframe` under 4096 ends the line.
- **The driver** binds `virtio-pci:3` (warden manifest `virtio-serial`, persistent, a 256 KiB
  DMA pool). It negotiates VERSION_1 and MULTIPORT, sets up the control queues and the queues of
  the first four ports, and takes the first port the device names `org.thylacine.mac`. With no
  such port it posts nothing and says so. It writes READY once the ports have named themselves
  (or 2 s passed) and, when the app is on the line, once the app's HELLO came (or 2 s more).
- **The post.** `/srv/mac` is posted declared remote (`T_WALK_CREATE_DMSRVREMOTE`, HAUL-DESIGN
  4.8), since the line's transport leaves the guest. Every attach over it is then remote, so a
  link the Mac's folders hold is a served link, and the kernel resolves it beneath the session's
  mount (DISTRO 4.6). Posted without the mark (until 2026-11-14), such a link resolved from the
  guest's root: `notes -> /home/michael/.profile` in a shared folder would have steered a guest
  program into the guest's own file. The mark grants nothing.
- **A guest connection** taken while the line is up gets a channel (OPEN); its bytes go as DATA
  no larger than either end allows; its hang-up sends CLOSE after the bytes it wrote first. A
  torn-down srv connection keeps what was written to it readable (POLLIN with POLLHUP and
  POLLERR), so the relay reads a connection that ended to its end -- a close's Tclunk, sent
  without waiting for its reply, still reaches the app as a clunk -- and only a read of 0 hangs
  it up. A connection opened while no app is on the line, or past 32 connections, is hung up at
  once, so the opener's attach fails (EIO) without waiting for the kernel's 5 s handshake
  deadline.
- **A full line.** Past 64 KiB of frames queued behind the 16 transmit buffers no connection is
  read; one that ends meanwhile leaves the poll set until the line drains (its end is a level
  that would wake every poll). When the app has taken no transmit buffer back for 1 s of a full
  line the driver says `virtio-serial: the Mac app has taken no frame for 1 s; the line is full
  and guest connections wait`, and `virtio-serial: the Mac app takes the line's frames again`
  when buffers come back. Each drop of the line (the app gone, the port removed, a malformed
  line) clears the watch. QEMU hands back the buffers it discards at a disconnect just before
  it says the app went away, so the second line can come once before the departure's: it says
  the buffers came back, not that the app took them.
- **The app going away** (PORT_OPEN 0) closes every channel: each connection hangs up and its
  mounts read EIO. Bytes the receive queue delivered before the event are dropped. If a
  transmit buffer is still out once the used ring is read, the driver resets the device and
  starts it again (vote M56), saying `virtio-serial: N transmit buffer(s) were out when the Mac
  app went away; the device is reset to take them back`. QEMU keeps the buffer a full line held
  (`virtio_serial_close` detaches it and never hands it back), so without the reset each such
  departure would cost the line one of its 16 buffers for good, and the 16th would leave it
  dead with a stall line blaming a healthy app. A departure with every buffer back resets
  nothing. The app's return (PORT_OPEN 1) starts a fresh line with the driver's HELLO.

## Mechanism

- `macline` (pure, no_std): `put`/`put_hello` encode, `Parser` reassembles frames from any
  pieces (the type is judged before the body arrives; a size under 9 or over this end's
  `maxframe` is malformed) and gives back at each `push` what was read before it, since a
  stream need never pause at the end of a frame, and `Line` checks each frame against the rules for its end
  (`End::Driver` refuses OPEN and RESET and anything before the app's HELLO; `End::App`
  discards frames until the driver's HELLO). `Chan` is `Open`, `SentClose` or `GotClose`.
- `virtio_serial::console` (pure): the control protocol. DEVICE_ADD of a port inside the queues
  is answered PORT_READY 1, outside them 0. PORT_NAME (a trailing NUL is QEMU's, not part of the
  name) finds the target; the driver answers PORT_OPEN 1 for it. PORT_OPEN from the device
  follows the app: a second open without a close is a new connection whose close was lost,
  except the open QEMU says again after the port's name for an app it had already said was
  there (its PORT_READY handler sends PORT_NAME, then PORT_OPEN 1 while an app is connected):
  that is the same connection.
  DEVICE_REMOVE of the target closes the line. Messages for ports never added are ignored.
- `virtio_serial::relay` (pure): the rules of 4.4 over connections named by their handle. It
  holds a `Line` and a `Parser`, a channel per connection, a bounded queue toward each
  connection (256 KiB; past it the channel closes, so one connection never stalls the others),
  and whole frames toward the app. States: Down, Hello, Up, Reset (input discarded until the app
  goes). `step(readable, writable, ended, reading)` is the loop's choice for one connection's
  poll result: write when writable; read when connections are read and it is readable or ended;
  park an ended one while they are not. The loop body itself is the relay's too, so the order
  the driver keeps is host-tested: `interest` (what a connection is polled for; none while it
  is parked) and `serve` (one connection's turn: the app's bytes written, then its own read and
  framed or its end read), over the `ConnIo` trait -- the handles' syscalls in the driver, a
  fake that keeps srvconn's semantics in the tests. Parked connections leave at `take_hangups`,
  when their handles close, so a handle number given to the next connection carries no mark.
- `main.rs` (the device): one page per queue in the DMA pool, 16 entries; 16 control receive
  buffers, all offered at DRIVER_OK because the device drops a control message it has no buffer
  for; 16 x 4 KiB receive and transmit buffers for the line's port. Each transmit buffer holds
  whole frames only, so a disconnect, which drops whole buffers, never leaves half a frame. A
  reset with a new app already connected can: QEMU detaches the buffer it was part way through
  writing to that app, and the app ends such a cut line itself (4.4 rule 4). A
  connection is read 4087 bytes at a time, one frame's payload, so each pass fills a buffer
  with one whole frame. Every used-ring id and length is checked before it names a buffer.
  `Device::start` takes a reset device to a running one (features, every queue, DRIVER_OK, the
  control buffers); `Device::reset` resets it through `PciIrq::reset_virtio_device` (the
  interrupt vectors chosen again, since a reset forgets them), zeroes every ring, and starts it;
  the console's handshake then runs from DEVICE_READY again. At each reset the driver compares
  the interrupt endpoint's count of deliveries (counted by the kernel as each comes) with its
  count when the device last started, and says
  `virtio-serial: no interrupt came from the device since it last started; the relay polls it once a second`
  when none came. The driver says `virtio-serial: the Mac app is on the line` when the app's
  HELLO brings the line up, the moment `/srv/mac` first takes a connection.

## Data structures

`Relay { state, line, parser, conns: Key -> {chan, pending}, chans: chan -> Key, out: frames,
parked }`;
`Console { ports: [added, named, host], target }`; the driver's `Vq { q, va, notify, avail_idx,
used_idx }` and busy maps for the control and line transmit slots.

## Concurrency

Two threads. The IRQ thread blocks on the device interrupt (a KOBJ_IRQ cannot be polled),
acknowledges it and writes one byte to a nonblocking pipe. The relay thread polls that pipe, the
listener and every connection (at most 34 descriptors), and services the device on every pass.
All of the line's state belongs to the relay thread, so there is no lock. A doorbell the IRQ
thread could not ring costs at most the 1 s poll bound.

## Invariants enforced

- I-34: the driver's authority is the warden's allowance, the function's BDF claim and a 256 KiB
  DMA pool; it creates nothing else.
- The device is not trusted: a used id past the queue, a length past its buffer, a control
  message shorter than its header, or a port id past the queues is dropped and counted.
- The framing's rules (4.4, A fresh line) are `Line`'s and `Relay`'s, host-tested.

## Error paths

A malformed frame from the app sends RESET, hangs up every connection, and discards input until
the app goes away. A connection's end (a read of 0) or a failed read (other than EAGAIN) hangs
it up. A failed write does not: a write fails once the guest's end is gone (EPIPE), and the read
finds that end after the bytes the guest wrote before it. A port the device removes and adds
again is not taken again until the driver binds again or resets the device: its rings' indexes
live on in the device. A reset that fails (the status never reads 0, a vector does not read
back, or the device refuses to start) withdraws /srv/mac, and the driver touches the device no
more until it binds again: it reads none of the rings, which may still describe the device
before the reset.

## Performance

Throughput is bounded by 16 x 4 KiB in flight each way and one doorbell per interrupt. Not
measured.

## Prosecution

`macline` 13 host tests, `virtio-serial`'s pure half 32; 47 mutants of the three modules each
turn a test red (aux-gate resid/r6-mut.py, `R6-MUT DONE bad=0`). The four `step` and
last-bytes tests (2026-12-01) are red under the rule they replaced -- an ended connection hung
up at once, unread -- two of them failing. The four loop tests drive `interest`, `serve` and
`take_hangups` as the driver's loop does (round R12's F2): a connection's last bytes go as DATA
before its CLOSE, an ended one waits out of the poll set while the line is full and is read to
its end after, a parked connection's handle number goes to the next unmarked, and a failed
write hangs nothing up. Each is red under its mutant: the hang-up-first loop (three red),
`take_hangups` that leaves the mark, a failed write that hangs up. Two console tests (round
R13's F4): the open QEMU says again after the name is the same connection, and an app gone
before it is gone; the first is red with the replay read as a new connection.
`tools/mac-app-fake.py`, the
app's end written from 4.4 rather than from `macline`, passes a scripted driver end (aux-gate
resid/r6-fake-check.py, 45 checks). Like the app it ends a line cut before the driver's HELLO
(round R13's F1; R14's F1: bytes and then 5 s with none, since the HELLO can complete the cut
frame as its last 19 bytes), and over a socket pair a cut first frame and a frame the HELLO
completes each end it with their counts, while a quiet line before the HELLO, a whole old frame
followed by the HELLO, and a slow frame after it do not, on Python 3.9 and 3.15 alike (the
wait is caught as `socket.timeout`, which is `TimeoutError` only from 3.10). The fake before
R14 fails the frame the HELLO completes, and on 3.9 ends every quiet line. Its record names each walk's start, names and outcome in
the app's words, and like the app it clunks a channel's fids at its end and at a Tversion,
recording such a snarf commit as `chan N hangup: snarf set ...` or `chan N version: snarf set
...` beside a clunk's `chan N snarf set ...`. The
guest build checks. `ls-mac-line` covers seven legs:
- the line up;
- the session's own mount, attached at login as the user `id` names;
- a program's walk of the tree, with ownership checked against `id`, its snarf write set at its
  clunk;
- a connection that ends while the line is full: the app stopped (SIGSTOP), `mac-line-probe
  hup` puts 12 writes of 24 KiB in flight on one connection until the driver says the line is
  full -- the leg's own control, without which the close could race a reading driver -- then
  closes a written snarf file and its connection at once, and with the app continued the
  write must be committed by its clunk, not by the hangup -- judged once the channel's hangup
  has recorded its count, past which no hangup line can come;
- the app going away under a held connection and the session's mount;
- a new app;
- the app killed on a full line 17 times (`mac-line-probe flood`; each round's control is the
  driver's full line, so QEMU holds a buffer at the kill), a new app each round whose line must
  come up with the driver's HELLO, every round's reset said, no round saying the device raised
  no interrupt, and the tree working after. A driver that does not reset keeps one buffer more
  each round, and round 16's new line has none for its HELLO. Its control first: the app leaves
  a quiet line and no reset is said before the next app is on the line.

The hup leg's two waits, the probe's lines and the driver's in either order, are one regex
alternation each (a scripted guest, 2026-12-01: either order in one read passes, a missing line
or a probe error fails). The kill leg against a scripted guest that plays the driver, the probe
and the fake's log (2026-12-01): a resetting driver passes with its reset line beside, between
or after the probe's; a driver that does not reset fails at round 16's HELLO; one round with no
reset said, and a line that never fills, each fail at their own check. Both new legs on a
device, both ways, are owed with the next Mac lease (vote M54's fleet).

It passes against a scripted guest that plays the driver's end, with the fake app as the app
(aux-gate `scendry-mac`: 2 runs green, 11 faults red, each at its own check). In a guest under
HVF (run 7, 2026-11-14, 81f009549) it was green twice, all five legs, and each of three control
builds turned it red at its own leg: a driver that sends no HELLO at leg 1, one whose
app-departure hangs no connection up at leg 4, and a newns that does not mount at leg 2. The
Mac's end there is the fake app. Not yet audited (round R5).

`mac-line-probe` says each result in one write (`say_to` in its pure half, `src/lib.rs`; a host
test in `tools/test-rust.sh` pins one write per line). The console holds its writer role for the
whole of one write, so another program's write -- the shell's prompt while `hold` runs in the
background -- lands before or after the line, not inside it, unless the console cuts the write
short (a full TX ring whose consumer stalls 20 ms, a caught note; ARCH 23.5.2) and the tail goes
out as a second write. Producers that take no role -- echo from the RX interrupt, the kernel's
diagnostic lines -- can land at a 512-cooked-byte chunk boundary, or inside a chunk under a full
ring; the kernel's direct UART prints interleave at byte granularity. The probe's long lines are
its echoes of content: `once`'s snarf text, `beneath`'s file and signal contents. M41's fleet
pass on the hcon image
(2026-11-24) caught the earlier three-part write (prefix, text, newline): ut's rich prompt mark
landed between `mac-line-probe: ` and `hold: connected`, and leg 4 timed out once before a retry
passed.

`ls-mac-folders` runs the shared folders through the guest's kernel against the app itself,
checking every change on the Mac: the shares listed and read, a write, mkdir, mv, rm, rmdir and a
cp from the guest's own files, links contained beneath `/mnt/mac` (the remote post above), a
link the Mac puts in place of a directory the guest is using, the read-only share's refusals
(the guest's own, from the modes, and the app's EROFS for the owner's mode change),
ownership and modes. The swapped directory is met two ways. The cwd is a name (LS-4), so a read
beside it walks from the root again, meets the link, and the kernel resolves it beneath
`/mnt/mac` (ENOENT). `mac-line-probe beneath <dir> <name> <signal>` holds the directory as an
O_PATH handle (walked, never opened) until the file <signal> reads `go`, and says it was
released before it opens the name through the handle. Leg 9's rm -r is judged from the app's
record by the property vote M21 names, not a count: every walk naming rmtree begins at work's
handle, none falls after the first entry's, and both entries are walked from rmtree's handle (a
walk by path re-walks rmtree before each entry). The count it replaced (one walk) went stale
when rmtree began to list a directory by name from its parent (6b236e352, two walks); the
property holds for both records, and a by-path record breaks it (2026-12-01, resid records). A console child's stdin is a closed
pipe, so the release comes from the Mac's side, written after the swap. The walk starts at the
app's old directory, the app refuses it (ELOOP), and the app's record names the directory the
walk began at. Against a scripted guest
that runs each command as the kernel does (9P against the real app, one name per walk, open
before create, a served link resolved beneath the mount, the cwd a name, the modes checked as
dev9p checks them; aux-gate
`scendry-folders`): the clean app is green, all seven legs, and fifteen faults are red, each at its own leg and with its own words: ten of the guest (no `docs` listed, no write, no rename, no copy, links resolved from the guest's root, a cwd walked from a held fid, a held handle re-walked by name -- the app saw no walk of `secret.txt` -- a probe that walks before the swap, one that never reads the Mac's `go`, and no mode checks, so the create reaches the app's EROFS) and five of the app's rules, built into its binary (resid/mutbin.py: the owner's chmod landing in the read-only share, write kept in its modes, no O_NOFOLLOW_ANY -- the outside file's words reached the guest through the held handle -- the host uid reported, refused at the share's root at leg 1, and group bits kept). Two of the app's rules, broken, stay green, because the guest refuses first: a read-only create and a read-only open for writing. Against the cebf236be scenario it gives run 12's words exactly, and green without the mode checks; resid/scendry-folders-9.out and -9-old.out, SCENDRY-FOLDERS DONE bad=0. In a guest under HVF (runs 9 to 12, 2026-11-14) legs 1 to 4 were green with
the app, cp among them from run 10, and in run 12 leg 5 too: the probe, released by the
Mac's `go`, was refused through its held handle (ELOOP), the app's record holds the walk of
`secret.txt` from `folders/work/d`, and the read beside the cwd answered ENOENT. Run 12's leg
6 met the guest's own mode check (permission denied) where the scenario wanted the app's
EROFS. In run 13 (cef0afa25) every leg was green, twice; five app mutants and the `noremote`
control bake each turned it red at its own leg, and the ro-create mutant stayed green, as the
guest refuses first. Not yet audited (round R5).

## Seams

- **newns** ([[sub-newns]], vote M13): login starts each session's program through it; it opens
  `/srv/mac` as the user, mounts `/mnt/mac` and execs the program in place. login routes `mac` as
  a resident name and makes the mount point ([[sub-stratum-session]]).
- The app's end ([[sub-mac-app-line]]): the mac1 line and its 9P server, `macline` built as
  `End::App`.

## Caveats

- Ports are taken only below four; QEMU numbers a virtserialport from 1, and the Mac app's QEMU
  and `run-vm.sh`'s `THYLACINE_MAC_LINE` give it port 1 of two.
- QEMU (11.1.3, and master as of 2026-12-01) detaches a throttled port's held transmit buffer at
  a host close and never returns it; the driver's reset is the answer (vote M56). Per-queue
  reset is no answer: QEMU offers it, but virtio-serial has no queue_reset hook, so a buffer a
  fast reconnect took would outlive the reset. `in_order=on` would be worse: QEMU's in-order
  flush stops at the detached buffer. No upstream report (vote M57).
- `/srv/mac` is posted whether or not the app is on the line; an open with no app fails at once.

## Provenance

Written 2026-11-14 (aux) with the first build of the driver and the framing, from
`docs/MAC-RUNNER.md` 4.4 and the votes in [[dec-2026-11-13-mac-interop]] and
[[dec-2026-11-14-mac-session-starter]].

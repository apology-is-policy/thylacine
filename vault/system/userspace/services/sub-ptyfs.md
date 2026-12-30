---
id: sub-ptyfs
type: sub
title: "ptyfs — the pseudoterminal server: the pts pairs, the per-pts line discipline, and the teardown algebra"
parent: moc-userspace
code: [usr/ptyfs/src/server.rs, usr/ptyfs/src/main.rs]
audit: hard
guarded-by: [inv-i20, inv-i9, inv-i1]
validated-by: [spec-pty, prose, gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/PTY-DESIGN.md"]
created: 2026-08-02
updated: 2026-12-30
---
## Purpose

The userspace half of the PTY. ptyfs owns the pts pairs — two byte
rings per pair plus a per-pts line discipline — and serves them as a
Linux-devpts-shaped 9P tree that joey mounts at `/dev/pts`. The kernel
owns everything about *authority*: sessions, process groups, the
controlling terminal, and the note routing.

A native libthyla-rs server owning no hardware — the corvus lineage, not
the warden's. joey spawns it with `MAY_POST_SERVICE`, it posts
`/srv/ptyfs`, and joey mounts the result.

## Contract

**The tree:**

| path | qid | what |
|---|---|---|
| `/` | `P_ROOT` (0) | the devpts directory |
| `/ptmx` | `P_PTMX` (1) | the clone file — **open** mints a pts |
| `/<n>` | `PTS_FLAG\|n<<8\|FK_SLAVE` | the slave byte channel |
| `/<n>ctl` | `…\|FK_CTL` | per-pts termios + winsize (the Plan 9 `eia0`/`eia0ctl` suffix idiom, so the slave names stay POSIX-flat) |
| — | `…\|FK_MASTER` | the master, minted by clone; **not walkable, not in readdir** |

`PTS_FLAG` is bit 40 — the same qid template netd and tapestryd use, and
the reason a pts qid can never collide with the attach root the kernel
reserves at 0. The master's unwalkability is not tidiness; it is the
whole of `HupAtMostOnce`.

**The authority bound.** ptyfs's sole signal power is
`SYS_TTY_SIGNAL(pts_id, class)`: it reports a signal-class event on a pts
it serves, and the kernel resolves pts → ct_sid → fg_pgid. **It cannot
name a process group** — there is no parameter for one. That is the
I-1/I-22 bound realized as an absent argument rather than as a check.

**Modes.** ptmx, master and slave report `S_IFCHR` (the Linux pts
posture) — that plus the `PTS_FLAG` qid decode is the pouch
`isatty()`/`ptsname()` discriminator. The ctl file stays `S_IFREG`: a
control file is not a terminal.

## Mechanism

**The clone.** Opening `/ptmx` mints a pts and **rebinds the opened fid
onto the master endpoint** — Plan 9's clone idiom, which the kernel dev9p
client accommodates by accepting an `Rlopen` qid that differs from the
walked one. Register-then-build, so a build failure rolls back whole:
`mint` → `t_pty_register(MINT)` → ref → `open_inc` → build `Rlopen`; the
`Err` arm undoes the count and the ref, and the ref hitting zero frees
the slot and releases the kernel registry entry. A slave open registers
the slave binding with the same registry; a ctl open registers nothing.

**The line discipline** is per-pts, five flags, carrying the kernel
`cons.c` bit values so the ctl grammar speaks the same `+name`/`-name`
set as `consctl`. A fresh pts is **full cooked** — the Linux fresh-pts
posture, unlike the boot console, which comes up ISIG-only.

A canonical read ends at its line, so `head -n 1; next` leaves the second
line for `next`, and a control byte in a canonical line echoes as `^X`, so an
arrow key in a cooked window neither moves the cursor nor puts a terminal
emulator in an OSC. The line bound is N_TTY's, 4095 bytes, so a line and its
newline fit an empty ring; a longer one still runs truncated.

Input (a master write — the emulator's keystrokes), in order:

1. **ICRNL** — CR folds to NL.
2. **ISIG** — an INTR/QUIT/SUSP char collects its class into a 3-bit
   **set** and is *consumed*: never a byte toward the slave, never
   echoed. The set (rather than a queue) dedups repeats and cannot
   overflow, so a distinct class can never be lost behind a same-class
   run — the G-3-era F2 fix.
3. **ICANON** — erase pops the last unflushed letter of UTF-8, all its bytes
   (`libthyla_rs::utf8::last_letter`), and echoes `\b \b` per column;
   NL flushes the line *including its newline*; `^D` flushes it without itself and
   unechoed, and on an empty line the slave's read returns 0, once (PTY-DESIGN 5);
   anything else assembles.
4. **raw** — straight into `m2s`.

Output (a slave write) is ONLCR only, and its expansion is pair-atomic:
a `\r\n` that does not fully fit stops *before* its input byte, so a
retry can never double the CR.

`echo()` is the single chokepoint every echo staging passes through,
gated on ECHO at the top.

Signal classes are collected in the pure cook and raised by `h_write`
*after* the ring work — keeping the syscall out of the cook is what lets
the selftest assert classes on a local pts with no kernel registration.

**The ctl grammar** is whitespace-separated tokens: `+name`/`-name` over
the five flags, and `winsize <cols> <rows>` (decimal, canonical,
≤ 65535). **Two passes** — everything validates before anything applies,
so one malformed token rejects the whole write with the mode unchanged
(the tcsetattr-atomic posture). A flag change keeps the assembly line:
the same line continues. A winsize write raises `tty:winch` **only if the size
actually changed** — the Linux `TIOCSWINSZ` behaviour.

A ctl write that *clears* `ICANON` is the one exception to "the same line
continues": it delivers the pending canonical line to the slave
as raw bytes (`deliver_partial_line`) rather than discarding it, because
discarding it dropped the head of a type-ahead line between a job's last
output and the shell's prompt-mode re-arm — "mode writes deliver, never
discard". Every *other* flag write leaves the assembly alone. The same write takes
the ends of input that nobody has read out of `m2s` (`leave_line_mode`): the raw
reader is a shell's prompt, where `^D` ends the session, and one typed at a job that
does not read would log its user out.

**pts bytes are never cached, and the fail-safe is a refusal.** ptyfs
answers `Twalkgetattr` — and every T-message it does not implement — with
`E_NOSYS` via the dispatch default, so the kernel 9P client never latches
`cacheable` for a pts fid and the Larder caches none of it (attr, dentry
and page all off, the netd precedent). A cached tty read would replay
stale bytes into a live terminal; the property holds because ptyfs
declines the capability rather than because a consumer opts out of it,
which is the prosecuted shape — a fail-*safe*, not a fail-open.

**The slave file answers for itself (PTY-DESIGN 4.2, 2026-12-25).** Its qid
carries QTPOLL, so the kernel polls it truly and puts marks at the top of a
request's offset (`P9_DATA_*`, [[sub-kernel-ninep-wire]]); `slave_may_wait` reads
them. `P9_DATA_READY` makes a Tread the readiness request below.
`P9_DATA_NOWAIT` turns every park into `EAGAIN`, for a read of an empty ring and
for a write that finds no room or an earlier write still queued. `P9_DATA_REST`,
what goes on with a long write, asks for nothing here. PEEK, ADDR and ENDS are
`ENOTSOCK`, an unknown mark `EINVAL`, both before a byte moves. The kernel reads
the terminal that controls a session only with NOWAIT, which is what keeps a
stopped job's read from standing here and taking the shell's next line
([[sub-kernel-pts]]). A reader of another session still parks. The master's and
the ctl file carry no QTPOLL: their requests have no marks and wait as before.

**The `<n>ready` companion** is for a poller with no slave fd of its own to ask,
and is what `ut` and kaua poll. It is older than the marks: until them a poll of the
slave said "ready" always, so a poller read, and blocked server-side, where a caught
`interrupt` note cannot wake it (the "^C eats the next line" shape). It is a
**separate** per-pts
`/dev/pts/<n>ready` whose qid carries QTPOLL, walkable but hidden from
readdir (the master precedent). A read on it carries the wanted poll mask
in the Tread *offset* and gets back the revents as a u32 LE, cut to the
read's count — POLLIN iff a line is queued or the master is gone
(EOF-as-readable), POLLOUT iff `s2m` has room for two bytes or the master is gone
(the write then fails at once; two, because ONLCR makes two of a newline, and a
writer that does not wait would be told "writable" and `EAGAIN` by turns), POLLHUP and POLLERR iff the master is gone (both
always, the poll(2) contract; Linux's hung-up terminal answers the four bits
too, and `select` wakes a writer by POLLERR, never by POLLHUP). `ninep::ready_answer` decides, as for
netd's `ready` ([[sub-netd-server]]): a SNAPSHOT (offset bit 16) replies at
once even when zero; any other bit above the mask is refused `EINVAL`; an
ARM replies now if satisfied, else **parks as a `PendingRead{probe: true,
mask, cap}` in the same flat Vec** as data reads, so `poll_reads`
re-evaluates it non-consumingly and the same Tflush/clunk/teardown cancel
paths dispose it — no separate machinery to miss. On the slave's own fid the
READY mark tells the request from a 4-byte read of data. Scope is SLAVE
readiness only (ptyhost pumps the master with blocking threads); pts is
`dev9p_poll`'s second QTPOLL client after netd, kernel-side unchanged.
`ut`'s idle loop polls `<n>ready`, not fd 0; a ready-open failure degrades
to polling fd 0, never fails the pts dance.

## Data structures

`Pts`: the two `VecDeque` rings (`m2s`, `s2m`, 4 KiB each — the classic
tty buffer size; an entry of `m2s` is a byte or `INPUT_END`, which takes a place
as a byte does), the termios word, a 4095-byte ICANON assembly line, the
3-bit signal set, the winsize pair, the kernel `pts_id`, and **two
distinct counts**:

| count | meaning | frees the slot? |
|---|---|---|
| `refs` | fids **bound** to this pts (master, slave, **or ctl**) | yes — reaching 0 is the only free path |
| `n_master` / `n_slave` | fds **opened** on the two data endpoints | no |

`refs` is lifetime; the open counts are the EOF signal. A ctl fid holds
`refs` but is deliberately **not** an endpoint — `is_endpoint_path`
excludes `FK_CTL` and every `open_dec` site gates on it. Without that
gate an opened ctl would count toward the peer-closed EOF signal and a
ctl close would forge carrier loss.

**`slave_opened_once`** is the asymmetry. A master read before the slave
side has ever opened must *park*, not EOF — EOF means the slave is gone,
which requires it to have existed. Without the latch, an emulator
reading for the child's first output races the child's slave open and
gets a spurious 0. The master needs no such latch: the mint **is** its
open, so `n_master == 0` implies it once was 1.

`Conn` carries a fid table and two flat park queues — a
`Vec<PendingRead>` and, since s7 F3, a `Vec<PendingWrite>`. A
`PendingWrite{fid, slot_n, tag, data}` owns its un-acked input bytes (a
`Vec`, so unlike the `Copy` `PendingRead` it is moved, not copied —
`poll_writes` indexes and `remove`s). Bounds: 8 connections, 160 fids,
**16 pts pairs** — a bound rather than headroom, since an unbounded pts
table is a DoS vector. The fid bound is `PTS_MAX * FIDS_PER_PTS + FID_SLACK`:
seven per pts, as the code opens them -- the master; the slave three
times, once per stdio slot (`ptyhold::spawn_on_slave`), all held by the
hosted program for its life; the shell's ctl and item-10 ready files; the
ready file of the kaua program it runs -- plus the attach root, walk fids
and the fids that live for one call. Those are two for each pts and sixteen besides (`FID_SLACK`):
a layout change resizes every tile at once, and then each host has its ctl open to write the size
and each program to read it. The selftest binds that set for
every pts on one `Conn` and proves the bind past the bound is refused.
Every Proc reaches ptyfs over joey's one `/dev/pts` session, so the table
is the box's. When it is full a walk answers `E_NOMEM`, which reaches the
caller as `ENOENT`: a shell then runs without job control on a cooked
pts, and a kaua program polls the always-readable data fd (it says so on
the diagnostic UART). A shell run from the shell adds two fids, a kaua
program run by another one.

The earlier four-per-pair count filled the old 80-entry table at 13 terminals
plus two roots. More independent endpoint opens still consume finite entries;
the headroom is not a per-process allocation guarantee. The park queues keep
their own per-connection ceiling, 80 parked reads and 80 parked writes
(`MAX_PENDING`), apart from the fid table, so the table grows without growing
them. A raw protocol peer meets that bound; the kernel client's own is its
shared tag pool (below).

## Concurrency

Single-threaded: one Proc, one serve loop, every 9P frame across every
session processed sequentially. The pts table needs no lock.

**That is also the I-9 argument.** A read on an empty-but-open ring
returns `WouldBlock` and parks a `PendingRead` holding its tag;
`Disp::Deferred` suppresses the reply. `poll_reads` runs at the
serve-loop top, re-attempting every parked read *before* the loop can
block in `t_poll`. A ring fills only via a client write in a serviced
frame, and every serviced frame is followed by a `poll_reads` pass — so
there is no window in which a wake could arrive unobserved.

`pending_reads` is a flat `Vec`, not a single slot: two peer threads
reading one fd both park and drain in order. Deliberately *not* the
console's single-reader discipline, and the shape netd's `net-4d F1` had
to retrofit after a single deferred slot clobbered a held reply.

`read_ready` exists so a long-parked read does not allocate a drain
buffer on every 1-second poll tick. A pure mirror of the drain's ring +
EOF logic; the drains stay authoritative.

**The output side parks symmetrically (s7 F3).** A non-empty slave write
onto a full `s2m` ring used to reply `Rwrite 0`; a native slave writer
(nora/prowl/quarry via kaua's `write_all`) reads a 0-count as a fatal
`WriteZero` and exits — the s7 "one frame then exit" when a first frame
exceeds the 4 KiB ring. So a full-ring write with the master **present**
now parks a `PendingWrite` (`self.defer` → `Disp::Deferred`, no reply)
instead. `poll_writes` runs at the same serve-loop top *after*
`poll_reads` (the serve loop's `poll_reads(..) || poll_writes(..)`), so a
master read that drained `s2m` in this pass frees room the write sees in
the *same* pass — the [[inv-i9]] argument's output half. It re-runs
`slave_write` (which re-cooks ONLCR and re-applies back-pressure, so
parking the raw input is correct) and replies the count that fit: `>=1`
is a legal short write the guest's `write_all` loops on; a full ring keeps
it parked. **With the master gone a write is refused, `EIO`**, a parked one
and a new one alike (`slave_send`, whose `SendOutcome` both arms go by): a
closed tile has no terminal and its `s2m` never drains. The ring may have
room still, and until 2026-12-25 the write went into it and was answered as
written, so a program that tells its terminal, or else the log, where it put
an unsaved text told nobody; and a full one was answered `Rwrite 0`, which
ends a native program and a Pouch one, and which a Linux program's stdio
tries again for ever. Queued writes for one pts stay
**FIFO**: `h_write` refuses to `slave_write` ahead of an already-parked
write for the same slot, so a later write never takes freed room ahead of
an earlier parked one.

The serve loop drops the listener from the poll set while the connection
table is full — otherwise a pending 9th connection keeps the listener
perpetually readable, the accept is skipped, and the loop busy-spins at
full CPU.

## Invariants enforced

[[inv-i20]], all four clauses:

- **Signal XOR byte** — one `continue` in the ISIG arm.
- **Byte conservation** — in the raw arm (see Seams for the cooked arm).
- **Foreground group only** — structural; there is no group parameter.
- **Drain-then-EOF, hang up once** — `ring_drain` returns `Data` while
  the ring is non-empty **regardless of the peer's closure**, and `Eof`
  only on an empty ring, so queued bytes survive a close with nothing
  needing to happen at close time.

**`HupAtMostOnce` is by construction**, and the construction is a chain
of four facts: masters are mint-only (no walk resolves `FK_MASTER`); 9P
forbids walking *from* an opened fid and `h_walk` enforces it; `h_walk`
rejects a walk to an already-bound newfid; therefore at most one master
fd per pts can ever exist, and the 1→0 edge fires at most once per pts
lifetime. Fact 3 is a two-line check that reads like protocol hygiene
and is load-bearing for a safety property — its absence in
[[sub-tapestryd]] is batch 27's finding.

[[inv-i9]] via the `poll_reads` — and, since s7 F3, `poll_writes` —
ordering above (both re-attempt at the serve-loop top before the loop can
block in `t_poll`). The write-park also holds [[inv-i20]]'s **byte
conservation** across a park: it never acks bytes the ring did not take
(no `Rwrite 0` on a non-empty write, ever) and re-runs
the cook on retry, so no input byte is dropped or double-counted. Each
parked read or write pins its 9P tag until the deferred reply, which is
[[inv-i10]] (the tag is released exactly once, at that reply) — see
Caveats for the shared-pool bound that pinning implies.

## Error paths

`close_endpoint` runs at **every** opened-endpoint drop — the ordinary
clunk, a connection teardown, and a `Tversion` reset (a dying emulator
connection *is* carrier loss). On the `n_master` 1→0 edge it raises
`tty:hup` **before** the caller's unref, so the slot and its `pts_id` are
still live. A slave close is never a hup edge — POSIX gives no SIGHUP
there; the master simply reads EOF.

`fid_set` refs the new path **before** unreffing the old, so a
within-connection rebind never transits `refs == 0` and frees a pts the
same operation is about to re-reference.

`fid_clunk` removes the fid's pending reads *first*, then unrefs — so a
parked read can never survive into a freed slot.

A ctl read past its rendered length returns empty rather than an error;
a 0-count data read returns 0 at once rather than parking (an empty
drain is `Data(0)`, which would otherwise look like `WouldBlock`
forever). A mint failure propagates the kernel errno, since `T_E_*` is
the POSIX value is the 9P ecode.

## Performance

Terminal-scale, and deliberately so: 4 KiB per direction, a 32 KiB
negotiated msize matching the kernel client's proposal so a full data
frame crosses in one op, a 4095-byte canonical line. Reads are
one-`t_read`-per-serviced-event with a partial frame waiting for the
next readable event. `read_ready` keeps a parked read allocation-free.
The global FRAME coalescing that a compositor needs has no analogue here
— a pts has no pacing signal.

## Prosecution

- The **ECHO-off** guarantee is the one to re-derive on any ldisc
  change: every echo staging must still pass `echo()`, and `echo()` must
  still return early. A second staging path would silently unmask a
  password.
- **`SignalXorByte`** breaks if any ISIG arm forgets its `continue`.
- The **ctl atomicity** breaks if validation and application are ever
  interleaved.
- `is_endpoint_path` must gate **every** `open_dec` site.
- The `refs`-before-unref order in `fid_set` must survive any fid-table
  edit.

## Seams

- **Any Proc that can name a live pts can read, inject into, and
  re-termios it.** The mode is `0666` SYSTEM-owned, so the kernel's
  `perm_check` passes any principal as *other* with rw, and the pts
  registry gates only the controlling-terminal syscalls — never
  slave/ctl open, read, or write. Inert at single-session v1.0; live
  under concurrent multi-user. The code states this honestly at
  `FILE_RW`, and the fix (per-pts owner + `0600`) needs either
  per-session submounts or per-op principal forwarding, because the
  shared kernel mount arrives as SYSTEM.
- **A ^D goes with the line mode it was typed in, also from its writer's hands.** What a
  line mode refuses comes again in the next write, for our hosts hold it ([[sub-ptyhold]]).
  If a `^D` is among it, `Pts.refused` keeps its length and a sum, and the next write that
  begins with those bytes is that offer. A host holds more than 4096 bytes while its program
  may still read, and cuts to 4096 when it takes it for deaf, so the sum of the first 4096 is
  kept beside: until 2026-12-26 only those were remembered, and a `^D` behind them became a key
  (S29-589). Leaving the line mode marks them
  `gone`: a `^D` among those is dropped, at the raw prompt and in the next job's line mode
  too (S29-575). A bare count was wrong (S29-573), for a writer may drop what was refused
  and send other bytes. One that drops a lone `^D` and sends another loses that one key.
- **A cooked line goes whole or waits.** A newline or `^D` whose line and terminator
  do not both fit in `m2s` is refused: nothing moves, nothing echoes, the line
  stays assembled, and the write returns short, so the writer re-offers the
  newline. This is the kernel console's `#129` rule.
  `LINE_MAX` plus the newline fits an empty ring, so no line waits for ever
  behind a reader that reads. A signal byte is not held up, even behind the
  refused newline in one write: it discards that line and whatever the write
  held between them, none of it committed, as an erase would and not counted.
  Raw mode has no assembly: a signal behind a byte the ring cannot take waits
  its turn, since counting past that byte would leave a hole in the stream the
  reader cannot see. Alone, it goes.
  Until 2026-11-05 a short flush lost the tail and the newline, so the head ran
  on into the next line, though the echo had shown them apart.
- **Three sites still drop.** A byte past `LINE_MAX` is consumed and discarded
  un-echoed; an echo unit drops on full, whole, so half a caret or half an
  erase never shows, and it is counted but not reported; a mode write's flush
  truncates into a full ring. The first two are the classic tty-overrun semantic
  that the kernel console reference also carries. They matter because the model
  does not cover them — see [[spec-pty]] and task #48.

  **Since `#95` (`c0c76977`) each site is counted**: `drop_line` (assembly
  overflow past `LINE_MAX`), `drop_echo` (the deliberate best-effort echo,
  counted separately so it can never be mistaken for the others, and never
  reported, since no input is lost), and — since
  the `ccb597b8` round (F2) — `drop_modeflush` (a ctl write clearing `ICANON`
  pushing the pending line into a full `m2s` as raw, via `deliver_partial_line`).
  A mode write has no writer to refuse, so that one is a real drop, and it
  carries `#95`'s *exact* observed shape: it loses the tail but the terminator
  then arrives raw in the new mode, so the truncated command **runs** —
  precisely the `sleep 30`->`sleep 3` signature below (the kernel twin is
  `rx_drop_modeflush`). Previously every site discarded
  `ring_push`'s return, so a loss left nothing behind — `#95` was found
  as `sleep 30` arriving as `sleep 3`, which is the failure mode that
  matters: a truncated command still *runs*. Counting is unconditional;
  only the one-shot report is gated on `arm_drop_report()`, called after
  the selftest, because the selftest drops a byte on purpose (battery
  step 9) and an ungated report would both alarm on every boot and spend
  the latch — **the instrument disarmed by its own test**, which is the
  same shape as this arc's probe discipline.

  So the drops are reachable in practice, not merely in the model, and
  the [[spec-pty]] gap in task #48 is a live divergence rather than a
  documentation nit.
- The POSIX `/dev/ptmx` master path is a PTY-3 concern; at v1.0 the
  clone file is reached as `/dev/pts/ptmx`, because a symlink or
  file-mount would need union-mount walking.

## Caveats

- Readdir ordinals are positions in a live table: a mint or free between
  two paginated `Treaddir` calls shifts them, so an entry can be skipped
  or repeated. The netd precedent dispositions this as a benign listing
  artifact.
- `parse_dec` rejects leading zeros — one canonical name per pts. Worth
  knowing because its tapestryd twin does not, so the two servers'
  directory namespaces differ in a way neither documents against the
  other.
- A ctl read is offset-served against a freshly rendered line, so a read
  paginated across a concurrent mode change sees two different lines.
  Bounded to 64 bytes and single-threaded, so it cannot tear mid-token,
  but the halves need not agree.
- **A parked write (or read) pins a shared kernel 9P tag** until
  `poll_writes`/`poll_reads` replies, and every Proc reaches ptyfs through
  ONE `/dev/pts` client. Until 2026-10-07 ~64 simultaneously-parked ops
  exhausted the kernel's 64-tag pool for *all* pts users and every further
  op failed `EIO`. Since ARCH 21.11 the tag table grows, an op that finds the
  op share (`P9_OPS_MAX`, 32767) full waits for a tag instead of failing, and
  parked ops are threads waiting, so filling the share takes that many of
  them. `MAX_PENDING` caps only one `Conn`'s contribution, not the shared pool.

## Provenance

The PTY-2 arc: the server skeleton + rings + registration (2a), the
per-pts line discipline (2b), the termios/winsize ctl (2c), teardown and
SIGHUP (2d), the focused audit (2e). Swept into the vault by
[[chg-2026-08-02-server-sweeps]], which mints [[inv-i20]] and
[[spec-pty]].

The output-side park (`PendingWrite` / `poll_writes`) landed with the s7
F3 fix (main @70f91be3), audited 0 P0 / 0 P1 / 1 P2 / 6 P3 (Fable 5.1);
its lone P2 is the tag-pin bound in Caveats. It adds a mechanism to the
existing ptyfs audit surface, not a new surface, so the AUDIT-TRIGGERS
ptyfs row is unchanged.

## Tests

`server::selftest()` runs before the listener posts, and a failure gates
the boot. It drives the rings and the whole ldisc truth table against a
local pts with no kernel registration — the netd `echo_e2e` pattern,
deterministic and mount-independent. Its legs: the raw battery (FIFO
order, transparency, no echo), the cooked battery (ICRNL+flush+ONLCR
echo in one stroke, assembly-holds-until-NL, erase, erase-on-empty, the
ISIG trio, the same-class-run overflow, ECHO-off no-leak, raw+ISIG,
output ONLCR, line overflow), the ctl battery (render, atomic reject,
winsize-changed-only, mixed apply, TCSAFLUSH, the walk grammar), the end of input
(`selftest_input_end`: alone, after text, at a buffer's exact length, unread at a
mode write, raw, and refused by a full ring), the
teardown tail (drain-then-EOF, the hup edge fires once, a slave close is
not an edge, free-on-last-unref), and the gone master
(`selftest_gone_master`, through the 9P dispatch: a write that is taken, two
parked ones answered in their order with what the ring took, and then
`EIO` for a new write and for a parked one, each with its own tag).

The capacity leg exercises the actual Conn binding table with all sixteen
ordinary terminal shapes and sixteen root/transient entries. It checks the pair
bound, one excess fid refusal, clunk/reuse and complete pair reclamation over two
waves. Its local pairs have no kernel IDs, so it cannot unregister live terminals
or signal real process groups. Three actual-handler parking legs also prove
80 accepted data reads, readiness reads or writes, refusal of operation 81,
and teardown reclamation. The marks leg (`selftest_marks`) drives the same handlers
with every mark on a slave, empty, with a line, with a full ring, behind a queued
write and after the hang-up, and checks which qids carry QTPOLL; 13 planted faults,
one a claim, each fail it (on a host, with the calls stubbed). The October 4 graphical capacity scenario retains
14 authenticated controller processes across all 16 live terminal pairs; this
is not a thirty-two-controller qualification.

The 9P layer and the kernel registration are proven separately by the
in-guest `/dev/pts` boot probe and the `pty-probe` openpty E2E, which
drives a live controlling session. The write-park's guest-observable
behaviour — a first frame larger than the ring completing instead of
killing the writer — is the s7 `s7-nora-probe.exp` interactive gate (nora
held in a tile), not the `server::selftest` battery.

## Referenced by

[[sub-kernel-pts]] is the other half of the seam — the registry this server
mints into, and the resolution that turns a slave fd held by *anyone* into a
terminal identity without the holder ever learning its id.
[[sub-kernel-jobctl]] receives the suspend and continue this server reports,
and decides per member whether a suspend stops or merely notifies — a decision
the server neither makes nor can observe.

[[spec-pty]] · [[inv-i20]] · [[sub-tapestryd]] · [[sub-pouch-tty]] ·
[[moc-userspace]].

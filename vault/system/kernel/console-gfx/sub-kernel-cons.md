---
id: sub-kernel-cons
type: sub
parent: moc-kernel-console-gfx
title: "The console — four rings, three roles, and an interrupt that may not do the work"
code:
  - kernel/cons.c
  - kernel/include/thylacine/cons.h
audit: hard
guarded-by: [inv-i27, inv-i9]
validated-by: [spec-cons-poll, prose, gate-interactive, gate-smp]
locks: [lock-cons, lock-cons-tx, lock-poll-list, lock-rendez, lock-proc-table]
abis: []
design:
  - "docs/ARCHITECTURE.md section 23.5.1 (pollable console + line discipline)"
  - "docs/ARCHITECTURE.md section 23.5.2 (console write atomicity)"
  - "docs/ARCHITECTURE.md section 23.5.3 (the console winsize)"
  - "docs/IDENTITY-DESIGN.md section 9.8 (the trusted path)"
  - "docs/TRUSTED-PATH.md"
  - "docs/TAPESTRY.md section 18.7 (the renderer drain/feed)"
  - "docs/LIFE-SUPPORT.md LS-8"
created: 2026-08-02
updated: 2026-12-30
---
## Graphical attention and serial posture

Physical graphical attention enters through the bound [[sub-lictor]] service;
ordinary injected input cannot invoke that transition. Serial BREAK uses the
existing console manager but is authorized only by the exact immutable boot token
`thylacine.serial-sak=1`. A live or failed graphical episode cannot redirect to
serial. The QEMU development launcher selects recovery by default; setting
`THYLACINE_SERIAL_SAK=0` omits the token. Kernel-only console fixtures explicitly
select recovery during the test suite and restore the boot policy before userspace;
that override is absent from production builds. The graphical regression uses
serial-disabled boot and verifies that BREAK cannot start an episode.

## Purpose

The kernel console: one physical UART presented as `/dev/cons`, with a line
discipline, a control file, a window size, and — since the compositor landed —
a mirror of its output and an injection point for its input.

It is the machine's original and last-resort interface. It is also the trusted
path ([[inv-i27]]), which is why a device that would otherwise be a hundred
lines is sixteen hundred.

## The organizing fact

**The console's producer is an interrupt handler that is not allowed to do any
of the work.**

A received byte arrives in interrupt context. Almost everything the console
wants to do with it is illegal there:

| Wanted | Why it cannot run in the handler |
|---|---|
| wake a poller | a walk nests a wake per poller: O(pollers) work in a per-byte handler |
| post the interrupt note | needs [[lock-proc-table]] |
| perform the attention-key transition | same |
| wait for room to echo | interrupt context may not sleep |

So every one of them is *deferred*: the handler mutates state under
[[lock-cons]], sets a flag, and calls `wakeup` — the single interrupt-safe wake
primitive — and a boot-spawned **manager kthread** performs the real work in
process context. That relay is the console's signature shape, it occurs four
times, and it is the one part of the console with a model
([[spec-cons-poll]]).

Every remaining oddity in the file is the same fact seen from another angle:
the transmit ring exists because echo may not block; the diagnostic emitters
exist because a bounded spin in the handler is still a spin; the locks are
leaves because a leaf is what an interrupt handler can take.

## Contract

**Trusted serial episodes (Imperium, 2026-09-17).** `SYS_CONSOLE_EPISODE`
110 arms or ends an episode for the registered trusted reader. A physical SAK
starts the armed episode; ordinary console readers/writers are frozen while
corvus renders the requested capability set and reads the key. Ending,
abandonment, or trusted-process death restores the saved console owner. The
process-table lock serializes owner lifetime; its cons leaf-lock edge has no
reverse acquisition. `docs/TRUSTED-PATH.md` and `docs/IMPERIUM-DESIGN.md §11`
describe the episode state machine. This is serial trusted input, not an
assertion that every graphical input path is authenticated.

**A log line is kept, not frozen (operator vote 235).** `SYS_PUTS` from a Proc that is not attached does not wait for an open
episode: `cons_held_put` copies the line, whole or not at all, into `g_cons_held` (`CONS_HELD_SIZE`, 8 KiB, under `g_cons.lock`,
the lock the episode's flag flips under), and the call returns its length. After the episode the kthread `cons_held_main` takes the writer role and
writes the ring in chunks that end after a line (`cons_held_stage`). Every writer that is not attached waits until the ring is empty
(`cons_writer_frozen`, `cons_writer_clear`), so no later word stands before an earlier line. The thread is woken only while something is
kept (`cons_held_due`), and the kernel suite's runner waits between two tests until it sleeps again (`test_own_threads_rest`), because tests
assert that nothing is runnable. Four cases beside the plain one:

- A line without room waits as a write does; a shorter one behind it may still be kept.
- An episode that opens during the flush ends it at the next chunk; the ring keeps the rest.
- A log write that BEGIN cuts between two chunks goes on through the same gate (`cons_write` calls `cons_write_turn` again), so its rest is kept: nobody
  looks at the count of a `SYS_PUTS`. A write through a descriptor still ends short there.
- The Proc that carries a shutdown through (`PROC_FLAG_POWER_KEEPER`) speaks to the person at the console: its line waits.

**Refused where it lands (2026-09-29).** A frozen caller's consctl mode write,
and a renderer feed byte, are refused twice: by a lockless check on entry, which
is only a fast path, and again under `g_cons.lock` in the critical section that
would apply them -- `cons_set_mode_cmd` re-asks `cons_caller_frozen()` before it
stores the mode word, and `cons_rx_accept(byte, is_break, feed)` refuses a feed
byte while an episode is open (`cons_rx_input` is its `feed = false` wrapper for
the PL011 path). BEGIN discards the ring and forces RAW under that same lock, so
a write that passed the entry check while BEGIN ran either landed first and was
overridden, or is refused: an in-flight `+echo` can no longer open the trusted
prompt with ECHO on, and an in-flight feed byte can no longer be the first byte
the trusted reader sees. A refused feed byte leaves the console unchanged, so the
renderer's retry meets the entry check's -1. `cons_test_set_window_hook` runs a
test function between the two checks. It exists only under `KERNEL_TESTS`; a
production kernel compiles the call to nothing, so no indirect-call slot sits on
a path every renderer drives (the kernel chunk's Fable round F2)
(`cons.episode_mode_write_straddling_begin`, `cons.episode_feed_straddling_begin`).
The echo of a feed byte accepted just before BEGIN can still reach the wire
after it, at most `CONS_ECHO_MAX` bytes, the byte itself discarded: the same
bounded pre-SAK output as a write's in-flight first chunk (round F1, kept). The
side queue's mover keeps that bound by stopping after a take that echoes
(`cons_side_move_locked`; `cons_rx_fx` holds one take's echo). A queued byte is
read under the termios in force when it moves, as bytes waiting in Linux's flip
buffer are under throttle, with three exceptions decided when the drain read it: a
Ctrl-C under ISIG signalled then (SIGNALLED), a Ctrl-C under -isig is data
(LITERAL, `cons.rx_side_literal_intr_stays_data`), and a ^D of line mode is never a
raw reader's key (END, below). A moved byte's echo goes out
after the unlock, so an RX interrupt in between can echo the next byte first; in
echoing modes only, and cosmetic.
A SAK while an episode is open saves no owner, so the owner END restores is the
one from before the episode began (`cons.episode_repeat_sak_keeps_saved_owner`).
BEGIN empties the input, so what waits when the episode closes was typed to the
authority. If the authority is gone, all of it is forgotten, for it may be the rest of a
passphrase (S29-576, `cons.episode_abandoned_keeps_its_keys`). Of a live one, keys it left in raw mode, the mode BEGIN sets, are the next reader's. If it
has set a line mode of its own, all of it is forgotten, by the function BEGIN uses: an
end of input would end whoever reads next, and an unfinished line would be finished by
them. Taking only the ends out could leave the ring empty and the side queue not, and
then no later key wakes a reader (S29-571; `cons.eof_goes_with_its_episode`).

**A ^D the feed was refused goes with its line mode (S29-572).** The feed writes short
when a line does not fit, and the renderer offers the rest again, by then perhaps to a raw
prompt, where ^D ends the session. `cons_feed_keep` notes the length and a sum of what a
line mode refused, if a ^D is among it; a write that begins with those bytes is the offer
again. The mode write that leaves the line mode marks them gone (`feed_gone`), and a ^D
among those is taken and nothing is left of it. A refusal is judged against the count of
line modes left (`line_modes_left`), so a mode write between it and the note is not missed.
In the same way it is judged against the count of inputs forgotten: a SAK that falls into the
offer leaves no note, or the user's next ^D would be taken for the one the renderer dropped
(S29-590; `cons.episode_forgets_what_the_feed_kept`).
A renderer that has dropped the rest
sends other bytes, and they are what they are (`cons.eof_refused_of_the_feed`). No copy is
kept: two texts with one sum would cost one ^D.

**Pollers across an episode (B-0 audit round 4 F1, 2026-09-21).** A frozen
caller's `cons_poll` samples no readiness and files its hook on
`episode_poll_list`, which the per-byte relay never walks: every hook wake costs
the poller a kernel pass, and one pass per secret key byte would hand it — in its
own CPU time — the secret's length and cadence. BEGIN and END walk BOTH lists.
The list choice holds for ONE pass: `sys_poll` re-registers on every pass
([[sub-kernel-poll]]), so a poller woken at BEGIN moves itself to the episode
list and one woken at END moves back. Until round 4 the poll loop kept a hook
where the first scan put it, and a poller that registered frozen stayed on the
episode list after END — `poll(-1)` on the console never saw another keystroke.
[[spec-cons-poll]] pins both halves (`NoMissedConsPoll`, `NoSecretCadence`,
`BUGGY_NO_REREGISTER`); `cons.episode_frozen_poller_follows_end` and
`cons.episode_prior_poller_not_woken_by_keys` drive a real `sys_poll` poller
through them.


Two front doors, **one implementation**. A syscall mints a console fd directly;
a namespace path walks to `/dev/cons` ([[sub-kernel-devdev]]). Both call the
same read and write entry points, which is what makes the single-reader guard
total — there is no second reader path that could race the first.

- **read** — blocks until at least one byte, returns what is buffered. A second
  concurrent reader gets `-1` rather than parking (below).
- **write** — accepts the whole buffer, or fewer bytes if a stalled consumer or
  a dying thread cuts it short. Never blocks forever.
- **poll** — readable when the ring is non-empty; **always** writable, since the
  transmit path never reports back-pressure to a poller.
- **fstat** — reports a character device carrying the is-a-console qid marker.

## Mechanism

### Four rings

| Ring | Direction | Size | Full behaviour |
|---|---|---|---|
| receive | in | 512 | back-pressures **both** producers (below) |
| canonical line | in | 256 chars | a byte past the line limit drops; a full ring back-pressures |
| transmit | out | 8192 | writer waits; echo drops |
| drain | out | 8192 | drops **oldest** |

The receive ring is sized to hold one worst-case cooked flush — the line limit
plus its terminator — and a static assertion ties the two together, because the
obvious per-byte admission check would have refused a maximal line forever and
traded a bounded drop for an unbounded wedge.

The drain's disposition is the interesting one: it drops the *oldest*, not the
newest, so the prompt the user is waiting on survives a burst. Input never drops
for want of room: it refuses, and tells the producer so.

### The line discipline

Five independent flags — canonical mode, echo, signal generation, and the two
newline translations. The boot default is **signal generation only**: byte at a
time, interrupt cooked, nothing echoed, nothing translated. That is exactly the
behaviour that existed before the discipline landed, so the mechanism is inert
until a consumer opts in.

Cooking order matters and is fixed: carriage-return translation happens
*first*, so that Enter-as-CR both terminates a canonical line and echoes as a
newline; then signal generation; then canonical assembly or the raw path.

A canonical read ends at its line: a reader taking one line leaves the next in
the ring for whoever reads after it, and a read shorter than the line leaves the
rest. A raw read takes what is there. A control byte in a canonical line echoes
as `^X`, as N_TTY's ECHOCTL does, and erases as two columns; a tab echoes as
itself, raw echo is unchanged, and the line holds the byte itself. An erase takes
the last letter of UTF-8 with all its bytes and one column (`cons_last_letter`,
N_TTY's IUTF8, with no switch: the console is UTF-8); what is no UTF-8 goes a byte
at a time. A keyboard layout with letters outside ASCII types them at the login's
prompts too, and half of one would be refused without a sign of why.

**Ctrl-D ends the input, in line mode** (PTY-DESIGN 5, operator vote 2026-12-26). It
delivers the line typed so far without itself, unechoed, and on an empty line a read
returns 0, once. The ring's entries are 16 bits wide for it: a byte, or
`CONS_RING_END`, which takes one place, counts for `poll`, and is refused with its
line like a newline that does not fit. The read that takes the last byte before an
end takes the end too, also when its buffer is just full. A consctl write that clears
ICANON takes unread ends out of the ring (`cons_leave_line_mode_locked`): the raw
reader is a shell's prompt, where ^D is the key that ends the session.

**Echo-off is a hard guarantee**: when the flag is clear, no input byte reaches
console output on *any* path — not the raw path, not the canonical path, and
not the erase redraw. That is the password mask, and it is why the erase
sequence is emitted under the flag rather than unconditionally. It also holds
for the renderer, since the drain is fed from the same emit point: nothing
echoed means nothing mirrored.

Erase on an empty line emits nothing, so a backspace at a prompt can never walk
back over the prompt itself.

### The transmit ring and the writer role

Before this existed, a console write looped byte-by-byte into a lock-free UART
put, so two CPUs writing the console interleaved **at byte granularity** —
shredding a multi-byte glyph or an escape sequence. Two separable mechanisms
fix it, and conflating them is the standing hazard:

- The **ring** decouples the writer from the UART's bounded-but-slow full-FIFO
  spin. In the healthy case the post-push kick moves the bytes straight into a
  non-full FIFO and the transmit interrupt is never even armed.
- The **role** makes a whole write call atomic against other writers. It is
  *required* because a write larger than the ring must sleep for room, dropping
  the ring lock — so the ring lock can never span the call. See
  [[lock-cons-tx]].

The role is a sleeping park, not a spinlock: a contending writer parks, so a
long write makes peers wait without pinning a CPU.

**And the writer set was incomplete for a year, in the one place it mattered
most.** A role serializes only against writers who *take* it — which sounds
tautological and is the entire defect. The role was given to the device write
path and the corresponding syscall; the kernel's **own** direct UART emitters
were never enrolled, and one of them prints `Thylacine boot OK`, the tooling-ABI
line every gate greps for.

So a boot where the compositor wrote the console concurrently produced

    Thylacine tboapot esOKtr
    yd: scanout pending-direct 0 (1280x800)

— the banner woven byte-wise through the compositor's line. The harness greps
the exact string, does not find it, and times out reporting no boot marker. **A
provably healthy guest** (same log: login reached, both users authenticated,
zero extinctions) **reported as a boot failure.** It was found by a gate it
failed, and read off both halves rather than inferred.

**A flush is not a lock, and the earlier half-fix is the demonstration.** The
banner path already flushed the transmit ring before emitting — a fix from a
previous audit whose comment names this exact tear. Flushing drains what is
*already* queued; a peer starting a write immediately afterwards refills the
ring while the caller is still mid-emit. **A flush is a point in time; the
hazard is an interval.** The role is what makes the peer park instead, and the
flush now happens *under* it.

**The role is not enough either.** An echo and a diagnostic line are pushed without it, and
the ring drains on any CPU while `uart_puts` is at its bytes. The last line of a switched-off
machine was torn that way (2026-12-27, [[sub-kernel-power]]). So the banner and the three
lines before it are one push each now, still under the role, which keeps them together.

The kernel-emitter bracket has two deliberate edges:

- **It prefers a torn line to a dropped one.** The begin call returns false when
  a death unwind interrupted the park; the caller then emits *without*
  serialization rather than losing the line, and must not call end.
- **It is explicitly not for the extinction path.** That runs on a dying machine
  and must stay lock-free and bounded. **A serialization primitive that can park
  is exactly wrong where parking may never return.**

  What the crash path takes *instead* (2026-08-18, closing
  `seam-extinction-line-unserialized`) is **the ring lock itself**, and the
  reasoning is worth keeping because the seam prescribed the role and the role
  would not have worked: **the drain never consults the role.** Bytes a peer has
  already pushed still pop into the FIFO from cpu0's TX IRQ or a peer's kick, so
  a role-holding crash emitter would still be interleaved. The ring lock covers
  the push *and* the pop, and every steady-state producer is under it.

  So the winner masks IRQs, takes `g_cons_tx.lock` by a **bounded raw try-spin**
  (20 ms wall clock plus an iteration backstop), flushes the whole pre-crash ring
  under it, and then **holds it forever** — every path through `extinction()`
  ends in `_torpor`, and a release would let the next push land mid-banner. Past
  the bound it emits unserialized and reports the miss after the dump.

  **Except before the MMU (2026-10-27).** With stage 1 off every data access is
  Device memory, where the lock's exclusive need not complete: measured, an
  extinction while the first tables were built printed nothing on HVF or on thyla-pi's KVM.
  `cons_tx_claim_for_dump` therefore returns at once when `extinction_mmu_off()`
  says so: only the boot CPU runs then and nothing has been staged, so there is
  nothing to serialize against. Asked in the claim itself, it covers both
  callers, `extinction()` and `el1_sync_runaway` ([[sub-kernel-halls]]).

  Three properties, each the **inverse** of the console-word claim in
  `extinction.c`, for one reason — *who holds the thing you are waiting for*.
  That word's holder is a dying peer that never releases, so try-once is right
  there. This lock's holder is a **healthy** peer that releases in microseconds,
  so a bounded spin is right here and a try-once would fail in exactly the case
  it exists for. And it is **raw** (`spin_trylock_raw`) because the counted
  variants dereference `current_thread()` through TPIDR_EL1 — see below.

- **A dying-machine path may not call a primitive that reads state the crash may
  have destroyed.** The predecessor flush used the *counted* `spin_trylock`,
  whose `spin_preempt_inc` dereferences `current_thread()`. The
  `recursive_kernel_fault` fault variant installs a wild TPIDR **on purpose** —
  so the flush faulted *inside* the extinction path, the nested faults reached
  the EL1-sync runaway which called the same flush and faulted again, and the
  depth-past-max arm parked silently. That variant emitted **nothing at all** for
  about a month (main#244), measured by stash with a counted-trylock control.
  The counted-spinlock retrofit inherited every existing `spin_trylock` caller
  and nobody re-asked whether the one on the crash path could survive it.

- **The guarantee reaches only writers that go through the ring.** Kernel
  diagnostics that still call the direct emitters at steady state sit outside it
  and can still interleave with the banner from a peer CPU (main#243); `IPI_HALT`
  would subsume them.

A write returns **short** on either a stalled consumer (the room wait is
deadlined) or a dying thread. Short is POSIX-legal and is the inherited
disposition: a bounded-and-lossy console beats a wedged writer. It must never
become a hang.

### A caught note ends a Linux caller's wait (2026-10-05)

Every wait a console read or write blocks in is a `noteintr` wait (ARCH 8.8.3),
so a caught note ends it for a Linux caller inside a call on signal(7)'s list,
and for nobody else: a native reader or writer, and the kernel's own writers,
still ride the note out. The read side has three waits, all before the first
byte is drained: the reader-slot wait, the episode park (an arriving frozen
reader's, and a vacating one's), and the data wait. Each returns `-EINTR`
having taken nothing; the vacate path is reached only with nothing drained, so
the note never costs input. The write side has three too: the writer-role wait,
the episode park and the room wait. The role wait and the park come before any
byte moves and return `-EINTR`; the room wait ends the write the way the #67
deadline does: the count of what went out, or `-EINTR` when nothing did, which
is how Linux's tty write answers. `cons_tx_role_acquire` takes a `caught_ok`
flag because its other caller, `cons_kernel_writer_begin`, has no EL0 to return
`-EINTR` to: it passes false, and a caught note never ends that park. Every
exit releases what the call took, the reader slot or the writer role.

`cons_kernel_flush` sends what the ring holds at that moment to the UART and takes no
role. It is for the one caller after which nothing drains the ring, the end of the machine
([[sub-kernel-power]]). The ring counts the bytes that have left it (`gone`), so the flush
knows when the last of those is out though programs write on. The same loop, until the
ring is empty, runs under the writer role before the boot banner.

The UART's own wait of 50 ms runs out on a wire that is read, too: the TX interrupt fills
the FIFO again as long as the ring has bytes. Until 2026-12-27 the flush took that for a
wire without a reader and gave up after one such wait. QEMU's serial line takes bytes at
once, so no run had shown it.
It goes on for two seconds now, and says whether it got there. A wire that let nothing go in
all that time has no reader: the ring remembers that (`unread`), and nobody waits for the
wire again until a byte has left. A wire that only stands for a moment is waited for. The
loop offers the CPU after each wait, since a system call is not preempted. The boot waits at
five places, before its lines and for the room of each. On a wire that nobody reads that is
four seconds in all at most, since the FIFO still takes some bytes in the first wait. On one
that goes on but is far too slow it is ten.

A short write means the same to both sinks. The process write taps the renderer
drain once, after its pushes, with what went out, so the count it returns is
what reached the serial ring and the drain alike, and a caller that sends the
rest again reaches each sink once. Before 2026-10-05 the write tapped the whole
staged chunk ahead of the push: the #67 deadline then left the drain holding a
tail the caller had been told did not go out, and a caught note's short count on
a merely full ring would have made that routine at 115200 baud. The tap is not
per push either. The serial ring can take a chunk in two pushes with a peer's
unit between them, and the single tap keeps the chunk one unit in the drain, the
sink that interprets escape sequences. The operator chose this order over the
earlier tap-first rule ([[dec-2026-10-05-console-mirror-tap-order]]). While the
serial side is silenced, or the echo capture stands in for it, the drain is the
only sink and takes the whole chunk at once. Echo and the diagnostic lines still
tap first: neither is ever sent again, and both drop whole.

A frozen reader keeps its place across the note. A reader frozen by a trusted
episode re-takes the slot by waiting rather than taking the busy guard's `-1`,
because the attached authority may still hold the slot at END. When a note ends
a frozen wait (the door park, the vacate park, the vacate re-take, or a slot
wait the reader took because it had been frozen), the thread records
`cons_frozen_unwound`, and its next console read starts as a frozen reader and
waits for the slot. The next read consumes the mark at entry. A native thread
never sets it, because a native wait never unwinds for a note; rfork does not
copy it, and exec clears it with the rest of the outgoing image's note state. A
mark that outlives the episode costs one later read a wait where the guard would
have refused it, which is how an attached reader already behaves.

### Diagnostics take the ring too

The direct UART emitters spin on a full FIFO for a bounded time *per byte* —
and that bound does not compose. Ninety bytes of diagnostic emitted
back-to-back under the global process-table lock is seconds of interrupt-dead
time with that lock held, which is precisely the stall the per-byte bound was
introduced to prevent.

So kernel diagnostics have their own emitters that push into the transmit ring:
never spinning, dropping on a full ring, kicking the FIFO once per call. They
take only leaf locks and wake outside them, which makes them legal from
interrupt context and from under any lock ordered above — the same path echo
already takes from the most constrained context in the kernel.

They deliberately do **not** consult the echo capture buffer, which exists so a
test can assert exactly what was *echoed*; a diagnostic landing in it would
corrupt the assertions it exists for.

### Receive back-pressure

**Both** producers are refused rather than silently dropped, and the admission
answer is returned to them. The graphical renderer's keyboard feed returns a
**short count**. The serial drain cannot hold a byte for a re-offer without
leaving everything behind it unread, a BREAK and a Ctrl-C included, so its
refused bytes wait in a **side queue** (vote 73, 2026-11-05): 4096 entries under
the console lock, moved into the line discipline by the reader after each drain
and discarded by BEGIN with the ring. `cons_rx_receive`, the drain's entry,
never refuses: a BREAK is the SAK as read; a byte with nothing queued ahead
goes straight to the discipline; any other waits its turn. An ISIG Ctrl-C that
must wait posts its interrupt at once and keeps its place as a *signalled*
entry, so its discard of the pending line lands in order — the line typed before
it goes, the line after it survives, as if the ring had had room. A full queue
drops the newest byte and counts it (`rx_drop_side`); a signalled Ctrl-C there
takes the newest entry's place, the displaced byte counted. Since only a refusal
starts the queue and both refusing arms need the ring more than half full, a
non-empty queue implies a non-empty ring once the reader has moved, so poll's
`count > 0` and the reader's sleep cannot strand a queued byte. The mode write that
takes ends out of the ring can empty it with no reader due, so it moves the queue in
the same lock hold. A ^D read in line mode that must wait is an *end* entry, and that mode
write takes those out of the queue as well: a ^D goes with the line mode it was typed in,
and is neither the raw prompt's key nor the next job's end (S29-575,
`cons.eof_ends_its_own_job_only`). One read raw is a key.

Two properties make the refusal honest rather than a narrower drop:

- **The room check is per-operation, not per-byte.** A canonical Enter pushes the
  whole assembled line plus its terminator in one call, so the check reserves
  the whole flush under the console lock before pushing any of it. A per-byte
  check would push until the ring filled and count the remainder — dropping the
  *tail*, terminator included, so the line silently became a different, shorter,
  unterminated line.
- **A refusal changes nothing.** The line stays assembled, the terminator is not
  consumed, and nothing is echoed — the echo moved *inside* the accepted branch,
  because echoing a refused byte shows the user a character the console did not
  take and then shows it twice when the producer re-offers it.

Ordinary cooked bytes need no ring room, so typing keeps assembling behind any
amount of unread committed input; the drain no longer reserves a whole line's
room before reading a byte.

The counters distinguish the two dispositions by name: back-pressure (a raw byte
or a cooked flush refused for room) is not loss and does not arm the report,
while a real drop is a byte past the line limit. A third counter exists to stay
**zero** — a push that fails after the room check succeeded would mean the two
disagree, so it is an invariant witness rather than a statistic.

**The real drops arm a one-shot report (#95).** Until #95 all three RX drop sites
were silent, and the shape is why that mattered: a dropped input byte truncates a
command that then *runs anyway* (`sleep 30` observed as `sleep 3`). Each site now
names its counter under the console lock — the two back-pressure counters (`rx_bp_raw`,
`rx_bp_flush`; refusals, not losses, and so they do **not** arm the report),
`rx_drop_line` (past the line limit), the zero-witness `rx_drop_ring`,
`rx_drop_side` (a serial byte that met a full side queue), and
`rx_drop_modeflush`. That last is the drop the mode-flip discipline above does
**not** cover: a consctl write clearing ICANON *delivers* the half-assembled
canonical line, a full ring takes none of it, and the fragment's tail is lost so
the terminator arrives as a raw byte — #95's exact truncated-command shape,
reachable by ordinary type-ahead volume (the shell re-arms canonical mode before
it drains), not only by a wedged reader. The real-drop counters set
`drop_report_pending`, which a `drop_reported` latch emits **once** and then
silences forever, gated on `boot_is_complete()` so the boot window's own
self-emitted drops do not fire it. That one-shot latch is a **known-open hazard
(#95)**: it is spent by its own test, so a genuine post-boot drop after the test
has run reports nothing — the latch must be re-armed, or the report keyed on
something the test does not consume.

**A full ring never suppresses the trusted path.** A serial BREAK is recognized
before any admission logic and ungated by the mode flags, because it is a line
condition rather than a data byte, and since vote 73 the drain reads it on
arrival whatever the ring and queue hold; the secure-attention trigger cannot be
starved by filling the ring, end to end (`ls-serial-sak-typeahead`).

The UART receive lock orders *before* [[lock-cons]], and nothing holding the
console lock takes the receive lock, so no reverse edge exists.

### The interactive-band promotion

A trusted console reader is promoted to the interactive scheduling band, so its
wake preempts normal work and a keystroke's echo paints promptly. The gate is
**deliberately narrow**: it requires the reader to be console-attached or the
console owner. An ungated promotion would let any unprivileged program that
reads its stdin self-promote above normal work and starve it, since the console
is inherited as stdin by foreground children and the band has no aging.

A band pre-check keeps the (locking) ownership query off the path once a reader
is already promoted, and bounds it to typing frequency for a reader that stays
normal.

The renderer's drain reader gets the same promotion for the same reason — it
*is* the display — and there the gate is structural, since only the bound
renderer can reach that read.

### The control file and the window size

The control surface is a **file with a text grammar**, not an ioctl — the Plan 9
idiom. Whitespace-separated `+name`/`-name` mode tokens, plus three value verbs —
`winsize <cols> <rows>`, `beacon <tier>`, `serialsilent <0|1>` and `logserial <0|1>` — all staged in
the same atomic parse as the mode tokens.

**The whole write is atomic**: every token is parsed before any is applied, so a
single malformed token rejects the write and leaves the mode unchanged. That is
the guarantee a terminal-attribute API needs, and it is why the parse and the
apply are separate passes.

A mode change **discards any half-assembled canonical line**, so a
canonical→raw→canonical flip cannot strand a fragment that then prepends the
next line. The production path and the test hook do the same thing here, so a
fragment-survival regression would be caught.

**The discard is deliberate — it is what a terminal API buys with a flushing
attribute-set — and it imposes an ordering rule on every writer of the control
file: set the mode BEFORE emitting the prompt that invites the input, never
after.**

A flip placed *after* the prompt loses a race against a fast typist twice over.
The racing byte is **echoed**, because the pre-flip mode is still in force, and
then **discarded** here — so the user sees a rendered prefix of their passphrase
and the read silently returns a truncated one. Two failures from one window, and
the visible one is a disclosure.

This dossier previously carried the opposite claim, inherited verbatim from the
source: *"no current consumer flips mid-line; login flips between completed
reads."* The login passphrase prompt did exactly that. **The claim held because
the window is narrow, not because it was shut** — which is the difference
between a property and a coincidence, and it is invisible from the code that
relies on it.

The window size posts its change note **iff the size actually changed**. An
unchanged rewrite must not post: a repeat-post storm would be a notes-queue
denial of service against the owner's process group. The post happens after the
console lock drops.

**The `beacon` verb is the console side of the render-tier chain (H-1/H-1a).** A
renderer advertises its Beacon render-capability -- `beacon rich`/`cells`/`none`
-> `beacon_tier` (`CONS_BEACON_NONE`/`CELLS`/`RICH`), staged and applied exactly as
winsize is, mutated and read under the console lock; `cons_beacon_tier()` is the
reader, and the tier resets to NONE when the renderer goes (a respawn re-advertises,
like it re-writes winsize). It confers nothing -- a lying tier changes only how
consumers FORMAT bytes, never any authority -- which is why the console can expose
it (the shell reads it and exports `BEACON`, [[sub-beacon]] /
[[sub-utopia-interactive]]) with no capability question.

**The `serialsilent` verb routes EL0 output away from a superseded serial line
(DISPLAY-MODES 1b).** When a graphical renderer is the PRIMARY display
(`thylacine.display=gpu`), the display owner sets `serialsilent 1` and EL0 program
output to the UART is dropped -- the write SUCCEEDS fully (the program is neither
blocked nor errored; only the bytes are not emitted), read locklessly in the
`cons_emit` paths. It is a display-routing decision by the display owner, never a
termios flag, and the SAK path restores serial output unconditionally
(`cons_serial_silent_clear`, the audit F2 fix) so the trusted path is never left
dark.

**The log is a stream of its own (DISPLAY-MODES 3.5, [[dec-2026-12-25-the-log-off-the-screen]]).** `SYS_PUTS`
enters by `cons_log_write`, everything else by `cons_output_write`; both are `cons_write`, with the same
role, units, freeze and short counts. `cons_write` decides two things once for each call. The bytes are
`loud` when they are the log's and the renderer has said `logserial 1`: they reach the serial ring though
`serial_silent` is set, and are cooked with ONLCR whatever the termios word says, for that is the mode of
whoever has the screen. They stay `aside`, off the drain, unless the writer has `PROC_FLAG_POWER_KEEPER`
([[sub-kernel-power]]): the steps of a shutdown are for the person in front of the screen and for the Mac
app, which reads them from the serial line. Such a chunk is tapped whole first and then copied to the line,
whether the line is silenced for the rest or not (it is not before the renderer's first picture, nor after a
BREAK on it); a line that nobody takes from cuts the copy, and the count that the writer gets is the screen's. There is no state in which the log has no medium: with the
drain closed it goes to the serial line by the ordinary way. The
flag lives under the console lock beside `beacon_tier` and is reset with it before the drain is disarmed. A
word that is said after the open of a drain is therefore the opener's own, and nobody before it wipes it. One
that is said before the open can be wiped by the close of the renderer before; aurora says `logserial 1` before
its open, so that no line gets into the drain, and once more after it. The SAK does not touch the flag, since
the log is on the serial line already.

### The renderer drain and feed

The output tap sits in the single emit point both program output and echo
already cross, so the renderer sees exactly the byte stream a terminal would
display. On serial-bearing media it is a **mirror** — the UART path continues
byte-identical, so the host terminal, the boot-banner contract and the serial
trusted path all keep working.

Writers never block on the renderer. A stalled or dead renderer must not wedge
every console write, which is why the drain drops rather than back-pressures.

The feed injects the renderer's decoded keystrokes into the *existing* line
discipline — cooking, echo, signal generation, canonical assembly, all
unchanged and backend-independent. Its one hard property is [[inv-i27]]'s: the
line-condition parameter is **hardwired false**, so no feed byte sequence can
synthesize the attention key.

A full ring refuses the feed with a short count, and the renderer re-offers what
it holds. A cooked Ctrl-C behind a refused terminator in one write is still
honored (`cons.feed_intr_behind_refused_line`): it takes that line and what the
write held between them, so a reader that never comes cannot hold it up. A raw
one waits its turn, since consuming past a refused byte would leave a hole in the
stream, and a renderer whose held bytes never drain holds it for as long as they
wait.

A fresh drain open starts a fresh **epoch**, discarding the previous holder's
bytes so a new renderer never paints a dead one's tail.

## Data structures

Four file-scope statics: the input state, the drain, the transmit ring, and the
capture buffer. Three Rendez (data, manager, drain) plus the transmit room
Rendez, all statics. One per-thread field lives outside the file:
`Thread.cons_frozen_unwound`, the mark a frozen reader carries across a caught
note's unwind.

**The hook lists are file-scope statics, and that is a real property, not an
accident**: the registered-object-lifetime hazard — a sibling freeing an
embedded list while a poller sleeps on it — structurally cannot arise here,
because the lists are immortal. Every other pollable object in the tree has to
argue this; the console does not.

Three Rendez are **single-waiter** (data, drain, room), each with its own
argument: the two readers by an explicit busy guard, the room by the writer
role's exclusivity. See [[haz-single-waiter-rendez]].

## Concurrency

**The console episode's four list walks are owed under the process table lock**
(the poll chunk, 2026-10-28): `cons_episode_wake_all` calls `proc_wake_or_owe` on
`g_cons`'s four records (`poll_list`, `episode_waiters`, `reader_waiters`,
`episode_poll_list`); `wakeup(&g_cons_data_rendez)` stays inline (O(1)). Every
production BEGIN runs on the console manager through `proc_console_sak_from`,
whose release walks them before the manager's relay, so [[spec-cons-poll]]'s
atomic Begin + WalkBoth remains a faithful abstraction.

[[lock-cons]] and [[lock-cons-tx]] carry the full discipline; the drain lock is
[[lock-cons]]'s shape applied to the output ring.

The console-wide rule: **only `wakeup` from interrupt context**. Every other
wake — the poll-hook walks, the note posts — is relayed to the manager thread.

The single-reader guard is a flag, not a Rendez: a second concurrent blocking
read returns `-1` rather than parking, because the data Rendez is single-waiter
and a second sleeper is an extinction. Refusing is strictly better than racing
into that.

## Invariants enforced

**[[inv-i27]]** — the trusted path. This file owns the recognizer (stateless,
unconditional of the mode flags, a line condition rather than data), the
hardwired-false feed parameter, and the deferral that lets the transition run
where it can take the process-table lock.

**[[inv-i9]]** — no lost wake, across the deferral. Modelled by
[[spec-cons-poll]]; the mechanism is register-then-observe at *two* levels, the
poller's and the manager's.

## Error paths

`-1` for bad arguments, for a second concurrent reader on either input ring,
for a second drain open, and for a malformed control write. A **short** count
from a write on a deadline, a death or a caught note. `0` from a read only on a
death with nothing buffered, or from the drain when disarmed and empty (end of
file). Kept log lines meet the same deadline as a writer's bytes: a serial line that nobody takes from loses all that is still kept, not one
chunk after another at 20 ms each (`cons.episode_kept_lines_at_a_dead_line`). `-EINTR` (`-T_E_INTR`) when a caught note ends a Linux caller's wait
before a byte moved — the read returns it rather than `0`, which a Linux reader
would take for end of file.

Otherwise no errno distinction — the console predates the errno surface and
has not been converted.

## Performance

Per output byte the ring trades an MMIO status read plus a data write for a
spinlock plus a memory store — a win, and especially so under hardware
virtualization where each MMIO is an exit.

The echo path kicks the FIFO immediately rather than batching, because typing
latency is user-visible and an echo is at most a few bytes.

Two diagnostic counters are worth watching together: **room waits** counts
writers that back-pressured on a slow consumer, **dropped** counts the ones that
gave up.

## Prosecution

- **Nothing that needs [[lock-proc-table]] may be called under [[lock-cons]],
  and the hook-list walks run with it released.** This is the whole deferred
  design; a new deferred action joins the flag set, it does not shortcut.
- **A new interrupt-context readiness source must relay.** [[lock-poll-list]]
  IS irqsave since 2026-09-21 (audit round 4 F3 -- it nests under
  [[lock-cons]], which the RX handler takes, so an interruptible holder was an
  ABBA through the interrupt edge); that fixed a deadlock, it did not license
  an O(pollers) walk in the handler.
- **The two transmit producers keep opposite blocking contracts.** The write
  path may sleep for room; echo must never. Blurring them puts a sleep in an
  interrupt handler or a drop in a program's output.
- **The room Rendez stays single-waiter, or becomes a list.** Its soundness is
  the writer role's exclusivity, not an accident of the current callers.
- **The room wait stays deadlined**, and a write may stay short. Removing either
  converts a lossy console into a wedged one.
- **The ring drain and the transmit-interrupt re-evaluation stay in one critical
  section**, or a non-empty ring can be left with interrupts off — a silent
  console wedge.
- **Echo-off must remain total.** Any new echo site is gated on the flag, or the
  password mask leaks — to the serial line *and* to the renderer's drain.
- **The attention key stays unconditional of the mode flags.** It is a line
  condition; gating it behind a termios bit would make the trusted path
  configurable.
- **The feed's line-condition parameter stays hardwired false.**
- **The control write stays parse-all-then-apply**, and a mode change keeps
  discarding the partial line. **Every consumer owes the ordering**: mode
  first, prompt second. The kernel cannot enforce it — a flip after the prompt
  is a well-formed control write — so it is a contract on the writer, and the
  failure it produces is a rendered secret plus a truncated read.
- **A new kernel emitter of the tooling-ABI strings takes the writer role.**
  The role protects only against writers who take it, so enrolling a path is
  not optional hardening; a path left out is a torn line that reports a healthy
  boot as a failure. And **flushing first is not a substitute** — it drains the
  past, not the interval.
- **The extinction path stays out of the writer role** — it runs on a dying
  machine and must never park — **but it is no longer outside the ring lock.**
  Since 2026-08-18 the crash emitter *holds* `g_cons_tx.lock` from before the
  banner to `_torpor`, taken by a bounded raw try-spin. Two consequences for
  anything added here: a new ring-lock acquirer must be bounded or IRQ-safe and
  must never be reachable from the crash path, and the claim must stay **raw** —
  a counted variant reintroduces main#244 exactly.
- **A non-empty side queue means a non-empty ring once the reader has moved.**
  Anything that takes entries out of the ring must move the queue after it (the
  reader does, and the mode write that takes the ends of input),
  and anything that discards the ring (as BEGIN does) must discard the queue in
  the same lock hold, or a queued byte is stranded or outlives the SAK.
- **The window-size post stays iff-changed.**
- **Nothing holding [[lock-cons]] may take the UART receive lock**, or the
  receive lock order becomes cyclic.
- **The interactive promotion stays gated on the trusted console roles.**
  Ungating it is a starvation vector from unprivileged code.
- **A new field read from a sleep condition must be a relaxed atomic.**
- **A caught note ends only a wait that has moved nothing.** A read returns
  `-EINTR` only with nothing drained and a write only with nothing written; a
  write that moved bytes returns their count. A path that returns `-EINTR`
  after a byte moved loses that byte to the caller's retry. And a `noteintr`
  wait must return on `NOTEINTR`, never loop back into a wait: the note's claim
  lasts until the EL0-return tail, so the next wait unwinds at once.
- **A kernel writer never takes a caught-note exit.** `cons_kernel_writer_begin`
  passes `caught_ok` false; a kernel emitter that returned early on a note
  would drop a tooling-ABI line.
- **The process write taps once, after its pushes, with what went out.** A byte
  tapped before the caller learns it did not go out is shown twice when the
  caller sends it again, and a tap per push lets a peer's unit land inside the
  chunk on the renderer. A new exit from the room wait leaves through the one
  tap.
- **A frozen wait that unwinds for a note leaves `cons_frozen_unwound` set.** A
  new frozen wait, or a new exit from one, that returns `-EINTR` without the
  mark sends the retry to the busy guard's `-1`, which a Linux shell reads as
  its console closing.

Kept log lines: is there a state in which `g_cons_held` holds bytes, no episode is open and `cons_held_main` sleeps (every writer would wait for
ever)? The bytes enter only while the flag is set, the flag is cleared under the same lock, and `cons_episode_wake_all` asks `cons_held_due` and wakes the thread after it (an episode that opens in between has an end of its own). Does anything
write the console between END and the flush that is not attached? Witnesses: `cons.episode_keeps_log_lines`, `cons.episode_log_line_waits_for_room`,
`cons.episode_cuts_no_log_line`, `cons.episode_keeps_a_cut_flush`, `cons.episode_keeper_line_waits`.

## Seams

- **A single reader.** The console is one reader at a time by construction. A
  multi-reader lift means replacing two single-waiter Rendez with wait lists.
- **A dedicated revocation note.** The attention key currently signals the
  displaced owner only by removing its attach bit, because the note it used to
  reuse became a real terminating signal. See [[inv-i27]].
- **Per-fd terminal attributes.** The console carries one global termios word
  (since C2-k1b, `cons_termios_get` also renders that same word as a Linux
  `struct termios` for the VIVARIUM `isatty` / `tc[gs]etattr` ioctl -- a read-only
  projection, still one global word); per-fd belongs to the pseudoterminal surface.
- **The exclusive board-era output switch.** On a display-only board the serial
  side should be suppressed rather than mirrored; the tap composes with that
  (the selector will gate the UART emit, not the tap).
- **Errno.** Every failure but the caught-note `-EINTR` is `-1`.

## Caveats

- **The mode-line render's documented minimum buffer is wrong, and provably
  so.** The header contract says the caller needs at least 34 bytes. The window
  size verb appended a tail whose bound check reserves the worst case
  unconditionally, so the true minimum is **54** — and a caller that allocates
  exactly the documented 34 gets zero bytes back, every time, forever. It is
  fail-safe (the renderer returns nothing rather than truncating, and the one
  production caller passes a comfortable buffer), so nothing is broken today.
  What makes it worth recording is that the *test already encodes the correct
  behaviour* — it asserts that a 40-byte buffer yields zero — so the header and
  the test suite state contradictory contracts, and only the header is what a
  new caller reads. The standalone window-size render has the same drift one
  byte wide: its header says at most 21 bytes, its own bound check and comment
  say exactly 20.
- **The echo capture buffer is not lock-protected.** It is test-only state, and
  the discipline — never enable capture while a live receive interrupt could
  reach the emit path on another CPU — is a rule rather than a mechanism. Sound
  today because capture is strictly single-processor test-time.
- **The manager hold is a test hook that changes a wake condition.** It makes a
  held manager's condition read false so it re-parks *without consuming* pending
  flags, which is what makes the deferred-wake tests deterministic on multiple
  CPUs. It is inert in production, but it is a test hook inside the modelled
  relay, which is a place to be careful.
- **There are now two such hooks, and the second is more interesting than it
  looks.** The force-full hook makes the ring's room query report FULL while the
  admission query — which reads the count directly rather than the room — still
  reports space. **That divergence between two views IS the race**, and
  single-threaded it is otherwise unreachable. It is the general technique worth
  naming: *to test a race you cannot schedule, construct the state disagreement
  the race produces rather than trying to reproduce the timing.* The cost is the
  same one the manager hold carries — a production-inert hook living inside the
  machinery it validates, where a future refactor could make it non-inert
  without any test failing.
- **The file's own opening comment is thoroughly stale.** It describes a
  write-only console whose reads return end-of-file and whose control file is
  "held until a later phase" — the state of the world several arcs ago. Every
  one of those has since landed. The per-section comments are current and
  excellent; only the header block is archaeology.
- **The `.wstat` slot refuses unconditionally**, so the reported mode is
  immutable — which is consistent, since the Dev does not enforce it either.
  As with the introspection Devs, the mode bits are documentation and the gate
  is the check at the call site ([[sub-kernel-devdev]]).

## Provenance

[[chg-2026-08-02-console-sweep]]; [[chg-2026-08-16-cons-writer-set]] the
kernel-emitter writer role, the mode-flip ordering rule, and the holdback
strand.

[[chg-2026-09-06-cons-consctl-verbs]] adds the three consctl surfaces that landed
after the 2026-08-18 update: the `beacon <tier>` verb + `beacon_tier` (H-1/H-1a --
the console side of the render-tier chain, confers nothing), the `serialsilent
<0|1>` verb (DISPLAY-MODES 1b -- the display owner routes EL0 output off a
superseded serial line; SAK restores it unconditionally), and `cons_termios_get`
(C2-k1b -- the global termios word projected as a Linux `struct termios` for the
VIVARIUM ioctl). The extinction ring-lock tearing (455c651d / 7dd5be19, both
2026-08-18) was already the update's base -- borrowed.

[[chg-2026-10-05-signal7-list]] made the console's read and write waits end
for a caught note to a Linux caller (the section above), with the kernel
writers' role wait kept out.

[[chg-2026-09-06-cons-doc-absorb]] folded the #95 RX input-drop report (the five
named counters, `rx_drop_modeflush` as the mode-flush drop the mode-flip section
did not cover, and the boot-gated one-shot latch with its known-open
disarmed-by-its-own-test hazard) at the 111-cons absorption.

## A diagnostic line stands in its caller's buffer

`cons_diag_line_init(l, buf, cap)`: the line is assembled in `buf`, at most `CONS_DIAG_LINE_MAX`
bytes of it, and what does not fit is cut, with the line end still there (`cons.diag_line_small_buffer`:
every size from 0 to 20, with a guard behind). The three lines of a close that a server refused
(`kernel/9p_attach.c`) take 64 bytes: they lie at the bottom of every 9P chain, and the kernel's
deepest one is 192 bytes shorter for it.

## `cons_diag_line_emit` returns whether the unit LANDED (2026-08-18)

The push is **all-or-nothing**: a full ring drops the whole unit and folds it
into `g_cons_tx.dropped`, indistinguishable from any other drop. The emit
therefore reports success, and **any caller that spends a one-shot latch, a
dedupe bit, or a bounded budget on the line MUST check it and spend only on a
`true`**.

This is not hypothetical tidiness. `viv_report_unserved` consumed its dedupe
bit and its 96-line budget *before* the emit, and under back-pressure from a
guest writing `/dev/cons` the drop is **deterministic, not racy** -- the
room-wait wakes on ONE free byte and refills, so the ring sits at capacity and
a 107-byte all-or-nothing unit never fits. Each dropped line was marked seen
forever with the budget one lower, so the census silently under-reported while
still reading as a measurement.

**The general rule, because the trap is in the swap and not in either
primitive:** a diagnostic rerouted from `uart_puts` (spins per byte, always
emits) to `cons_diag_line` (never spins, may drop) changes the failure mode of
every budget spent around it. Re-examine the accounting whenever the emit
primitive changes, not just the call.

`kernel/proc.c`'s callers were checked and are fine -- they spend no latch and
no budget, so a drop there loses one line and marks nothing.

Two forms are for the serial side alone, as `uart_puts` is: neither reaches the screen
(`cons.line_for_the_serial_side`). `cons_diag_line_emit_serial` is otherwise the same.
`cons_diag_line_say` is for a line that must not be lost to a full ring, from a caller that
may wait and holds no lock. The switch-off's lines and the boot banner use it.

The line waits for its room in the same loop as the flush. A program that writes on is parked
for room and takes each byte as soon as the ring has sent one, so a ring that is full stays
full. While a line waits, its length is therefore kept from all others (`kept`, one function for
each push and for the writer's wait: `tx_room`). An echo or another diagnostic line is dropped
then, as on a full ring: at the pace of a paste, echoes would take each byte that comes free.
The line goes in under the hold of the lock that saw the room, whole. It is never written past
the ring: when two seconds did not make the room it is dropped and counted in `dropped`, as
any other. **The record in memory has it all the same** ([[sub-kernel-uart]], `uart_keep`), like every unit that goes
into the ring and every whole unit that the ring refuses; `cons.ring_and_record` holds both. Only before the ring is armed does it go to the wire itself. The witnesses are
`cons.line_waits_for_its_room` and `cons.line_on_a_wire_that_stands`.

The loop wakes the parked writer after a drain that moved bytes, as the interrupt does.
`cons_tx_kick` does not. A writer whose wake is lost sleeps on to its own deadline of 20 ms, looks
once more and goes on ([[sub-kernel-rendez]]), so such a loss costs time and shows in no result.
The tests of the two wakes therefore set that deadline far (`cons_test_tx_room_wait_far`):
`cons.tx_room_wait_and_deadline` for the interrupt's, `cons.tx_flush_wakes_the_writer` for the loop's.

**What else is told, and by whom it is seen.** Everything that is said goes out by itself: an echo, a write,
a line, the lines kept through an episode, a write longer than the ring (`cons.what_is_said_goes_out`, on a
wire that counts what it takes, `uart_test_tx_sunk`). A line that makes room wakes the writer who waits for
it (`cons.line_gives_a_writer_its_room`), a Ctrl-C and a drain wake the manager (`cons.manager_is_woken`;
`cons_test_mgr_rests` says when it sleeps), a byte and the close wake a parked drain reader
(`cons.drain_reader_is_woken`). The reader's slot goes on to the next reader when it is let go and when an
episode takes it from its holder (`cons.slot_goes_to_the_next_reader`).

**A console without an interrupt.** `cons_tx_poll_main`, a kernel thread that `boot_main` starts where the
UART has no line, takes the ring to the wire: every 2 ms while something stays in it, and asleep without a
clock over an empty one. Whoever may have left a byte there wakes it (`cons_tx_poll_wake`, out of
`cons_tx_kick`), and nothing else would, so a loss of that wake is a console that stands until the next
one is given. QEMU's `virt` has the interrupt and never runs the thread; `cons.a_byte_left_wakes_the_clock`
asks on every machine, and lends it a thread where none runs. The same call at the end of `cons_tx_drain_until` repeats what the one who
left the bytes has said or says next.

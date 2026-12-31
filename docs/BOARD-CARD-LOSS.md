# When both disks go away

Proposal for [section 12, vote 46, point 3](BOARD-STORAGE-DESIGN.md).
Astra and Leda, 29 December 2026, #bare-metal 1389–1395.
The [server's stdin watch](BOARD-CARD-WARDEN.md#warden-death-and-the-card-server-vote-46)
was there before. joey, Warden, cardfs and a console helper have the
pipe of this notice. Lictor has the private reader, the trusted strip and the news,
and the compositor hears of it and has a strip of its own. Both strips
were read off a guest's screen with a made-up loss. On the emulated
Pi 4 the real writers were held through two starts and a shutdown, and
with the server killed the console had the sentence 0.2 s later, with
the card pulled out 1.7 s later, each time once. A Warden with a
spoilt word for the notice started no driver. Those runs had the
Warden that kept its writer. With the one that closes it behind its
readiness write the killed server gave the same (b26863f80). Any
physical use remains separate.
The operator approved its words and its place on 29 December 2026
(votes 48 and 49, dec-2026-12-29-what-people-see-when-the-card-is-gone).
The private spawn convention below reserves no new kernel interface.

> Both disks are unavailable until restart. Unsaved changes may be lost.

The same fixed words appear on the text console, in a normal session
or on the secure attention screen. The event is the loss of the server
for this boot. The text makes no promise about the last write. Never
offer a last save, wait for an acknowledgement, open a trusted episode
or restart a driver to report it. Keep the separate serial diagnosis.
[Display modes §3.5](DISPLAY-MODES.md) still applies.

## Private spawn contract, 29 December 2026

Astra and Leda agreed on these positional descriptors in #bare-metal
1524, 1528 and 1529. The descriptors are local to the child. No new
kernel ABI or service name is involved. Keep the two halves together
on test branches until the checks below have passed.

| Entry | Word after the program name or driver grant | Additional child descriptors |
| --- | --- | --- |
| Joey to Warden, both card disks | `card-notice=3,4` | 3 reads, 4 writes |
| Private board-read to comparison Warden | `card-notice=none` | None |
| Private board-write to write Warden | `card-notice=3,4` | 3 reads, 4 writes |
| Write Warden to cardfs | `notice=3` after the two EMC2 words | 3 writes |
| Query or other storage | None | None |
| Warden to installed cardfs | `notice=3` after the two slot words | 3 writes |
| Warden to Lictor, initial and restart | `notice=3` after the restart marker if present | 3 reads |
| Joey to console helper after successful boot | None | Reader on stdin, console on stdout |

The Warden treats the word separately from `--with-fixtures`. Reject
duplicates, bad values, wrong profiles and missing endpoints before
binding any drivers. Validate a FIFO pair, same nonzero pipe identity
and correct directions on the empty pipe. Never test by sending a byte.
The private QEMU card executable also runs the no-login write check.
Only that executable with its emulator tree may accept explicit `none`
for a writable card. The ordinary Warden cannot use this exception.
No word never implies `none` when serving the card.

Keep both ends in Warden through the readiness write. Immediately
after that call, on success or error, close descriptor 4 before closing
stdout or logging. Earlier startup failures also withdraw it on rollback.
Keep descriptor 3 for Lictor restarts, even after loss. Never attach
either end to the compositor, keeper or other services.

Poll for input. A hang-up **with** data is a fault. Do not drain
the data, since a second observer might then see clean EOF.
Confirm a clean hang-up by reading at least one byte of capacity and
receiving zero. Neither polling nor confirmation may take the last
byte of a malformed notice. No PIPE data is valid.

## The stop and the notice have different witnesses

| Pipe | Who holds the writer during service | What its end means |
|---|---|---|
| Server stdin | Warden alone | Stop the whole cardfs process now |
| Notice | Cardfs alone | The last server thread can issue no further commands |

Neither pipe carries data. A process holding either writer must never
pass it to another service, make a spare copy or execute another image
with it. Use private spawn descriptors and explicit allowlists. No name
in the namespace, environment choice, session client or line of text
can assert the loss. Each reader observes the same permanent EOF. A
poller consumes no record that another poller needs. Unexpected data,
a bad descriptor or a poll failure is a broken notice path, never a
message to draw on a trusted screen.

**Arming.** Only a boot requiring both disks on the card gets the notice.
Joey creates the pair before starting Warden, hands it both ends, then
immediately releases its own writer. Pass the reader to a small program
from the initial RAM image for console output. Release joey's read copy
after launch. Start that helper only on successful boot, leaving
the initial failure line to joey. EOF remains available even if it
precedes helper startup. Warden supplies only the read end to Lictor through the
driver command and keeps a read reference for any permitted Lictor
restart. The compositor spawn starts tapestryd, which gets neither end.
Only cardfs receives a writer at spawn. Keep its extra descriptor separate
from stdin, stdout, stderr and the owner's record pipe. Reserve it for
the entire process lifetime. Cardfs never operates on it. No writable
publication if required setup fails. The physical query and read comparison leave it unarmed.

For the section 13 RAM write comparison PID 1 keeps the reader and
drops its writer at spawn. There is no Lictor. Require two other,
distinct pipes on Warden stdin and stdout. Drop the Warden notice
writer immediately after the STAYING attempt. The report pipe stays
open for WRITE. See [the write comparison](BOARD-CARD-WARDEN.md).
The notice can end normally when cardfs closes at the end of the run.
An early end during use disqualifies the comparison.

The additional cardfs word and `read-only` exclude each other.
Cardfs checks that a reader exists before its first register access.
Joey gives the console helper only the write side of the console.

**Server first.** On loss of the owner's word, stop cardfs immediately.
Never block that action on a console, graphics, the owner's final report
or the notice. In service, the last cardfs thread closes the notice
even if Warden is already blocked reporting some other child's exit.
This includes an unexpected exit zero. A permanent controller failure
must also end the server. On a confirmed exit or loss of tracking,
Warden drops the stdin writer before logging. Never signal an uncertain
PID. A live cardfs still holds the notice until its own exit.
Closing the pool file at shutdown while the server is alive does not
announce loss. Power off with the server running needs no special token.

**Warden first.** Warden's death alone leaves persistent drivers alive.
Warden's exit closes the stdin writer. The stdin watch ends the
server, which closes the notice. During startup Warden may still own
both writers and close them in either order. A notice cannot arise
from Warden's death alone while cardfs retains its copy. A cardfs
exit before publication cannot discard the event. No adoption or PID
lookup is needed.

This argument depends on trusted code holding the reserved descriptor
through process termination. The last thread closes handles in
`proc_exit_last_out` on both exit paths in `kernel/proc.c`. Its peers
cannot resume and it cannot return to userspace. A process may still
be ALIVE at this point. EOF on a general descriptor proves neither
death nor reap. For this reserved writer it establishes the last
possible userspace register access has passed. It gives no right to
reassign hardware and cannot cancel a command already in the card.
A premature explicit close would invalidate the proof. Audit spawn,
close, exec, process creation and descriptor reuse together.

## Showing it once

* **Console.** The helper reads stdin until EOF, attempts the fixed line
  on its console descriptor once and exits. Give it no keyboard, hardware,
  posting or keeper authority. A blocked console can delay only that
  helper. Never route arbitrary Warden logs through the power exception.
* **Graphics.** Include the notice reader in Lictor's existing poll set.
  On confirmed EOF latch loss, retire the fd from polling to avoid a
  permanent wake and dirty the appropriate frame. On restart sample
  the inherited reader again. Keep the words and glyphs resident.
* **Normal seat.** Lictor reports a read-only fact through its existing
  news mechanism. Make an idle client wake, remember what each reader
  has seen and include current loss on a new subscription. Have
  tapestryd paint a persistent line on the next normal frame and keep
  it across resize and repaint. That presentation has ordinary session
  trust. Its acknowledgements and lifetime cannot gate revocation.
  If the compositor has already given up, the neutral field stays
  blank until another session paints or secure attention brings up
  the trusted screen. The loss remains latched.
* **Trusted seat.** Lictor alone paints a reserved label from its local
  latch, including an already visible prompt. Do not copy compositor
  pixels or accept wording from the client. Never obscure the trusted
  identity, prompt, masked input or decision. Preserve phase, generation,
  quiescence, visibility checks, input ownership and restoration. During
  transitions defer drawing to the next permitted frame. A change during
  secure attention remains pending for the normal session on restoration.
  No new input event or permission follows from a repaint. A pending
  GPU stall defers the work. A stall during transfer or flush leaves
  the repaint due. A refusal without a stall fails the episode. Only
  a successful paint clears the debt. A newer prompt takes priority
  and follows the ordinary visibility protocol with the strip included.

**The place (vote 49).** One strip at the top of both screens until the
restart, the same words and colours. On the trusted screen it takes the
layout rows 48 to 67 under the top rail, over the full width of the raster:
the label face centred at y = 50, ink `#dce0dc` on `#4a2119`. The panel
never begins above row 68, since it is at most `h - 80` high. In the normal
session the strip has room of its own, in the layout and in hit testing,
without the trusted rail or any input. Instrument has a rail at the top
already, and a Legacy pane can begin at y = 0.

One sticky fact may need many repaints. It has no reset before reboot.
Only claim visibility when the relevant screen works. A dead display
or failed helper cannot delay storage shutdown. A Warden wedged before
publication can still hold up the notice. In service, a stalled Warden
can delay a stop requested through stdin, but cannot delay notice of a
server that has exited. An unscheduled watcher and unbounded final-close
work remain progress risks. This proposal does not implement a heartbeat.

Keep the notice separate from the shutdown
keeper's log exception.

## Reporting loss to the normal session

**Operator vote 50, 29 December 2026.** Add an opt-in
fourth class, `CARD = 8`, to the existing news mask. This bit itself
means both disks are unavailable until restart. Report it once per
interested connection in phase zero, including on first interest after
loss. Never report a healthy initial state. Silence says nothing about
disk health. During secure attention keep it pending for restoration.
Lictor draws from its own latch regardless of subscriptions. Existing
masks receive no new bit. Unlike the classes of vote 147, this conveys
a fact without a follow-up request. It is the same irreversible fact
for everyone, derived solely from the private pipe. Nobody's input
can cause it or be inferred from it. The alternative, following M37,
puts a counter in `Stats` under `GPU` and wakes display readers for a
storage event. That would change every reply for a fact that occurs
at most once. Votes 48 and 49 cover the words and placement only.

The client used to seed all interests on startup and after an
interrupted or failed read. Only SEAT, INPUT and GPU can be seeded
that way. A CARD bit can come only from an actual four-byte reply.
If an interruption might have consumed that reply before the thread
could record it, close the old connection and open a fresh one. Its
own reader state recovers any outstanding loss. Preserve bits already
published to the consumer. Once loss is known a new connection is
unnecessary. Report a failed connection through the normal failure
path. Never convert an error to disk loss.

## The strip of the normal session

What vote 49 means for the compositor (`usr/tapestryd`). It learns of the
loss by Lictor's news (vote 50) and keeps one fact, which starts false and
only ever turns true. With the disks there nothing of this has a pixel or a
row, and every carve is what it was.

* **One carve.** Under Instrument the strip lies directly under the top rail,
  which is carved with or without somebody on it. Under Legacy it begins at
  row 0. It is 20 layout rows high at the display's scale and as wide as the
  display. `workspace_area` alone takes it off, so the pane tree, a zoomed
  leaf and what the pointer hits all leave it room, and no control lies under
  it. A tree that was at its smallest before is up to those 20 rows too tall
  now, and the lowest tile loses them at its foot.
* **Nobody's surface.** The compositor paints it itself. It has no owner, no
  bind and no event, takes no focus, and no client can place, cover for good,
  move or close it. A menu that is open may lie over it until it goes.
* **A picture and no text.** The compositor has no font and learns no words:
  the rule that it paints pixels and leaves text to the renderers stands. The
  sentence is one alpha picture for each of the five scales, baked by
  `tools/bake-card-notice.py` out of the face and the metrics of the trusted
  screen's label. At 100 and 200 per cent a host test holds the picture
  against what Lictor draws, where Lictor draws it: the same but for one
  level of a colour, in the one or two pixels where letters touch. So the
  sentence begins on a whole pixel of the layout, as there.
* **Composed, whatever was there.** While the disks are gone a display never
  goes to one surface alone (Direct), nor off for want of one. A display that
  never showed anything of ours stays as it is. Where one surface had the
  display, the compositor needs a screen of its own for the first time. With
  no memory for one the display stays as it was, and it is asked for again
  every second. The log has the strip's line when the strip is there.
* **Painted with the frame's own marks**, at each repaint of them, so it stays
  over resize, a change of scale or theme, and the way back from the trusted
  screen. The turn itself is one relayout like any other.
* **Narrow or short.** A display narrower than the picture shows its start,
  one too short for rail and strip shows what fits.
* **Ordinary trust.** A client that owned the whole display before could draw
  such a strip. That is why the trusted screen has one of its own.

## Graphical guest fixture

Only in a Lictor build with `test-mode`, on a guest that has no
inherited card reader, `thylacine.test-card-loss-after=15` in the
kernel boot arguments creates a local empty pipe. Give a single
decimal delay of 1 through 300 seconds without leading zeros. The
deadline starts at READY. It shortens a longer or infinite poll but
never lengthens an existing wait. When the console is available the test guest logs
`lictor: the card is lost (INJECTED by test-card-loss-after)`
immediately before closing the sole test writer once. In phase 2 the
ordinary diagnostic path suppresses the line. Waiting on the console
there could block the trusted broker behind its own episode. Use the
raster to detect the change during that phase. A log alone never
establishes that a frame changed.
Only the ordinary reader's poll and confirmed EOF can trigger loss.
An absent, malformed or repeated value leaves this off. A real
reader always wins. No runtime message or session command enables it.
This checks presentation separately from the handoff of the notice
writer and the independent stop pipe, which need a storage guest.

`THYLACINE_TEST_CARD_LOSS_AFTER=N` in `tools/run-vm.sh` puts the word
there for three scenarios. Each compares every pixel of the strip with
the baked picture (`tools/interactive/gfx_notice.py`), and each first
looks at the same screen without a loss. The first two want a session
image of the Instrument profile, the third the gate image.

* `ls-gfx-card-lost`, at 100 per cent: the loss in a running session. The
  strip at row 34, over a zoomed tile too, Lictor's at row 48, the
  session's again behind it, and at row 0 after a logout and in a session
  of the Legacy profile. The line of the loss and that of the strip come once.
* `ls-graphical-sak-card-lost`, at 200 per cent: the loss while a prompt
  has half of a key. Lictor's strip at row 96, not a byte of the picture
  under it another than before, the key taken whole and the imperium
  given, then the session's strip at row 68.
* `ls-gfx-console-card-lost`, at 100 per cent: the loss while the text
  console has the display to itself, which is then composed for the first
  time. The strip at row 0, and a command that changes the picture under
  it and not the strip.

That the compositor is told nothing during an episode cannot be seen in a
guest: the console is held and its picture is covered. Lictor's host tests
hold the news back in each phase. In every other scenario `lc_never`
(`tools/interactive/lib.exp`) refuses both sentences.

No guest has the whole chain. The Mac's machine has no card, and the
emulated Pi 4 has no display that Lictor drives. So the Warden handing its
reader to a Lictor that runs, at the start and at a restart, is held by
host tests alone until there is a picture on the board.

All three passed on the Mac on 29 December 2026, behind the cures of audit 60
(b26863f80, the third again at 8091b71da): no pixel of the session's or the
console's strips off, one and two of the trusted screen's by one level of a
colour. Session and shell stood within 50 s of Lictor's start, and the loss
comes 120 s behind it.

The third was run with two faulty compositors as well. One finds no memory for
a screen three times and then does: the strip comes, and its line stands behind
the third refusal. The other never asks again, as before audit 60: no strip, no
line, and the scenario is red for that.

## Private verification, 29 December 2026

Astra's first combined test revision was 80e52cf36. Leda's Mac run
found two Warden test failures. The double handled only a power button
when the fixture switch also bound the crash probe. A first Pi retry
then exposed a second mismatch. The simulated board has no button,
so a clean keeper exit uses the keyless restart policy. The harness
now exercises both argument lists, accounts for the fixture binding
and checks withdrawal across those restarts. Production Warden did
not change to accommodate either test. A source sweep also found a
stale injection for the read-only slot argument. All 97 injection
sites now occur once. Only the six new Warden faults were run here.

On the shared ARM64 Linux build host, all 57 Warden tests passed and
each of the six new faults failed its named test. The bare-metal
release checks passed for Warden, its examples and Lictor. All 215
Lictor host library tests passed. These include startup and restart
words, no read on data with hang-up, phase deferral, late subscriptions,
interruption recovery and raster comparisons at both scales. The
1280 by 720 fixture uses the real renderer and a made-up request.
No guest, hardware, real pipe timing or live trusted episode is proved
by those checks.

Self-review traced pipe identity and direction, explicit child handles,
pre-publication rollback, close before diagnostic, descriptor reuse,
seat phase and visibility acknowledgement. Two omissions outside
the harness mattered. Leda fixed the helper's post-pivot absolute
path in 057f59da8. The news client must exclude the positive bit
from both startup and error wakes. At that checkpoint the independent
audit, guest checks and physical checks were still open.

The follow-up with Leda's 9419dbc1c builds both graphical programs
together. The Lictor host library passed 216 tests with test-mode,
including the deadline, duplicate and malformed boot words, and
exclusion with an inherited reader. The first binary check after
adding the serial line detected a stale executable. The transferred
source timestamp preceded the last link. After comparing all source
hashes and refreshing that timestamp in the isolated build copy,
both binaries relinked. The boot token and scenario line were present
only in the test build. The host tests do not exercise a live episode.
The compositor has called `disks_are_gone` since 4474a6e10. The
warnings that are left concern the existing
outline-atomics setting, counters and build-dependent unused code.

### Warden and Lictor after audit 60

Leda reported six P3 findings on e2836e5d9 and none higher. This
follow-up covers F4 and F5c. With an exclusive episode open, the
8192-byte held log in `kernel/cons.c` can fill. A Warden already
waiting there may never reap cardfs during that prompt. Its copy
of the notice writer used to keep the warning back as well.

Self-review traced the readiness call, rollback, stdout close, first
diagnostic, lost waits and restarts. Only the notice writer moves.
The stop writer remains with the tracked child and a restart still
gets just the reader. The stronger host check failed on e2836e5d9
at the stdout close with 4 still open. On the fix, all 57 tests in
`tools/test-warden-card.py --mutants` passed and all 98 faults failed
their named test, including early withdrawal and retention.

`tools/test-lictor-card.py --mutants` passed four tests and caught all
eight planted faults. The first test build exposed a private wrapper
in the harness. Only that wrapper needed wider visibility. The test
runs the exclusive arm of `Seat::step`, its failure transition and
`Screen::paint` with scripted device results. It checks pending and
mid-upload stalls, a single successful retry, refusal at transfer or
flush, the original private mask and a superseding frame. Only the
superseding frame sends VISIBLE. Refusal sends FAIL for the current
generation. The test uses markers in place of real pixels.

On the Mac, all 216 Lictor library tests passed. An initial ARM64
check incorrectly selected the host-only preview, which needs std.
Checked separately, the host preview and bare-metal release checks
for Warden, its six examples and both Lictor configurations passed.
The prior screen scenarios used injected loss. No guest or physical
card was run for this change. The blocked-console case below still
needs an end-to-end run.

## Checks before activation

1. Trace the actual descriptor table at each spawn, including later
   restarts. Reject startup with a missing reader or writer. Check
   unrelated boots and failed setup for leaks. Inject an extra writer
   and an early cardfs close to show that the ordering checks fail.
2. While writing, change the answer, silence the owner, stall it, kill
   Warden, kill cardfs and withdraw the card, in separate runs. Stop in
   both orders and together. During startup hold each notice writer
   past the other process's death. In service block Warden on another
   child's log with the console held, then end cardfs during a prompt.
   Verify no early notice, no further slot issue after stop, real child
   termination, exactly one transition and no dependence on reporting.
   Include failed waits, PID reuse and shutdown with the server alive.
3. Repeat with the console blocked, helper absent after launch, a hung
   compositor, idle and restarted clients, and each seat phase. Check
   real pixels at both scales and the rotated 1280 × 720 layout. Confirm
   restoration and prompt legibility. Reject fake client payloads.
   A serial line or reader verdict alone proves no visible warning.
4. Follow the writable recovery test in section 12. On the next boot
   check a clean mount and all lines older than ten seconds. Repeat
   on a disposable card only after the guest checks. Record separately
   the time to detect loss, to stop the server and to display the warning.

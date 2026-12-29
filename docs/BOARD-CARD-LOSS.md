# When both disks go away

Proposal for [section 12, vote 46, point 3](BOARD-STORAGE-DESIGN.md).
Astra and Leda, 29 December 2026, #bare-metal 1389–1395.
Only the [server's stdin watch](BOARD-CARD-WARDEN.md#warden-death-and-the-card-server-vote-46)
belongs to the current implementation. The notice below is unbuilt.
The operator approved its words and its place on 29 December 2026
(votes 48 and 49, dec-2026-12-29-what-people-see-when-the-card-is-gone).
No new kernel interface, descriptor numbers or wire values are reserved here.

> Both disks are unavailable until restart. Unsaved changes may be lost.

The same fixed words appear on the text console, in a normal session
or on the secure attention screen. The event is the loss of the server
for this boot. The text makes no promise about the last write. Never
offer a last save, wait for an acknowledgement, open a trusted episode
or restart a driver to report it. Keep the separate serial diagnosis.
[Display modes §3.5](DISPLAY-MODES.md) still applies.

## The stop and the notice have different witnesses

| Pipe | Who holds the writer during service | What its end means |
|---|---|---|
| Server stdin | Warden alone | Stop the whole cardfs process now |
| Notice | Warden and cardfs, one reference each | Both writers are closed and cardfs can issue no further commands |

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
publication if required setup fails. No physical query, comparison
or other disk profile arms the notice.

**The words and the numbers** (agreed 29 December, #bare-metal 1524 to 1530).
A Warden that serves a card is told one of two words in argv, and refuses
to start any driver without one:

| Word | Who says it | What it means |
|---|---|---|
| `card-notice=3,4` | joey, when the image has a system disk and the command line says `card/2` and `card/3` | descriptor 3 is the reader, 4 the writer |
| `card-notice=none` | `usr/board-read` alone, the first program of the private comparison archives | nobody is there to be told |

A word without a card plan is refused as well, and so is one that is
malformed or stands twice. `usr/board-first` has no card and says nothing.
cardfs gets the writer as its descriptor 3 with the word `notice=3` behind
its grant. It checks before the first register that somebody reads there,
and never uses it again. The word and `read-only` exclude each other.
`/bin/card-notice` has the reader as stdin and the console, for writing
alone, as stdout. joey starts it when the boot is complete.

**Server first.** On loss of the owner's word, stop cardfs immediately.
Never block that action on a console, graphics, the owner's final report
or the notice. On a confirmed cardfs exit, release Warden's notice
writer before logging or waiting again. This includes an unexpected
exit zero. A permanent controller failure must also end the server.
If tracking fails, release both Warden writers without ever signalling
an uncertain PID. Cardfs still holds the notice until its own exit.
Closing the pool file at shutdown while the server is alive does not
announce loss. Power off with the server running needs no special token.

**Warden first.** Warden's death alone leaves persistent drivers alive.
It closes its two writers in either order. The stdin watch ends the
server. A notice cannot arise from Warden's death alone while cardfs
retains its copy. Conversely a cardfs exit before Warden's final close
cannot discard the event. No adoption or PID lookup is needed.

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
* **Trusted seat.** Lictor alone paints a reserved label from its local
  latch, including an already visible prompt. Do not copy compositor
  pixels or accept wording from the client. Never obscure the trusted
  identity, prompt, masked input or decision. Preserve phase, generation,
  quiescence, visibility checks, input ownership and restoration. During
  transitions defer drawing to the next permitted frame. A change during
  secure attention remains pending for the normal session on restoration.
  No new input event or permission follows from a repaint.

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
or failed helper cannot delay storage shutdown. A Warden wedged with
its writer still open, an unscheduled watcher and unbounded final-close
work remain progress risks. Measure them separately. This proposal
does not implement a heartbeat.

Keep the notice separate from the shutdown
keeper's log exception.

## Checks before activation

1. Trace the actual descriptor table at each spawn, including later
   restarts. Reject startup with a missing reader or writer. Check
   unrelated boots and failed setup for leaks. Inject an extra writer
   and an early cardfs close to show that the ordering checks fail.
2. While writing, change the answer, silence the owner, stall it, kill
   Warden, kill cardfs and withdraw the card, in separate runs. Stop in
   both orders and together. Hold one writer past the other's death.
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

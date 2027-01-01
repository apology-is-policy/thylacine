---
id: sub-substrate-interactive
type: sub
parent: moc-substrate
title: "LS-CI — the only harness that can type, and its fault taxonomy"
code:
  - tools/test-interactive.sh
  - tools/lib/ci-pool.sh
  - tools/test-ci-pool.sh
  - tools/interactive/readiness.exp
  - tools/interactive/readiness-qualification.exp
  - tools/interactive/service-readiness-failure.exp
  - tools/interactive/service-wire.exp
  - tools/interactive/service-capacity.exp
  - tools/interactive/ls-halcyon-clipboard-pty-capacity.exp
  - tools/interactive/lib.exp
  - tools/pool-edit.sh
  - tools/interactive/serial-bridge.py
  - tools/interactive/serial-listen.py
  - tools/interactive/test-serial-bridge.py
  - tools/interactive/ls-halcyon-session-instrument.exp
  - tools/interactive/ls-halcyon-session-boosty.exp
  - tools/interactive/ls-halcyon-clipboard.exp
  - tools/interactive/ls-halcyon-clipboard-async.exp
  - tools/interactive/ls-nora-stopped-copy.exp
  - tools/interactive/ls-ut-paste.exp
  - tools/interactive/ls-halcyon-paste-flow.exp
  - tools/interactive/ls-halcyon-transcript.exp
  - tools/interactive/ls-halcyon-seen.exp
  - tools/interactive/ls-halcyon-field.exp
  - tools/interactive/ls-halcyon-both-ways.exp
  - tools/interactive/ls-gfx-direct-pointer.exp
  - tools/interactive/ls-gfx-held-input.exp
  - tools/interactive/gfx_differ.py
  - tools/interactive/ls-halcyon-clipboard-restart.exp
  - tools/interactive/ls-halcyon-clipboard-uploads.exp
  - tools/interactive/ls-halcyon-session-media.exp
  - tools/interactive/ls-halcyon-session-short.exp
  - tools/interactive/ls-halcyon-session-dosbox.exp
  - tools/interactive/ls-halcyon-session-route.exp
  - tools/interactive/pci-net-load.exp
  - tools/interactive/ls-clock-still.exp
  - tools/qmp-pause.py
  - tools/interactive/pci-net-load-peer.py
  - tools/interactive/gfx_media.py
  - tools/interactive/gfx_shift.py
  - tools/interactive/haul-npxf.exp
  - tools/interactive/haul-links.exp
  - tools/interactive/ls-gfx-dosbox-conf.exp
  - tools/interactive/ls-gfx-dosbox-duke3d.exp
  - tools/interactive/ls-gfx-dosbox-dynarec.exp
  - tools/interactive/ls-gfx-dosbox-input.exp
  - tools/interactive/ls-gfx-dosbox-tombraider.exp
  - tools/interactive/ls-gfx-dosbox.exp
  - tools/interactive/ls-gfx-gallery.exp
  - tools/interactive/ls-gfx-glquake.exp
  - tools/interactive/ls-gfx-inline-view.exp
  - tools/interactive/ls-gfx-jpeg.exp
  - tools/interactive/ls-gfx-play.exp
  - tools/interactive/ls-gfx-quake.exp
  - tools/interactive/ls-gfx-session-image.exp
  - tools/interactive/ls-gfx-throttle.exp
  - tools/interactive/ls-gfx-windows.exp
  - tools/interactive/manual.exp
  - tools/interactive/ls-gfx-gl.exp
  - tools/interactive/ls-gfx-panes.exp
  - tools/interactive/ls-gfx-session.exp
  - tools/interactive/ls-halcyon-instrument.exp
  - tools/interactive/ls-halcyon.exp
  - tools/interactive/pty-susp-pouch.exp
  - tools/interactive/pty-susp-wait.exp
  - tools/qmp-send-key.sh
audit: none
guarded-by: []
validated-by: [prose, gate-interactive]
locks: []
abis: []
design: ["docs/LIFE-SUPPORT.md"]
created: 2026-08-01
updated: 2027-01-01
---
## Purpose

Boot Thylacine, drive a **real PTY** into `-serial mon:stdio`, log in, and
assert the rendered output. CI feeds QEMU a piped stdin, which hits EOF and
closes the chardev — so no keystroke is ever delivered, and two interactive
regressions shipped silently through a fully green suite: LS-1 (the UART was
never master-enabled for RX) and LS-2 (external command stdout/stderr were
dropped). This is the only harness that can catch that class.

## Native service backpressure fixture

`service-wire` requires the CI Imperium clearance and key, checks the eligibility
list before SAK, and explicitly enables serial recovery for that test VM. Lean
production login provisioning alone is insufficient. The native probe posts
its own temporary byte service only after POST_SERVICE is conferred, uses real
SrvConn rings, stalls one reply reader, verifies another peer progresses and
checks resumed replies byte-for-byte. It does not exercise the graphical UI.

The service probe also posts a real 9P server that withholds an ordered WRITE
reply until the production 30-second deadline retires its ring. An original
Rwrite sent before Rflush is isolated from a fresh ring on the retained client
session. This tests joined local callback retirement, not remote rollback.
The scenario permits 75 seconds for this probe including its existing checks.

`ls-halcyon-clipboard` requires the explicit interaction qualification option;
it skips without it. With a matching image it verifies 20,000 bytes across two
processes, enters physical Ctrl+Alt+F10 with a retained read snapshot, requires
the old application connection to fail afterward, then rebinds and checks that
the session value survived. It captures the trusted scene and restored workspace.
Its job leg (`--clipboard jobs`) keeps the focus in one terminal and moves only the job: a
second process of the job in front is refused with the first one's numbers, the job itself
once Ctrl-Z and `bg` have put it behind the shell, and one that left the terminal's session;
`fg` and nothing else gets it a new registration, and the old one stays over.
This is not the pending/partial-output SAK or multi-session capacity witness.

`ls-halcyon-clipboard-async` is the same workflow over a private ring, and it needs the
private-async kernel as well: its header has the bake and the boot. One boot runs the
probe once per submission of the client's run, held before the submission and after it,
with physical Ctrl+Alt+F10 at each. See [[sub-interaction-native]] for what a run checks.
It skips without the image. It ran green on 2026-12-29, in 634 s.

`ls-ut-paste` needs the same bake and posting. Its probe hosts a real ut on a pts against
[[sub-loom-fixture]]: the key puts text in the line and nothing runs until Enter, a line too
long or with a tab refuses aloud, and with the server stopped at the paste, typing runs and
Enter or Ctrl-C ends the fetch at once.

`ls-halcyon-paste-flow` needs the qualification session bake with the private ring, and
no posting. It types into a real Nora and a real ut in the session's tiles, and the
probe's `--paste-flow` verbs read the result over a blocking connection and from the
files. Nora's alt-screen line, its `nora: clipboard` lines and its exit line are the
syncs: the mode chip does not follow an application yet.

`ls-halcyon-transcript` boots the same bake. It reads, selects, searches and copies
`seq`'s output with the keyboard and the mouse, so the row a selection names says what
the copied text must be, and the probe's `same` verb compares that with the clipboard
over a connection of its own. QMP types ASCII only, so the probe's `say` verb prints the
rest: it writes its text into the tile a byte a write, any byte given as `%x` and two hex
digits. One leg prints a letter with a combining accent and a Korean syllable in three
parts, and wants them found and copied as two characters. A search is live and says a row
for each key of its text, so `look_for` awaits one answer a key, and `row_of` goes on to the
newest match (`G`, the search, `N`), for legs print the same numbers again. It ran green on
2026-12-25.

`ls-halcyon-seen` boots that bake too and reads pictures, with the guest's cursor in them:
the cursor is on a plane of its own that no framebuffer has, so `vnc_capture.py` fetches it
beside the framebuffer and puts it where the scenario says, and the guest is asked for the
place itself before the pointer moves on. No colour is written down in it: the chip's is read
off the bar for each of the five modes, and the tile must have NOR's on one character, VIS's
on what was gone over, and neither while the shell has the keys. `gfx_differ.py` counts the
pixels of a box in which two pictures differ, and one undo in Nora must leave none.

`ls-halcyon-field` boots that bake too. The probe's `--field` is a field of one line in a
window of its own, over the adapter a program uses: the stand-in for a browser's address
field. The probe's `put` verb gives the clipboard rows, a line with its end, a tab and a line
that is a character too long; each is refused, and the reason is looked for on the screen as
ink that was not there before. The field prints its mode, its caret and how often Enter was
pressed on it, never what it holds: a copy out of it says that, and shows with the next paste
that the refusals changed nothing. A line then goes from the shell's text into the field, over
a selection, and back into `ut`'s line.

`ls-halcyon-both-ways` boots that bake too and goes through the first workflow of
HALCYON-INTERACTION section 12. Its text is sixty `i`, an `x` and sixteen `m` a row, and
`grep` marks the `x`, so the block is laid as a document, in proportional type: a drag of a
hundred pixels takes about 27 of the one letter and 8 of the other, where a grid would give
as many of both. The selection has to be painted between the two places of the pointer and
not beside them. The characters go to Nora, where one undo takes every pixel back, and
Nora's own copy, with a letter more, goes into `ut`'s line. The rows of `seq` that
`ls-halcyon-transcript` and `ls-halcyon-seen` select are laid on a grid.

`ls-gfx-direct-pointer` boots the gate image, where no status bar keeps the display from one
surface. It wants the pointer over the console alone, then zooms the battery's `--cursor-demo`
until the display is that program's own, and takes each of the five shapes from the cursor's
plane while the scanned picture stays one colour in every pixel. A `scanout composed` line
before the program ends is a failure, so no leg can pass over a composed screen.

`ls-gfx-held-input` boots the gate image and holds Enter over a program that does not read,
until the console refuses input and aurora has to hold it. F10 has to raise the settings panel
and Escape to drop it all the same. A Ctrl-C from the serial line then ends the program, and a
command typed on the graphical keyboard runs behind every key that was held; `/ctl/cons` has
to have counted refusals, or the ring never filled and the panel leg proved nothing.

`ls-halcyon-clipboard-restart` boots that bake too, with the compositor's lever of
`ls-halcyon-session-restart` armed. It copies a line, lets the compositor die, and wants the
line from a process started after that and in the prompt of the shell from before; a second
copy has to be the next value of the clipboard and not the first of a new count.

`ls-halcyon-clipboard-uploads` needs the qualification service and an ordinary kernel. Two
tiles run View without end, one image after another, so both of the service's places for
uploads are in use; in a third tile ten texts are put on the clipboard and read back, and the
tile's history of more than 100,000 bytes is copied. Halcyon says the 1st, 2nd, 4th, 8th..
image of the session and no other (`paneroute.rs`, `Quiet`), so each tile's loop says a line
of its own behind every View, one for a picture that the service took and another for any
other end. `until` counts the first and fails at the second while it waits, so the run says
how much went on beside the clipboard. Halcyon says the first image that a tile has no room
for, and every wait of the scenario fails at that line. Beside the uploads it also moves the
pointer onto a divider and off it, drags over text, and goes back to typing, ten times each:
the compositor or the session says a line for each, the longest time goes into an `LS-CI
RECORD:` line, and one of a second is a failure. The time counts from the start of the tool
that sends the last step.

A bounded wait with a braced block goes through `lc_within`. `expect -timeout N {arms}`
reads the block as one pattern and arms nothing, so it waits out its time and returns,
whatever arrived. `tools/check-expect-forms.py` refuses that form on every build.
It refuses an `-ex` text with a character beyond ASCII too: expect 5.45 takes more
off its buffer than such a text has, or dies of SIGBUS without a word. The library's
waits (`lc_expect`, `lc_run_expect_hardfail`) say so when they are given one, and
`lc_expect_re` with the text escaped is the form that works.

An unbound chord does nothing and says nothing, so a scenario that presses one blames the
system for what cannot come. `tools/check-scenario-chords.py` reads the bound chords from
[[sub-tapestryd]]'s default table on every build and refuses any other in a scenario, but for
those a scenario's own config binds. It does not read a chord with a variable in it.

`ls-nora-stopped-copy` needs the private-async kernel on the CI image and posts through
`imperium post`. Its probe hosts a real Nora on a pts of its own against
[[sub-loom-fixture]], since ut cannot give a child an environment and the session's service
cannot be stopped. The same keys run first against the service that answers. Then the server
stops mid-copy, and typed text must reach the file before the client's deadline ends the
session. The client must then give up and say so, typing must go on, and Nora must leave with
a second copy held. It skips without the image.

## Full native service capacity witness

`service-capacity` uses the existing CI POST_SERVICE fixture to post the actual
native pane adapter. Two promoted media clients stay connected while a separate
child attempts a third kernel 9P attach. It must fail within 1.5 seconds without
closing either admitted peer; afterward their limit reads must still work and a
freed slot must admit a replacement. Three waves check reclamation. Before the
listener repair the child remained blocked. This is the default two-media-slot
witness, not a substitute for the full graphical controller/session workload.

## Existing PTY-envelope clipboard witness

`ls-halcyon-clipboard-pty-capacity` requires the nondefault interaction build.
It retains fourteen real foreground controller processes in half-width tabs,
beside two other shells, filling the existing sixteen-PTY envelope. Physical
Ctrl+Alt+F10 runs a no-pending-request trusted episode. Each controller is then
focused and must observe its old connection closed before reconnecting through
fresh Hello/Bind/Get/Cancel/Unbind. No synthetic peer identity is supplied.
This witness does not replace the failed larger/full-size pressure run or
qualify a thirty-two-controller/multiple-session allocation guarantee.

## Contract

- `tools/test-interactive.sh [scenario...]` runs every `tools/interactive/*.exp`
  (or the named ones). Exit 0 iff no scenario failed.
- **Optional gate**: SKIPs (exit 0) when `expect` is absent.
- Default `THYLACINE_ACCEL=tcg` — the portable compat run, and a *different
  CPU* from `test.sh`'s HVF `-cpu host`. **Since G-3 it is only a default**:
  14 graphics scenarios override it to `hvf` in the `.exp` itself, and the
  timings table reports what actually **booted** rather than what this
  variable said.
- `LS_CI_JOBS` scenarios run at once (**3** by default — but see the
  caveats, the file says otherwise twice).
- Per-scenario bounded retry (`LS_CI_ATTEMPTS`, default 3); a scenario fails
  only if ALL attempts fail. A deterministic break fails every attempt; a race
  fails some, so a pass after a failed attempt keeps rc 0 but prints
  `LS-CI: UNEXPLAINED` and the scenario's name after the verdict, on both exits.
  Each failed attempt's evidence stays in `ls-ci-<name>.attempt<N>.{log,steps}`.
- An attempt whose scenario passed fails all the same when the console says that a program's buffer was lost
  (`devices: NAME leaves N KiB behind`, [[sub-substrate-gates]]).
- `ls-gfx-windows` opens and closes a small window and ten of the whole display, 117 MiB in turn, and compares `/ctl/memory` before and after: what is
  free has come back, and `given` has not grown. A first form wanted no such line at all, and was red on a good kernel: the kernel's own tests leave some pages behind on
  purpose. The small one matters, for a large one is in several pieces and has no one address that `SYS_DMA_MAP` could tell.
- A needle reads one console write. The kernel keeps one write whole against other
  writers and promises nothing between two, so a needle across two can miss when
  another process's line lands inside. `tools/check-console-lines.py`, run by
  `build.sh`, fails on one. It reads a needle given literally, through a proc that
  passes an argument on to expect, or through a variable set to a literal, and its
  last line counts the ones it cannot read. It does not see a line whose text is all
  variable with its newline written separately, nor a writer helper it does not name.
  It also refuses each `fmt::Write` whose `write_str` is a `t_putstr`, wherever that
  stands: such a one writes every line in the pieces of its format string.
- `sak_glass.py` takes the trusted screen's ground colour from Lictor's `render.rs`, by
  the text of `BG`'s declaration. `build.sh` runs it without a capture, so a declaration
  it cannot find fails the build and not the four scenarios that read the glass.
- Scenario exit 77 = SKIP (a missing optional host artifact).

## Mechanism

**`expect` must run under `script(1)`.** macOS expect 5.45 corrupts its own
std channels inside `spawn` when its stdout is not a tty — either a `>file`
redirect or a pipe. It aborts with `Tcl_RegisterChannel: duplicate channel
names` (SIGABRT) or breaks `puts` with `bad file number`. `script -q
<transcript> expect -f <scen>` gives it a controlling PTY, captures the
session, and propagates the exit code.

**`global spawn_id` in any proc that spawns.** `spawn` writes `spawn_id` in
the *current* scope; without the declaration in `lc_boot` the spawn is
proc-local and every later proc reports a spurious immediate EOF.

**Two programs' lines have no order.** A wait drops all that came before the line it
matches, so a second wait for a line that was said first waits out its time. One
alternation takes both, as `lc_console_login` does for the console renderer's start and
the login prompt: with the boot probes in the image the console is up first, without
them the prompt is there first.

**Match what a command computes, never what is typed.** `ut` draws a typed line before it
runs it: the first word in its colour, and the rest as plain contiguous bytes. A wait for a
text that the line holds is over before its command has done anything. Scenarios wait for a
token that the line cannot hold: a `tr a-z A-Z` upper-cased one, a `$status`, the `cat:` that
only stderr says. Until 2026-12-31 this place and `lib.exp` said that the typed line never
stands on the wire in one piece. It did whenever the Enter came in a read of its own, and 26
waits rested on that: one for the write that was typed two lines before, one for a bare `0`,
which the prompt's own escape sequences hold, and the one that says a job dies with the scope
that is given back (`ls-imperium`), which was over before `ps` had begun. `lc_run_expect` and
its kin refuse such a text (`lc_computed`), and `tools/check-expect-forms.py` finds it for every
other wait: it keeps the lines typed since the last one and compares a variable by its name.
A line typed with `send` or `lc_raw_send` counts when it ends in the return key.

`ut` joins words only with `^`, so `echo made-$status` prints `made- 0`, and a wait for
`made-0` can never be met.

**An exact text is one line of the console.** The services write to it too, a line at a time,
and one of theirs may come between two lines of a command: `ls-3b` was red over `lictor`'s
word that its fence sequence had been rewound. The checker refuses an exact text with a line's
end inside. The command writes its lines as one (`| tr '\n' ' '`, `echo a $(...) $(...)`), and
a pattern over a whole table lets a service's line stand between two rows (`ps-many`).

**The serial console rides the socket on every host.** Until 2026-10-29 only
macOS did; Linux spawned QEMU on expect's pty, the serial's only buffer, which
expect drains only inside an `expect`. While a scenario typed long lines (the
editor's redraw output grows with the square of the line) the pty filled,
PL011's blocking write napped under QEMU's big lock, and every device froze
with the console -- the #125 mechanism below, which nothing confines to one
host. Measured on thyla-pi under KVM: pty legs left QMP unanswered for 5.9 s
and 5.5 s, the main thread in a futex while a vCPU napped outside KVM_RUN, and
the frozen virtio-gpu made lictor latch a healthy engine dead; the same leg
over the socket peaked at 31 ms, the bridge reporting no stall.
`LS_CI_TRANSPORT=pty` keeps the direct spawn for A/B work only.

**The relay is `serial-bridge.py`, never `nc`, and it spools.** Two distinct
bugs wore one symptom here:

1. BSD `nc -U` dies of SIGPIPE under a full boot burst — measured 5 of 10
   boots lost, VM alive each time, `bridge exit=141`.
2. expect's default `match_max` is **2000 bytes** against a ~110 KB boot,
   forcing ~55 discard-and-rescan cycles; under that churn expect closes its
   read end mid-stream and the relay dies as a *consequence*. Swapping the
   relay alone left this at 2/10; `match_max 200000` took it to 0/10.

The relay must also never back-press the guest (#78). The original wrote
stdout *blocking*, on the theory that a full pipe back-pressures the socket
read and drops nothing. That reasoning was exactly inverted: a blocked
stdout write stops the relay draining QEMU's serial socket → QEMU's send
buffer fills → the guest UART TX ring fills → the guest **drops** the
remainder of its console write on the kernel's #75 TX deadline, silently
losing whatever token expect was waiting for. It now drains aggressively
into an in-process spool and writes out non-blocking. Proven by a host-only
differential with no QEMU: against a paused reader the blocking relay stalls
at ~80 KB, the spool relay accepts a full 4 MB burst.

**But non-blocking only protects while the relay is running — and a relay that
stops draining SUSPENDS the guest** (#125). This narrows the claim above: the
spool cannot drain a socket while it is off-CPU, and the socket itself holds
only **8192 bytes** on macOS against ~117–198 KiB of console output per boot,
so roughly 4% of one boot is the entire slack. Past that QEMU's serial write
blocks and **QEMU stops executing the guest at all** — measured by SIGSTOPping
the relay and sampling host CPU from outside QMP (QMP is served by the same
stalled QEMU, so it cannot be the instrument): 100% → **2.4%** within ~2 s,
held for the whole freeze, then 167% catching up.

The consequence is epistemic and belongs beside the #72 retraction: **a guest
that stopped making progress in an LS-CI log is not evidence of a guest defect
until the consumer has been exonerated.** From inside, a suspended guest and a
hung guest are indistinguishable. Read the relay's `stalls=` record first.

**And the obvious fix is vacuous, which is the durable lesson.** Capacity is
governed by the *writer's* send buffer, and the relay is the *reader* — setting
a receive buffer on the relay measurably changes nothing (8192 either way;
measured by writing until the writer blocks). What works is owning the
**listener**, because an accepted connection inherits its options: a small
wrapper creates the socket, sets the option before listening, and `exec`s
through to the VM, which takes it as an inherited descriptor. 8192 B → 8 MiB
(macOS clamps there; asking for 64 MiB still yields 8). It wraps the canonical
launcher rather than editing it, so the launcher stays byte-identical for the
other two gates and for manual boots. A/B through a real boot with nobody
reading for 60 s: **44221 B and no login** — byte-identical to its own 12 s
figure, so a hard stop rather than slowness — against **128183 B and login
reached**. The regression measures capacity directly, in about two seconds,
with no VM.

**That differential runs as a preflight, before anything boots.** The
relay's two load-bearing properties are provable without a VM, and left
unrun they rot — "the exit-record check exists precisely because
`stdout-broken` was read as a diagnosis for three sessions of #78." It
hard-fails; a broken relay would otherwise surface as a mysterious guest
failure in every scenario.

**A measurement that died is no reading, never 0 bytes.** The capacity arm's
writer reports its count on stdout; the arm takes a count only from a writer
that exited 0 and printed an integer. Anything else prints `[4] sndbuf N: NO
READING -- the measurement exited rc=..., stdout ..., stderr '<its last line>'`,
the leg reads `no reading`, and the verdict is `console capacity NOT MEASURED
(the reason is above)` -- still a failure on macOS, where the arm is the check.
Reading the empty output of a writer that crashed as `0 bytes absorbed` blamed
the buffer for the crash: that is how a fleet preflight (2026-12-09) reported
`IS BROKEN` with nothing to say why. A writer dying after accept with
`OSError: [Errno 55] No buffer space available` now names itself.

**The listener's path appears only once it listens.** Waiters poll for the
path and connect the moment it exists — `lib.exp` before it starts the relay,
the preflight's capacity arm — so a listener bound at the path and listened a
moment later left a window in which that connect was refused, and the relay
reports a refused connect as `connect-refused`, the signature of a qemu that
died at startup. One preflight died of it (2026-11-17: `ConnectionRefusedError`
in the capacity arm's 8 KiB leg). The wrapper now binds under a private name,
listens, and only then renames onto the path; the rename keeps the socket, so a
connect by the published path reaches the listener. The preflight's fifth arm
holds bind and listen 0.5 s apart and demands that a connect at first sight
succeed, and that first sight come after the hold: the old order is refused
every time (shown both ways when the arm landed).

**Evidence before the kill, and the `ps` state is the discriminator.**
`lc_fail` records `vm-at-fail: pid N stat=<S>` *before* killing anything.
The state splits "qemu exited" (`Z*` — Tcl lazy-reaps, so a dead child
lingers as a zombie and `kill -0` would **lie**) from "the relay died under
a LIVE VM" (`R`/`S`/`U`). Without it both surface at the expect layer as one
indistinguishable EOF — which is how the bridge-death class hid behind a
"qemu exited before login prompt" message for so long. The bridge's own exit
record lands beside it as `bridge-at-fail`, and its `reason=` field
separates `stdout-broken` (reader closed) from `socket-eof` (guest gone) —
"the difference between chasing the relay and chasing expect."

**The failure-time state probe asks the guest for its own account — the
burned-retry decider.** A scenario may set a probe script that `lc_fail` runs,
ONCE and non-recursively (`lc_fail_probe_run` clears itself before invoking, so it
cannot re-enter through its own failures), at the moment its assertion missed and
WHILE the VM is still alive. It is not a retry and not a tolerance: it changes
nothing on the passing path. It exists because a burned retry is otherwise
undecidable — pty-4 burned one (2026-08-16) at "^Z stops the foreground sleep",
where the echo stopped at `sleep ` and `Stopped` never came with the guest ALIVE,
and only the guest's own state at that instant separates a real regression from a
timing miss. Same discipline as `vm-at-fail`, one layer in: `vm-at-fail` records
THAT the guest was alive; the probe asks it WHY.

**Five outcomes, and four of them are not the guest.**

| Outcome | Counts as | Meaning |
|---|---|---|
| guest FAIL | red | all attempts failed, no harness fingerprint — a real regression |
| INFRA-FAIL | red | the VM never started; QEMU's own words recorded under `INFRA:` |
| HARNESS-FAIL | red | every attempt cut by the relay losing its reader while the VM was ALIVE (#60) |
| IMAGE-FAIL | red | this image cannot run the scenario: `lc_refuse` (lc_require_image) or lc_login's session arm wrote `IMAGE:`; never retried |
| SKIP (77) | not a result | the scenario declined; retrying cannot change it |

An `IMAGE:` marker stops the retries at the attempt that wrote it: the same
image refuses the scenario every time, so a retry would only burn a boot and
three would be summed as a guest regression (OPEN-BUGS 2026-10-29T02:58Z).
INFRA, HARNESS and IMAGE still make the gate **RED**: "the scenario's remaining
legs never ran, so coverage was LOST. It is only attributed honestly."
Requiring EVERY attempt to carry the fingerprint is what keeps HARNESS from
failing open — one timeout, EXTINCTION, or genuine qemu exit among the
attempts drops it back to the real-regression branch.

**A retry is a tolerance, never a diagnosis (#72).** This block once
justified itself by asserting that an unexpected qemu exit before a terminal
verdict "is a host-timing artifact — TCG-under-oversubscription, never a
kernel fault." That was wrong and never measured. Ground truth, N=10
instrumented: 5 of 10 boots lost, and in **all five** the VM was still alive
while the relay had died of SIGPIPE. It was never a qemu exit at all. The
retry survives as belt-and-braces only.

**Failed-attempt evidence survives the retry.** The per-attempt truncation
used to destroy the very transcript a retry was retrying over, so a
"flake" claim could never be checked against its own evidence — the
no-host-load discipline needs the artifact to look at. Each failed attempt
is archived as `ls-ci-<name>.attempt<N>.{log,steps}`, cleared per SCENARIO,
not per attempt.

**Fixtures are restored per ATTEMPT (#85).** Every scenario boots against
the same `pool.img` and mutates it, and nothing reset it — measured
contamination at the time: **73,911,951 bytes**. It failed in both
directions: a failed `ls-gfx-mode` left `mode 1600 900` in the config and
every later boot inherited a 1600×900 display (false RED, blamed on a merge
for a day); and a `config.cfg` written by some earlier run satisfied
`ls-gfx-play`'s assertion trivially, so that leg kept passing for five days
after the path it asserted stopped being written (false GREEN — strictly
worse). The scope is the ATTEMPT because a failed attempt's mutations must
not poison its own retry; scenarios that deliberately persist state across
boots do so INSIDE one attempt and are untouched by construction. The
restore is strictly AFTER the reap and settle — "overwriting an image out
from under a live VM is how you manufacture the corruption this gate exists
to detect."

**The restores fail CLOSED, with one deliberate exception.** A restore that
fails part-way leaves a truncated fixture, and booting on it would surface
as guest corruption — the fail-open shape where the harness's own fault gets
read as a Thylacine defect. So a failed copy is FATAL. A *missing python3*
is different and degrades silently to the shared fixture: that is "merely
the old behaviour, not an unknown one."

**Reaping is scoped to this tree's build dir.** `pkill -9 -f
"qemu-system-aarch64.*$BUILD_DIR/"`. The old pattern
(`qemu-system-aarch64.*thylacine`) matched every thylacine worktree, so two
sessions gating concurrently shot each other's live VMs — "qemu GONE, guest
healthy" mid-scenario failures on both sides (#59). The intra-tree half of
that same bug is closed by refusal rather than by narrowing; see
Concurrency.

**Accel is not a speed knob, and G-3's anchor set is the best structure in
the file.** `run-vm.sh` derives the CPU model *and* the GIC version from
it: hvf gives `-cpu host` + GICv2, tcg gives `-cpu max` + GICv3 (by default;
`THYLACINE_GIC=3` runs under HVF since 2026-11-10, when the `isv` data-abort
assert turned out to be the kernel's own post-indexed store to a distributor
register, [[sub-kernel-gic]]). So every scenario moved to HVF stops covering GICv3 and
`-cpu max`, and #166 is the standing proof that a scenario can go **inert
under HVF while still reporting PASS** — the worst outcome available, a
green test that quietly stopped testing.

Seven scenarios therefore stay on TCG, and the list is **mechanical rather
than "whatever nobody got round to flipping"** — each has a recorded reason
and several are the *only* remaining coverage of an open bug: two whose
trigger IS TCG's serialized vCPU, one pinning tcg for a deterministic
split, one whose subject takes seconds only on a slow machine, the tickless-idle guard (whose
HVF side is covered by a separate gate), a TCG-only watchpoint livelock
whose regression would otherwise be retired, and a bug that reproduces only
under TCG gate load. Together they keep GICv3 and `-cpu max` live in every
run.

**And it is enforced, not documented**: an hvf directive inside an anchor's
`.exp` is *refused* with a message naming the coverage it would drop,
never silently honoured. The comment states the principle exactly — "a
coverage rule that depends on nobody editing the wrong file is not a rule."
Read the caveats for where that principle is not applied.

**Timings are recorded per scenario and per attempt (G-1).** A TSV plus a
sorted on-screen summary, and the accel column is read out of the boot
artifact rather than taken from the harness's own environment — because 14
scenarios override it, and a timings table whose accel column is wrong is
*worse* than one with no accel column, since it invites the tcg-vs-hvf
comparison it exists to prevent. The instrument came first on purpose: G-2
needed a per-scenario cost to pack slots and a before/after to prove it
gained anything, and G-3 allocates a scarce riskier resource **by** cost.

## Data structures

Per scenario: a `.log` transcript (full PTY session) and a `.steps` file
(the flush-immune live view, where `lc_step` writes the `INFRA:`,
`vm-at-fail:` and `bridge-at-fail:` markers the wrapper keys on).

## Concurrency

~~One VM at a time within a run.~~ **Three, by default, since G-2/G-3** —
the gate now runs `LS_CI_JOBS` scenarios at once, and every shared thing it
touched became per-slot to allow it: the pool fixture, the QMP socket, the
reaper. Measured on the full set: 4908 s serial → 2925 s wall.

**The SECOND QMP monitor was a per-slot miss that read as a flake (#230).** The
console screendump gate (G-4) needs a second monitor, and #230 gave `run-vm.sh`
one at a fixed `build/qmp-gate.sock` — arriving AFTER the per-slot conversion, so
at `JOBS=3` the first batch's three VMs raced on it (`run-vm.sh`'s `rm -f`-then-bind
interleaved; the loser died at t=0 with "Failed to bind socket ... File exists").
Three attempt-1 INFRA failures in one 37-scenario run, each retried green — the
deterministic-collision-read-as-flake this section exists to prevent. It is now
per-slot (`THYLACINE_QMP_SOCK2 = <slot>/qmp-gate.sock`, the same variable
`test.sh`'s gate reads) and cleaned by `slot_release`. See [[sub-substrate-gates]]
for the monitor's own side of #230.

**Concurrency here is RAM-bound, not core-bound.** Each VM takes
`THYLACINE_MEM_MIB`, so ~3 is the honest ceiling on an 8 GB host regardless
of its 8 cores. Overcommitting swaps, and a swapping host "makes every
timeout in the suite marginal — which would then get read as guest
flakiness."

**Budgets scale with the job count, and the reasoning is the fail-open
one.** Under contention the same *healthy* guest is legitimately slower —
each VM gets 4 vCPUs, so N VMs oversubscribe the host and TCG is CPU-bound.
Measured: three scenarios that take ~190 s serially take ~400 s each,
blowing a fixed 300 s budget while their logs show the guest still counting
up the boot ladder — a harness fault reported as a guest regression. The
boot timeout exists to catch a **wedge**, not to enforce an SLA, so erring
generous is the safe direction: an over-large budget only delays declaring
a wedged guest dead, while an undersized one reports failures that do not
exist. An explicitly pinned budget always wins; the scaling touches only
the default, and whether the caller pinned it is recorded *before* the
defaults make that unknowable.

**Two reapers, and the second exists because `bash` surprised someone.**
The tree-wide reaper is correct serially and catastrophic in parallel — a
scenario finishing its first boot would shoot down every neighbour. So each
forked scenario re-traps to its own slot before doing anything, and the
reason is **measured, not assumed**: bash resets *signal* traps in a
subshell but the `EXIT` trap still fires when that subshell exits, so a
forked scenario inherits the tree-wide reaper and runs it on the way out.
That is #59's cross-tree shootout reproduced *inside* one tree, presenting
as "qemu GONE, guest healthy" — indistinguishable from a guest fault, and
exactly the shape this project keeps mistaking for load.

**A script ends its own VM, however it ends.** The serial is a socket, so the VM
is a background process that no pty hangs up. `lc_boot` therefore puts
`lc_vm_kill` on the script's exit handler, in front of the handler a scenario
has set itself (expect keeps one; a scenario that sets its own AFTER `lc_boot`
replaces both and has to call `lc_quit`). The reapers above are the wrapper's.
`tools/warp-host.sh` runs its scripts without the wrapper, and until this rule a
script that ended on `lc_pass` left a 2 GiB VM on the GL host for the next leg
to meet.

**In-tree concurrency with any other VM is refused up front (#217, refined by
#224).** The `EXIT` trap is still tree-wide, so a VM this script never started —
an SMP gate, a `test.sh` boot, a manual run — would die uncatchably on the way
out, its log simply stopping: the misread-as-flake shape again. #224 is the same
finding read from the reaper's side — the tree-wide reaper SIGKILLs boots it does
not own — and the answer is the same: a named refusal beats a silent
mutual-corruption race. Refusal
beats narrowing, because in-tree concurrency is unsafe for a second reason
anyway (both gates restore the same `pool.img`, and a restore under a live
VM manufactures exactly the corruption the gates exist to detect), so a
named operator error beats a silent mutual-corruption race.

**The check must precede the trap install**, and that ordering is a scar:
install-then-refuse fires the reaper on the refusal's own exit, killing the
VM it just declined to disturb.

## Invariants enforced

None of §28. It is the *only* evidence for the interactive half of I-27's
trusted path (no registry note yet; the console surface is unswept) and the
LS-5/LS-8 console behavior — properties no in-kernel test can reach, because
the in-kernel harness cannot type either.

## Error paths

Every non-pass prints the steps file, a transcript tail, and the path to
every attempt's preserved evidence. The summary line breaks the count into
guest / INFRA / HARNESS / IMAGE and states plainly that only the guest failures say
anything about Thylacine.

A shell gate booted on a Halcyon-session image fails at login and names the
image (2026-10-29). The bare `tools/build.sh` default is such an image
(HALCYON_SESSION=y bakes `/lib/halcyon/session` into the pool). `lc_login`
matches login's own `login: session compositor (halcyond) spawned` line beside
the shell banner and fails naming `--config ci`. Before, the gate waited out
the boot budget as "shell never came up after auth". The wrapper still counts
this as a guest failure and retries it (OPEN-BUGS 2026-10-29T02:58Z).
`lc_require_image {needs}` refuses an image before the boot, reading
`build/pool-contents`. The need `shell` refuses a pool whose payloads list
`SESSION`. A payload label (`CLADE`, `QUAKE`) refuses a pool that does not list
it. An absent record, or one with no `payloads=` line, refuses outright. It
prints `LS-CI FAIL: image refused: ...` and exits 1 without lc_fail's VM
evidence, because no VM exists yet. Only the Warp scenarios call it so far.

`tools/pool-edit.sh <pool.img> "<command>" ...` serves the image of a machine that is off with the
build's own host file server and runs `stratum-fs` commands on it, as the system principal.
`ls-corvus-kept` uses it to damage a disk between starts and to compare what corvus left there. A
scenario takes the image from `THYLACINE_POOL_IMG`, its slot's own copy, never the baked one. It cuts
the power with QEMU's own quit key and waits for the end of the file: `lc_vm_kill` ends only a machine
behind the serial bridge, and a second machine must not start on a disk the first still has. What a
guest's shell writes is on the disk about 6 seconds later, and before that only when something syncs,
so it saves a file with `mv` between two file servers before the cut. A scenario that cuts the power to
see that a program has synced switches the clock off (`lc_saves_when_asked`, which sets
`THYLACINE_COMMIT_INTERVAL` to 0 for `run-vm.sh`; a value from outside stands): `ls-corvus-kept`,
`ls-first-start`, `ls-nora-kept`, and `ls-power` for the shutdown's own save. `ls-power-cut` shows the clock, the kernel's and the file
server's apart. Only the system creates a file on its own mount (`dev9p_create_admits`: an imperium gives a right and changes no
principal), so it writes to three files that the bake puts in `/var/lib/power-cut`. `lc_elevate` gives a scenario a shell that holds what it asks for. The tool refuses an
image that a machine has open: it asks for an fcntl lock itself, since QEMU's lock and the file
server's do not see each other on Linux, and `qemu-img info` does not refuse on macOS. The lock lasts
as long as the script or its server does, and is gone when the script returns. The library
has the four steps for any scenario: `lc_pool`, `lc_disk`, `lc_cut_power` and `lc_start_says`.
`THYLACINE_POOL_KEY` names another key than the build's, which a copy of the system's disk needs.

All lanes read one `system.img` (`lc_system_disk`), since no machine can write to it. `ls-system-disk` gives the pool
a file of the host owner's in a directory of the system's, takes it away again, and holds the disk's sum after three
starts against the one before. `ls-system-disk-no` starts without that disk, without the pool, with a disk of zeros and
with one of another build: each start has to say its line and end, and to leave the pool's file as it was. The last start is a
good one, which does write to the pool: the look at the file's time can see that. It needs no login, so any image will do;
one for people asks for its owner there. A disk that says what this build's pool says of itself is refused with a line of its own, and so is a copy of the right one in the pool's
place, for which the scenario writes that disk's key over the pool's in a copy of the archive.

`ls-lean-accounts` is for an image without the start's probes and skips on any other.
`tools/check-production.sh --all` bakes one, runs it, and takes only its PASS for a pass: a default
account whose wrap is gone must not keep the others from the login.

`ls-renderer-gone` ends the program that draws the console and goes on at the serial line (docs/DISPLAY-MODES.md 3.3):
the same shell, `/dev/beacon` without a screen, and a next login that is lines. The panel for `CAP_KILL` has made the
line loud before that, so the shell's answers there are no witness of the renderer's end, and the scenario says so. That
the login draws no page is one: a login that asks for the size alone, which outlives the renderer, places its words by row
and column and is red. The one clear at the end of the session is no page (`founding::page::Glass::look`).

`ls-login-page` reads where a text stands off the serial line, from the sequence before it, and counts from the login's
first prompt, so it needs no size in cells. It changes the window while a passphrase is asked for. Nothing on that line says
when the console has taken the new size: a page that still has the old place is asked for again, and a size that came between
the reason and the next page is undone and told once more.

`ls-columns` counts the cells of each line of a frame by itself, for names with joined accents and with wide letters, and has
an ESC in a file name shown by each program that draws one. The byte is made by `tr`, for a typed line cannot hold it, and
the same name is read through a pipe first, so the check that no ESC comes has a name that holds one before it. The same is
asked of two error lines, of `wc` and of the shell's prompt in such a directory.

A pool baked with `FIRST_START=y` (`owner=none` in the record) has no account, so `lc_require_image`
refuses it for every scenario that does not name the need `noowner`, and refuses any other pool for
one that does. `ls-first-start` cuts the power, and saves a file before it, as `ls-corvus-kept` does. It starts with a pool that has
nothing in it, and has the line of joey's that says so; a disk that joey did not finish is made with `tools/pool-edit.sh`.
It also looks at the screen (`picture`): the serial line ends its lines itself, so a program that never
set the console's mode reads right there and wrong on the screen.

`ls-people` uses the image that is given away as its owner does: Halcyon on a display, Go, DOSBox-X,
the power button, and the files after the next start. Such an image has no test mode, so Halcyon says
nothing of its state on the serial line, and a tile's shell cannot write there. The scenario types on
the machine's keyboard and has the shell tell by `nc` what it has, to a listener inside the
scenario (`lc_session`, `lc_type`, `lc_telling`, `lc_told`). Expect serves that listener while it waits for the serial line.

`ls-kept-disk` holds a build to the disks of the versions before it (`docs/SYSTEM-DISK-DESIGN.md` 7.7). It makes a disk with
this build and starts on it as on the older ones, in `LS_KEPT_DISKS`, whose keys it puts into the archive as the app does
(`mkcpio.py --add` to `ramfs-people.cpio`, `THYLACINE_RAMFS_CPIO`). The older ones are those that the page `out` names, each of them, and
without that page nothing starts; `LS_KEPT_DISKS=none` tries none, says so at the end, and shows only that the build reads its own. The
new disk is left (`LS_KEEP_DISK`) after the last start, with the names of the versions that were tried on its page. A picture that a
failing scenario takes has the scenario's name and its pid.

## Performance

TCG boot ≤300 s with the GOROOT baked (≤180 s without); ~30 scenarios. The
per-attempt fixture restore costs ~30 ms measured on the real shape (2.5 GB
image, ~70 MiB divergence, over an EXISTING destination) — note the ~2 ms
figure is for a clone to a FRESH path and does not apply here. ≤96 restores
per full gate ≈ 3 s against a run measured in tens of minutes.

## Prosecution

- A new scenario must match output, not input; must not assume the relay
  delivers a burst atomically; and must raise `match_max` before any large
  expect.
- A new failure attribution must require the fingerprint on EVERY attempt,
  or it fails open.
- Any new shared mutable fixture needs a pristine twin and a per-attempt
  restore, or it will disarm some proof — the two directions of #85 are the
  template, and #87 is the one still open.
- The preflight must stay ahead of the first boot. A harness that fails open
  is the #74 lesson.
- The console socket must be created by us, not by QEMU. The widening is
  inherited from the listener, so anything that goes back to letting QEMU
  create it silently restores an 8 KiB budget — and the symptom is a guest
  that looks hung.
- The shutdown path must be verified **positively** (`EOF clean` in the steps
  file). A dead monitor still PASSes: expect simply times out and the wrapper
  reaps QEMU, so absence of a complaint proves nothing here.
- A forked scenario must re-trap to its own slot before doing anything. The
  inherited `EXIT` trap is tree-wide, and a scenario that runs it takes down
  every neighbour — presenting as a guest fault.
- Moving a scenario to HVF drops GICv3 and `-cpu max` coverage, and #166
  proves a scenario can go **inert under HVF and still report PASS**. The
  anchor gate refuses this mechanically; removing a name from the anchor
  list must say why in the same commit.
- A timing without its accel is unusable. Read the accel from the boot
  artifact, never from the harness's environment — 14 scenarios override it.

## Seams

[[seam-87-disk-write-proof]] · [[seam-expect-channel-close]].

## Caveats

- `disk.img` restore is a MITIGATION, not the fix: it makes every LS-CI boot
  a "boot 1" so the write-proof can fail again here, but `test.sh` and
  `smp-multiboot.sh` share the same fixture and stay exposed
  ([[seam-87-disk-write-proof]]).
- The residual `reason=stdout-broken` with the guest `R+` during small
  post-login output under heavy host load is macOS expect 5.45 closing its
  channel spuriously — not the relay and not the guest (the old relay
  reproduces it identically). `match_max` narrowed it; it is not eradicated.
- The absorbed `09-test-harness.md` numbered this section's "Four
  portability facts are load-bearing" and then listed **six** — the list grew
  and its header did not.

- **The job-count default is stated three times and two are wrong — in the
  file that argues a rule nothing enforces is not a rule.** The usage block
  says *"(default 1)"*; the code is `${LS_CI_JOBS:-3}`; and a third copy
  three hundred lines down still says *"the default stays 1 until a
  parallel run has been proven green."* G-2 landed all three consistent at
  1; G-3 flipped the code and updated neither prose copy — so the surviving
  policy sentence names a precondition as unmet, three hundred lines below
  the comment citing the very run that met it.

  Not cosmetic, because the parallel branch changes behaviour a reader
  would not go looking for: the boot budget an unconfigured run actually
  gets is 900 s rather than 300, the command budget 90 rather than 30, and
  three VMs start on a host the reader believes is running one. The file
  itself notes that a swapping host "makes every timeout in the suite
  marginal — which would then get read as guest flakiness," which is the
  failure this dossier exists to keep legible. Task #183.

  The fix is to derive rather than restate. The pointed part is that the
  anchor gate 300 lines above already knows this: *"Enforced, not
  documented… a coverage rule that depends on nobody editing the wrong file
  is not a rule."* Right principle, not applied to its own neighbour.

  Method note for anyone re-checking: `git log -S 'LS_CI_JOBS:-'` does
  **not** find the flip. `-S` counts occurrences of the string, and
  `:-1` → `:-3` leaves the prefix count unchanged, so the commit that made
  the change is invisible to the search most likely to be reached for.

- **Five authoring rules the fleet has paid for (2026-09-21, the lictor
  pre-merge matrix).** Each was a red gate over a correct guest.

  1. **A numeric capture that ends its pattern must be anchored.** expect
     matches as bytes arrive, so `disp_w=([0-9]+)` fires on `disp_w=12` when
     the serial chunk ends inside `1280`. `ls-gfx-session` read a display
     width of `12` (and once `128`), PASSED its 85 % fill check against it --
     a check satisfied by a broken capture -- and then failed three attempts
     running on the zoom leg, whose pattern interpolates the width. Every
     guest line ends `\r`, so the anchor is `([0-9]+)\r`; mid-line captures
     anchor on the literal that follows. Swept across the fleet in the same
     change (19 sites; the `regexp` ones read whole files and are exempt --
     except a transcript read while the guest still writes it: its last line
     can be the part of a line one read ended inside, so a reader of the LAST
     matching line takes only lines that reached their `\r` and waits for an
     unfinished one; `header_of` in `ls-halcyon-session-instrument` failed a
     replayed correct guest on `... at 4,38 63` until it did, 2026-11-24).
  2. **A poll loop exits on the WHOLE state its asserts read.**
     `ls-halcyon-session-instrument` polled screendumps until the second
     prompt's lambda appeared, then asserted the cwd and the turnstile on
     that same frame. A tile paints what it has ingested, and a frame can
     land between the lambda and the rest of the line: 1 attempt in 2 burned.
     The loop now waits for all three; the 6 s bound and the three distinct
     failure messages are unchanged, so a prompt that never completes still
     fails by name.
     Which line came first is state too: `expect` takes the first arm that
     matches anywhere in what one read brought, so `lc_run_expect_hardfail`
     and its `_re` form look in front of the line that they wait for before
     they pass (`lc_before`, 2026-12-29). A failure line printed first had
     passed whenever both came in one read. A caller's failure pattern may
     still be a wider form of the wanted line, or one that a good run prints
     behind it.
  3. **On a console-renderer image the transcript mirrors the console, so the
     gate may COUNT rows but never assume them.** Every daemon witness is a
     transcript row (kernel #76 routes `SYS_PUTS` to the bound renderer). The
     09-17 aux merge brought the compositor's `idle-throttle` witness, which
     prints on a quiet second and again on the input that ends it -- inside
     every input-then-observe window `ls-halcyon` has. Its keyboard legs
     assumed the ls row is one `k` above the newest row; its click leg
     assumed exactly one line (its own report) scrolls the view. Both now
     hold for any number of witness lines: `b` (PrevRun) steps to the newest
     obj run however many rows intervene, and the click counts the lines that
     landed after the run report from the same serial stream, re-aims, and
     converges on the receiver's `click at X,Y -> no run` verdict (a miss is
     harmless and always lands BELOW the run). The press must land while the
     compositor is awake, or its own wake line races the hit test.
  4. **expect's timeout is whole seconds, `timeout 0` never reads, and a
     one-line `expect { ... }` is a single glob pattern.** A zero timeout
     matches only what the previous expect left in the buffer; the next
     call with a nonzero timeout goes to the pty and returns at once with
     everything pending. A drain-until-quiet therefore costs a full second --
     which is the compositor's idle threshold, so the drain itself changes
     the state being measured. Measured with a three-line harness before the
     gate was written against it.
  5. **A gate asks the IMAGE which lever it carries, and a lever it lacks is
     a SKIP (77) with the bake recipe -- never a late FAIL, never a PASS.**
     `ls-gfx-session` asserts the LEGACY session (an ended tile closes; the
     zoomed leaf is borderless) and ran forty legs green on an Instrument
     session image before failing as "input never reached the focused tile":
     Instrument RETAINS an ended tile. It now reads the session's own
     `halcyond: theme ...; profile <word>` line. NOT tapestryd's boot line:
     the compositor is spawned before the pivot to the pool, so its startup
     read of `/lib/halcyon/profile` always misses and it says `built-in` on
     every image, until a halcyond pushes the bundle. One image therefore does
     not run the fleet: docs/agent/GATES.md lists the lever sets a whole-fleet
     run bakes, and `ls-halcyon-session-route` runs whole on one of them only,
     the image with both the console renderer and the session compositor; on a
     session image whose console is aurora's it runs reduced, and its pass line
     says so.
- **Two more (2026-11-12, the whole-fleet run before the async landing).**

  6. **A catch-all failure arm ends on the line's terminator.** An expect that
     accepts one exact line and fails on "any other line of that kind"
     (`-ex "nora: EXIT path=quit code=0"`, then
     `-re {nora: EXIT path=[a-z]+[^\r\n]*}`) fails a correct guest whenever
     the serial delivers the accepted line in two reads: the second arm matches
     the first half. `ls-halcyon-paste-flow` failed three attempts of three
     that way on its first boot (`Nora left another way: nora: EXIT path=quit `,
     and once `path=qu`). The arm is `-re {(...[^\r\n]*)[\r\n]}` and reports
     capture 1; `ls-halcyon.exp`'s `menu ran:` arm had the same shape and was
     passing on chunk boundaries. Rule 1 is the same hazard for a number; this
     one is for a line. A scripted serial that splits the line shows both
     states for no boot.
  7. **A host tool's missing dependency is a SKIP before boot.**
     `ls-halcyon-pointer` once read the cursor plane with a
     `tools/interactive/vnc_capture.py` that needed Pillow; on a host without
     it the scenario booted, drove the guest, and reported the Python
     traceback as a guest failure, three attempts running, and a preflight
     (`lc_require_host_pil`) then made it a SKIP. Since 2026-11-13 (vote 96)
     no capture needs anything past Python's standard library:
     vnc_capture.py writes its PNGs itself (`def write_png(path, width,
     height, pixels, channels)`), with Pillow's rounding where it composes
     the cursor, so a capture is the same bytes as before, and
     ls-halcyon-pointer reads its flat scene with
     `tools/interactive/png_extrema.py` (gfx_fp's `read_png`). The
     preflight went with the dependency. The rule stands for the next host
     tool a scenario adds: exit 77 with the reason before a VM starts, and
     make the consumer's own import, not a weaker one.
  8. **A line the guest prints during bring-up is awaited under the boot
     budget.** `lc_boot` returns at the spawn on the socket transport, so a
     wait that follows it is still the boot's. `ls-gfx` claimed aurora's
     `#129 feed selftest PASS` with `lc_expect`, the command budget (30 s per
     job, 90 s at three), for a line printed at the end of bring-up. A lone
     HVF boot reaches the line before it at 76 s, and with three at a time
     the scenarios that stop at that line took 83 to 90 s in the two
     whole-fleet runs of 2026-11-12, so the second run failed one attempt
     of `ls-gfx` with the boot still inside joey's job-control probe. The
     wait takes `lc_boot_timeout` now and names the selftest's own FAIL
     line; `pts-probe` already did the same for a line joey prints late. Of
     the 121 scenarios that boot, no other has its first wait under the
     command budget.
  9. **A transcript is looked at once and then waited on, never polled
     between sleeps.** expect reads the serial only inside a wait, and
     `log_file` holds only what a wait has read, so a loop that re-reads
     the transcript file around `after` sees the same bytes every time: it
     succeeds on its first look or never. `ls-gfx-jpeg`,
     `ls-gfx-inline-view` and `ls-gfx-age` polled that way for a line that
     can come after the scenario first looks (halcyond's posting and
     injection lines, aurora's bring-up line). Their gates passed only
     because each awaited line happened to be read before the loop started.
     A scripted serial that prints the line 2.5 s late showed each old form
     red and the new one green (work/nov03-mm1/fake-gfxpoll, 2026-11-12 and
     2026-11-16). `lc_logged path re seconds what` (lib.exp) looks in what
     has been read and otherwise waits for the line with an expect arm. An
     extinction or EOF in that wait is its own failure. It returns the
     `regexp -inline` list, or an empty list on a timeout. The four scenarios
     use it, `ls-halcyon-session-route` included, which already waited after
     its one look.
- **One more (2026-11-24, the M41 fleet's inst pass).**

  10. **A count read while a layout is being built is a count of a tree
     that is not the result.** `halcyon layout restore` builds the welcome
     in steps (a placeholder pane beside the shell, its leaf split for the
     tour, the placeholder removed), and halcyond's footer paints the pane
     count of whichever tree its last reconcile read. `ls-halcyon-session-
     instrument` took the welcome's count from the footer's first paint of
     two or more. On the M41 fleet's inst pass (2026-11-24) that paint said
     3, from leaves `[1, 3, 4, 6]`, before the settled 2 from `[1, 6, 3]`,
     and the scenario's later `panes $N` waits could not match; it passed on
     its retry. It now reads the count once the welcome is settled: the
     tour's header is a strip of the shell's height, disjoint from the
     shell's, and the footer's last paint equals halcyond's last `pane count`
     say. A strip is a hosted pane (an empty one's chrome is its full-height
     placard), and the tour can be hosted only after the restore tool's
     connection has gone: tapestryd answers a claim on a leaf another
     connection split with `E_AGAIN` until that connection retires, after
     its last change to the tree. The geometry wait before it accepted any
     two disjoint headers, a placard included, and its shell header could
     predate the restore's last move; the prompt leg now reads the headers
     the settle wait checked. Both attempts' serial, replayed through the
     scenario's own legs: the old form red on the failing attempt and green
     on the passing one, the new form green on both and on two harder feeds
     (the tour's strip line split mid-number; a shell header said before
     the restore's move), each with the final headers, and each settle
     condition red on its own when the line it waits for is removed.
- `ls-gfx-session-image`'s fail-fast arm waited for `leaf=N REFUSED`, a word
  halcyond never wrote (its line is `leaf=N cache refused`), so a refused raster
  showed as a 60 s timeout that blamed the routing. It matches the refusal line
  now (2026-09-29, the I-47 close); a host check of the inline gates' patterns
  against halcyond's line formats found the old one matched nothing.

## Provenance

[[chg-2026-08-01-substrate-sweep]]; [[chg-2026-09-06-interactive-failprobe-slot230]]
the fail-probe (the burned-retry decider), the #230 second-monitor per-slot
isolation, and the #224 refinement of the in-tree refusal.


## The compositor's console-owner gate witness

`ls-gfx-panes` asserts tapestryd's determinism gate (operator vote 136, #880;
[[sub-tapestryd]]) just before the battery's PASS line. The battery spawns
itself as `tapestry-battery --not-console-owner`, because a process-group
leader cannot `setsid` and the battery is one under ut's job control. The child
probes the screen while it is still in the console-owning session it inherited,
then calls `setsid` and writes the probe, `test-mode on` and `tick` again on the
same conn. The probe must be admitted the first time and all three refused the
second, and the ctl read must still say `test-mode off`. `tick` separates the
gates: admitted with the mode off it answers E_INVAL, refused it answers E_PERM.
The scenario waits for two lines from two processes: tapestryd's refusal line,
which shows which gate fired, and the child's verdict line. They can arrive in
either order, so one regex alternation collects both, because two separate
arms could consume one of them unseen. Every alternative ends on fixed text or
a line end: an open `[^\r\n]*` matches the moment its prefix arrives and keeps
only the bytes then in the buffer, so the first version of the FAIL arm
reported "tapestry-battery: FAIL co" (round 43 F1). The loop collects every
refusal line's count until the verdict, and requires exactly 1, 2, 4, 8 (the
child's refusals are the boot's first eight, and tapestryd says only those at a
power-of-two count); it has an `eof` arm. Simulated with lines split across
writes (work/nov03-mm1/sim43): the old FAIL arm lost the reason, the new one
keeps it. The arm classifies each match on
`expect_out(0,string)`, the whole match, never on a numbered group: expect 5.45
leaves a group that took no part in a match at its previous value, so a test
such as `expect_out(1,string) ne ""` stays true after any earlier regex set
group 1, and the first version of this leg could therefore never see its
verdict line (round 42, F1). That simulation fed each line in one write, so it
could not see the open FAIL arm above; the real run (TM1, q-tm1) did.

After `hold OK` the battery checks that determinism mode ends with the conn
that turned it on: a second `/srv/tapestry` conn writes `test-mode on`, the ctl
read must say so, the conn closes, and within 3 s the ctl read must say
`test-mode off`. The scenario waits for `battery: test-mode ends with the conn
that turned it on`; a battery FAIL in that window fails it with the guest's
reason.

## Session media and backend verification

Instrument accepts `LS_CI_GFX_ACCEL` explicitly; historical runs made before
that override was added always forced HVF regardless of wrapper defaults.
Its prompt test waits for disjoint current shell/welcome header geometry.
Halcyon's test-mode geometry witness reports moves/resizes as well as mint.
The old mint-only witness could sample welcome links at a former shell column.

`ls-halcyon-session-media` captures View in a real session transcript, checks
strongly coloured image pixels, drives Gallery pane/zoom/Escape, and captures
manual output for visual review. `gfx_media.py` counts strongly coloured pixels
while excluding the neutral/amber chrome. This gate is being verified; capture
creation alone is not a claim of correct manual layout.

`ls-halcyon-session-short` sends images while the machine has little memory left. Only a session that login starts has the
channel for images, so no account of its own can hold such a session: `capacity-probe image`, which sends them, holds the machine's
memory as well, all but what a line `free N` leaves. It asks that an image as large as there is room for is taken, that with no
memory left, the session's ballast gone, the program is told `ENOMEM` at the first byte, and that an image is taken again
afterwards. That a session without its ballast takes none whatever the room is, only a host test shows (`ImageLimits::of`).
Its terminals open while there is memory, so one that ends or says that it lacks some fails the scenario; `ls-halcyon-ballast`
lets only those end that said so when they began, by the pid that `kaua-term` and halcyond both name (S29-632). What it lets grow under
the limit is the history of a terminal that is empty then: one that has printed for five seconds is at its tile's share and
asks for nothing, so there is nothing to refuse (S29-784). It goes by what the programs have said, whichever wait read the
line, for the session's word can stand before the one that is waited for (S29-787). And it counts that history's rows three
times: at the limit, three seconds later, when there may be no more, and with the limit gone, when there have to be.

`pci-net-load` drives the existing netperf NIC workload against a bounded
loopback peer: 200 immediate and delayed round trips, 40 connections, and an
8 MiB sink transfer. The host independently verifies all payload bytes and EOF;
a best-effort netperf exit or send-completion report alone cannot pass it.
The fixture owns all three consecutive ports before publishing their base,
and expires after 240 seconds if a failed scenario cannot clean it up.

The DOSBox input gate's foreground-exit witness is produced by a lowercase
`echo` piped through `tr a-z A-Z`; an echoed command line cannot satisfy the
uppercase marker. It requires real shell execution after DOSBox exits.


The 2026-09-18 npxf host migration was verified with `haul-npxf` and
`haul-post` against a native macOS OpenSSL-backed server (both PASS, 56s each).
The fixture must use the explicit CI image (`HALCYON_SESSION=n`): automatic
Halcyon login consumes the serial session and invalidates these serial-driving
scenarios. The updated harness comment removes the obsolete Linux-only server
restriction. Native Haul tests also pass 53/53 including live server interop.

## The browser's window in a tile

`ls-halcyon-session-boosty` starts `/webkit/boosty` from a session's shell over
`/webkit/tests/window.html`, a page whose title says what reached it. The
session's status line prints the title of the tile in front, so the page answers
through the serial log. The scenario checks the size after a zoom, typed text in
a field that was clicked, a followed link, Alt+Left, a page from the guest's own
`httpd`, a port where nobody listens, and the end: status 0 and no process of
the engine left. `eats.html` takes 16 MB after 16 MB and says so in its title;
its process has to end between 64 and 512 MB, the browser goes on, and a tab
without a page goes by its address again, which is how the log shows the end.
The tab then has to say that the page needed more memory than it may have:
`boosty-words.py` computes from the font's widths where each word of a sentence
of the browser's own begins and ends, and looks for that in the screendump. Any
other end of a process has other words, so this also shows that the browser
heard from the kernel how full the page's account was.
The second page, as `pagepaint` paints it in the guest at the tile's size, has
to be what the tile showed, pixel for pixel (`boosty-same.py`). For TLS the host runs `boosty-peer.py`, whose certificate comes
from an authority made for the run. The browser refuses it first, which the
server hears as the alert `UNKNOWN_CA` and no request; then the shell binds a
directory with that authority over `/etc/ssl/certs`, and the same address shows
its page. `boosty-look.py` finds the page in a screendump by the colour
of its ground, which gives the clicks their origin and shows that the page fills
the tile.
The leg `sockets` opens five WebSockets over TLS at once. The first goes to a
port whose server takes the line and never says a word, not even for TLS; the
other four have to get back what they say while that one still waits, and its
line has to end when the page is left, not before. In the leg `news` the server
gives four pieces and then keeps its answer open until the page has read them
all; the page rests after the first, so the others have come while nobody asked
for them, and it gets them although nothing more comes. The leg `file` has a service
worker make 150,000,000 bytes that count, more than the 128 MB that one message
between two processes may have. The worker says when it is asked and when it has
given all: the second may not come before the user has answered, and the file
that was saved goes back to the host through `nc`, which checks each byte.
The leg `short` opens a small page and then six from the host's server
that keep 300 MB each, more than the guest has. Each has to get its memory,
which it does only when the browser hears that memory runs short and puts the
tabs behind to sleep by itself: fewer than 24 processes are there, so nothing
else makes room. The small page, not seen for the longest time, is asked for
again when it comes to the front, and the last one is not. Its leg `many` opens seventy tabs one after the other, each with a
numbered page from the same host server, which also counts how often each was
asked for: the first page is asked for again when its tab comes back to the
front, so it had been put aside, and the last one is not. `Ctrl+W` seventy times
then ends the browser with status 0. This is the one test of the places in the
main loop (63), which Linux does not have: each page's process that lives takes
one there for the notices about its memory. It needs an image with the browser, the session and the Instrument
profile, and skips on any other; `WINDOWPAGE` in the pool's contents is its
lever.

## Per-attempt pool fallback and readiness witness

The sourced tools/lib/ci-pool.sh always populates the per-scenario destination
before boot. A key-coherent snapshot supplies pristine state; otherwise each
attempt copies the current base into its isolated slot and does not claim a
pristine snapshot. LS_CI_POOL_RESTORE=0 seeds a missing slot from the base, then
retains that scenario's mutations across retries for deliberate contamination
reproduction. Missing sources and partial/failed copies refuse boot.

The previous early returns for missing snapshots or opted-out restore left the
slot absent even though run_attempt exported its path. QEMU then omitted the
pool device and joey failed with ENODEV. The unchanged-image control reproduced
this. tools/test-ci-pool.sh covers absent/coherent/stale snapshots, retry
isolation, opt-out seeding/retention and failed-copy/missing-source refusal on
Linux and macOS. The diagnostic no longer calls absent-snapshot runs shared.

The scratch disk follows the same rules (disk_restore, beside pool_restore). With
the opt-out it used to stay absent from the slot; QEMU left the device out, and the
disk probes read the pool, the only block device left, so the kernel suite was red.
A slot goes when its scenario ends: two boots of one pool belong in one scenario.

The readiness scenario runs the native worker probe and requires a live shell
pipeline afterward. Its failure matcher waits for a complete diagnostic line;
matching only the prefix previously stopped QEMU before a negative control's
reason reached the log. No automatic retry is used for qualification. The gate
honors the requested accelerator, so the same scenario can run under KVM/HVF.

## Controlled native readiness fixture

readiness-qualification and service-readiness-failure require a probe built with
`--features readiness-qualification`, which a bake with `READINESS_QUAL=y`
(`THYLACINE_READINESS_QUALIFICATION=1`, [[sub-substrate-build]]) produces, and the
same variable set when they run.
Absent the explicit fixture flag they exit 77 (SKIP, not PASS) before boot.
The first controls before/after-poll schedules and acquisition rollback; the
second uses the same CI Imperium enrollment as service-wire and checks registry
recovery after a failing poster exits. Both require a live shell pipeline after
the exact probe PASS line. Wrong feature/image builds fail, not silently skip.
The failure probe is not a graphical compositor/Warden recovery test.

LR-1 (2026-09-28) added a remote-realm leg to each Haul gate and a local one to
`ergo-1`, every typed line piped through `tr a-z A-Z` so its echo cannot
satisfy a token. `haul-npxf`: the child's `ls -l /tmp` reads REMOTE at its
mount point, while the shell's own listing of the same directory, where
nothing is mounted, reads FS -- the control one variable away -- and the
child's bare `ns` shows the remote line (then `MOUNT /TMP/HOST2 / REMOTE`;
the origin, below, renamed its source). `haul-post`: the shell's
mount of the posted service reads REMOTE beside an unmounted sibling reading
FS, and `ns` shows the remote line. `ergo-1(f)`: `/srv` reads MOUNT and a file
at `/` reads FS, in `la` and in `realm`. All three passed on the CI image
against two local read-only npxf servers (ports 5640 and 15640). With Haul's
declaration stripped from both paths, both Haul gates passed every earlier leg
and failed at their first LR-1 leg; with `realm_of` ignoring the mount list,
`ergo-1` passed (a) to (e) and failed at (f), `/srv` reading FS. Each red run
cost three boots, because the harness retries a guest failure.

The origin (2026-09-29, operator vote 1 of 09-28): a 9P session root's mount
line names the file its session came over. `haul-npxf`'s `ns` leg reads
`MOUNT /TMP/HOST2 #| REMOTE`, because Haul's private form attaches over
pipes, and `haul-post`'s `MOUNT /TMP/HAUL-POST /SRV/HAUL-E2E REMOTE`.
With the kernel's two stamps removed (and the two kernel tests that catch that
unregistered, so the boot reaches a login), each gate passed every earlier leg
and failed there, its line reading `/` (2026-09-29).

`haul-links` (2026-10-06, DISTRO 4.6) is the device witness for served-link
containment. It provisions everything itself: an npxf server on 127.0.0.1:5643
(`HAUL_LINKS_PORT`; `NPXF_SERVER` names the binary, absent means SKIP 77)
exporting a read-only tree that holds links, and guest decoys at the guest
paths those links would name if they escaped. Every line is piped through
`tr a-z A-Z`, so an echo cannot satisfy a token, and each leg prints its own
letter, so only its own line can answer it. Legs a-d read through the direct
mount, leg e through a plain `mount` of a posted service. An escape is
recorded and the scenario runs on, failing after leg e with every escaped leg
named. The first run failed on the scenario itself: `lc_send` consumes
nothing, so the tool-error pattern (`ut: ...`) took the login shell's own
`ut: consctl ok` line; a `LINKS-SETUP-DONE` marker now reads past the login
banner before the first leg, as `haul-cape` does with `id`. With dev9p's
`.remote` line deleted (the kernel suite drives a fixture Dev, so the boot
still reaches a login), leg A read the guest's decoy.

The image slide (2026-09-29, aux (d2)): `ls-gfx-inline-view` and
`ls-gfx-session-image` each end with a fit leg, `view /test-large.png`: the
witness card at 2048x1536, three times the largest per-image limit a channel
admits and exactly `view`'s decode budget. The console gate reads `view`'s
`placed inline (WxH, reduced from 2048x1536)` and halcyond's injection line of
the same size; the session gate reads halcyond's `session inline leaf=N WxH`,
because `view`'s own line is tile pixels there. Neither pins the size, which
follows the renderer's heap, the display and the pane count; both require it
within 64 Ki to 1 Mi pixels with the card's 4:3 aspect (`|w*1536 - h*2048| <
2048`, a pixel of rounding). Before the limit read an over-limit upload was
refused `E_INVAL`: `view` said `not displayed` and the session gate saw no
witness, so each leg fails without the read or the fit. `ls-gfx-inline-view`
then runs `view note.txt` from a directory holding an executable copy of `echo`
named `cat`: only `/bin/cat` prints the note's line (typed as two quoted words,
so it never appears in the typed text), and the status line arriving without it
is the red arm; `view -- -zq.txt` then shows a file whose name starts with `-`,
which a cat handed no `--` refuses as an invalid option. `lantern.exp` leg (i)
refuses `lantern ''` as a usage error.

Haul P3a (2026-10-05, aux): a hang-up leg reads the peer's verdict instead of
only waiting for it. `haul-hangup-peer.py` logs `guest: the other side closed`,
`reset`, or `STILL OPEN` when its 10-second drain ends; `haul-hangup`,
`haul-npxf`'s relay leg and `haul-post`'s remote-FIN arm wait up to 15 seconds
for any of the three (`wait_log_re`, one alternation) and fail unless it is
closed or reset, so a haul that keeps its side open fails where it used to
pass. The peer's `--mode oversize-reply` answers the Tversion with the msize it
is given (`--rversion-msize`, sent as given, even above the guest's proposal)
and the Tattach with a directory qid, answers the next request with a frame of
`--reply` bytes, and keeps the connection open for the verdict. The legs that
need only a fast refusal (`haul-hangup`'s stdio and token legs,
`haul-unreachable`'s first) dial host port 1: LS-CI runs scenarios in parallel,
a port one scenario's port-0 peer released can be handed to another's, and a
dial there would spend that peer's single accept. With the peer's closed and
reset lines rewritten to STILL OPEN, each of the three hang-up legs failed and
every leg before it passed, while `haul-unreachable` and `haul-cape`, which
read no verdict, passed (2026-10-05).
